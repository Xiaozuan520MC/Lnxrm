/*
 * Copyright 2026 Xiaozuan520MC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <sys/sched.h>
#include <sys/percpu.h>
#include <console.h>
#include <mm/mm.h>
#include <cpu.h>
#include <sys/spinlock.h>
#include <apic.h>
#include <sys/smp.h>
#include <fs/disk.h>
#include <internal/sched_internal.h>
#include <internal/syscall_internal.h> /* syscall_name: the heartbeat's names */




/* ---- per-CPU run queue protocol */

u64 sched_ctxt;
u64 sched_forks;

#ifndef CONFIG_SMP
struct task *current;
#else
struct task *get_current(void)
{ return this_cpu_data()->_current; }
#endif


static void switch_to(struct task *next);

static bool __schedule(void);

void switch_finish(void);

static struct task *pick_next(void)
{
    struct cpu_info *cpu = this_cpu_data();
    u64 flags;
    spin_lock_irqsave(&cpu->rq_lock, &flags);
    struct task *t = cpu->runq_head.rq_next;
    if (t == &cpu->runq_head) {
        t = NULL;
    } else {
        cpu->runq_head.rq_next = t->rq_next;
        t->rq_next = NULL;
        __atomic_fetch_sub(&cpu->nr_running, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&t->cpu_id, cpu->id, __ATOMIC_RELEASE);
        __atomic_store_n(&t->rq_cpu, -1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&cpu->rq_lock, flags);
    return t;
}

/* Queue depth of one CPU, readable without its lock (advisory only). */
static u32 runq_len(struct cpu_info *c)
{ return __atomic_load_n(&c->nr_running, __ATOMIC_RELAXED); }

static bool cpu_allowed(const struct task *t, const struct cpu_info *c)
{
    if (!t->cpus_allowed) return true;
    if (c->id >= 64) return false;
    return (t->cpus_allowed >> c->id) & 1;
}

static struct cpu_info *preferred_cpu(const struct task *t)
{
    struct cpu_info *self = this_cpu_data();

    if (self->started && cpu_allowed(t, self) &&
        self->idle && self->_current == self->idle)
        return self;

    for (u32 i = 1; i < MAX_CPUS; i++) {
        struct cpu_info *c = &cpu_table[i];
        if (c != self && c->started && c->idle &&
            c->_current == c->idle && cpu_allowed(t, c))
            return c;
    }

    struct cpu_info *best = self;
    u32 best_len = runq_len(self);
    for (u32 i = 0; i < MAX_CPUS; i++) {
        struct cpu_info *c = &cpu_table[i];
        if (c == self || !c->started || !cpu_allowed(t, c)) continue;
        u32 n = runq_len(c);
        if (n < best_len) {
            best = c;
            best_len = n;
        }
    }
    return best;
}

struct rq_pair {
    struct cpu_info *lo, *hi;
    u64 flo, fhi;
};

static struct rq_pair rq_lock_pair(struct cpu_info *a, struct cpu_info *b)
{
    struct rq_pair g;
    g.lo = a->id <= b->id ? a : b;
    g.hi = g.lo == a ? b : a;
    spin_lock_irqsave(&g.lo->rq_lock, &g.flo);
    spin_lock_irqsave(&g.hi->rq_lock, &g.fhi);
    return g;
}

static void rq_unlock_pair(struct rq_pair *g)
{
    spin_unlock_irqrestore(&g->hi->rq_lock, g->fhi);
    spin_unlock_irqrestore(&g->lo->rq_lock, g->flo);
}

static void enqueue_on(struct cpu_info *cpu, struct task *t)
{
    struct task *sentinel = &cpu->runq_head;
    t->rq_next = sentinel;
    struct task *p = sentinel;
    while (p->rq_next && p->rq_next != sentinel) p = p->rq_next;
    p->rq_next = t;
    __atomic_fetch_add(&cpu->nr_running, 1, __ATOMIC_RELAXED);
}

static bool enqueue_claim(struct cpu_info *cpu, struct task *t)
{
    if (!__sync_bool_compare_and_swap(&t->rq_cpu, -1, (int)cpu->id)) return false;
    enqueue_on(cpu, t);
    return true;
}

/* Unlink `t` from `c`'s queue if it is there. Caller holds c->rq_lock. */
static bool unlink_from(struct cpu_info *c, struct task *t)
{
    struct task *p = &c->runq_head;
    while (p->rq_next && p->rq_next != &c->runq_head && p->rq_next != t)
        p = p->rq_next;
    if (p->rq_next != t) return false;
    p->rq_next = t->rq_next;
    t->rq_next = NULL;
    __atomic_fetch_sub(&c->nr_running, 1, __ATOMIC_RELAXED);
    return true;
}

void runqueue_add(struct task *t)
{
    __sync_synchronize();
    if (__atomic_load_n(&t->cpu_id, __ATOMIC_ACQUIRE) != (u32)-1) return;

    struct cpu_info *cpu = preferred_cpu(t);
    u64 flags;
    spin_lock_irqsave(&cpu->rq_lock, &flags);
    bool queued = enqueue_claim(cpu, t);
    spin_unlock_irqrestore(&cpu->rq_lock, flags);
    if (!queued) return;

    if (cpu == this_cpu_data()) {
        this_cpu_data()->need_resched = true;
    } else if (cpu->started) {
        apic_send_ipi(cpu->apic_id, IPI_VECTOR_RESCHEDULE, 0, 1);
    }
}

void runqueue_add_local(struct task *t)
{
    struct cpu_info *cpu = this_cpu_data();
    u64 flags;
    spin_lock_irqsave(&cpu->rq_lock, &flags);
    enqueue_claim(cpu, t); /* already queued: nothing to do */
    spin_unlock_irqrestore(&cpu->rq_lock, flags);
}

void runqueue_remove(struct task *t)
{
    for (;;) {
        int owner = __atomic_load_n(&t->rq_cpu, __ATOMIC_ACQUIRE);
        if (owner < 0 || owner >= (int)MAX_CPUS) return;
        struct cpu_info *cpu = &cpu_table[owner];
        u64 flags;
        spin_lock_irqsave(&cpu->rq_lock, &flags);
        if (__atomic_load_n(&t->rq_cpu, __ATOMIC_RELAXED) != owner) {
            spin_unlock_irqrestore(&cpu->rq_lock, flags);
            continue;
        }
        unlink_from(cpu, t);
        __atomic_store_n(&t->rq_cpu, -1, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&cpu->rq_lock, flags);
        return;
    }
}

extern void swtch(u64 *old_slot, u64 *new_slot);
void tss_set_rsp0(u64 rsp);


void sched_maybe_preempt(struct intr_frame *f)
{
    struct cpu_info *ci = this_cpu_data();
    if (!ci->need_resched || !current) return;
    struct task *me = current;
    if (me->state != T_RUNNING) return;

    if ((f->cs & 3) != 3 && me->pid != 0) {
        if (!preemptible()) {
            ci->preempt_deferred++;
            return;
        }
        ci->need_resched = false;
        if (!__schedule()) return; /* nobody else was runnable */
        this_cpu_data()->preempt_kernel++;
        me->nivcsw++;
        return;
    }

    ci->need_resched = false;
    if (!__schedule()) return;
    if (me->pid != 0) me->nivcsw++;
}

/* Boot watchdog: say on the screen the first time ring 3 is reached -- a
 * boot that never gets there then has a last line that means something. */
static bool user_seen;

static void user_seen_check(void)
{
    extern bool diag;
    if (!diag || user_seen || !current || current->pid == 0 || !current->tf) return;
    if ((current->tf->cs & 3) != 3) return;
    user_seen = true;
    kprintf("[sched] user mode reached: pid=%u %s rip=%#lx\n", current->pid,
            current->name, current->tf->rip);
}

/* A CPU that stops taking timer interrupts is what a wedge leaves behind.
 * Scan every 2 s from whichever CPU gets here, and report through the raw
 * path (serial + bottom text row, no locks) so a stuck console cannot hide it. */
extern volatile u32 boot_stage;
extern volatile const char *sysfs_busy;

static void stall_check(void)
{
    static u64 prev[MAX_CPUS];
    static u32 reporting;
    static u64 last_tsc;
    struct cpu_info *ci = this_cpu_data();
    if (!ci || ci->id >= MAX_CPUS) return;

    u64 tpm = tsc_per_ms();
    if (!tpm) return;
    u64 now = rdtsc();
    if (last_tsc && now - last_tsc < 1800 * tpm) return; /* one scan per ~2 s */
    if (__atomic_exchange_n(&reporting, 1u, __ATOMIC_ACQ_REL)) return;
    last_tsc = now;

    u32 stuck = 0;
    for (u32 i = 0; i < MAX_CPUS; i++) {
        struct cpu_info *c = &cpu_table[i];
        if (!c->started) continue;
        u64 t = c->ticks[0] + c->ticks[1] + c->ticks[2];
        if (!t || t != prev[i]) { prev[i] = t; continue; }
        stuck |= 1u << i; /* not a single tick in the last window */
    }
    if (stuck) {
        console_raw_printf("[stall] j=%lu stage=%u stuck=%#x busy=%s",
                           (unsigned long)jiffies, (unsigned)boot_stage, stuck,
                           sysfs_busy ? (const char *)sysfs_busy : "-");
        for (u32 i = 0; i < MAX_CPUS; i++) {
            struct cpu_info *c = &cpu_table[i];
            if (!c->started) continue;
            struct task *t = c->_current;
            u64 tk = c->ticks[0] + c->ticks[1] + c->ticks[2];
            console_raw_printf("[stall] c%u st=%u t=%lu d=%u w=%#lx me=%u/%d sys=%u", i,
                               (stuck & (1u << i)) != 0,
                               (unsigned long)tk, (unsigned)c->spin_depth,
                               (unsigned long)c->wait_lock, t ? t->pid : 0,
                               t ? (int)t->state : -1, t ? t->last_sys : 0);
        }
    }
    __atomic_store_n(&reporting, 0u, __ATOMIC_RELEASE);
}

/* Every 5 s: per-CPU tick count and current pid, then who is asleep and in
 * which syscall.  This is the only line that says "still alive" when no
 * program is talking to the console. */
#define HB_MAX 200
static size_t hb_str(char *b, size_t n, const char *s)
{
    while (*s && n < HB_MAX - 1) b[n++] = *s++;
    b[n] = 0;
    return n;
}

static size_t hb_num(char *b, size_t n, u64 v)
{
    char t[24];
    int i = 0;
    do { t[i++] = (char)('0' + v % 10); v /= 10; } while (v && i < 23);
    while (i > 0 && n < HB_MAX - 1) b[n++] = t[--i];
    b[n] = 0;
    return n;
}

static void heartbeat(void)
{
    extern bool diag;
    static u64 last_tsc;
    static u32 busy;
    if (!diag) return;
    u64 tpm = tsc_per_ms();
    u64 now = rdtsc();
    if (!tpm || (last_tsc && now - last_tsc < 5000 * tpm)) return;
    if (__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQ_REL)) return;
    last_tsc = now;

    char b[HB_MAX];
    size_t n = hb_str(b, 0, "[hb] j=");
    n = hb_num(b, n, jiffies);
    for (u32 i = 0; i < MAX_CPUS; i++) {
        struct cpu_info *c = &cpu_table[i];
        if (!c->started) continue;
        struct task *t = c->_current;
        n = hb_str(b, n, " c");
        n = hb_num(b, n, i);
        n = hb_str(b, n, "=");
        n = hb_num(b, n, c->ticks[0] + c->ticks[1] + c->ticks[2]);
        n = hb_str(b, n, "/");
        n = hb_num(b, n, t ? t->pid : 0);
    }
    n = hb_str(b, n, " sleep:");
    int cnt = 0;
    for (int i = 1; i < NR_TASKS && cnt < 6; i++) {
        struct task *t = &task_table[i];
        if (!t->pid || !t->mm || t->state != T_SLEEPING) continue;
        n = hb_str(b, n, " ");
        n = hb_num(b, n, t->pid);
        n = hb_str(b, n, "/");
        n = hb_str(b, n, syscall_name(t->last_sys));
        cnt++;
    }
    if (!cnt) n = hb_str(b, n, " none");
    kprintf("%s\n", b);
    __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
}

void sched_tick(void)
{
    user_seen_check();
    stall_check();
    heartbeat();

    for (int i = 1; i < NR_TASKS; i++) {
        struct task *t = &task_table[i];
        if (t->state == T_SLEEPING && jiffies >= t->sleep_until) {
            t->state = T_RUNNABLE;
            runqueue_add(t);
            this_cpu_data()->need_resched = true;
        }
    }

    if (!current || current->pid == 0) return; /* no quantum to burn on idle */

    sched_balance();
}

void sched_balance(void)
{
    struct cpu_info *self = this_cpu_data();
    if (runq_len(self) < 2) return;

    struct cpu_info *dst = NULL;
    for (u32 i = 0; i < MAX_CPUS && !dst; i++) {
        struct cpu_info *c = &cpu_table[i];
        if (c == self || !c->started || !c->idle) continue;
        if (c->_current != c->idle) continue; /* advisory: may be stale */
        if (runq_len(c)) continue;
        dst = c;
    }
    if (!dst) return;

    struct task *moved = NULL;
    struct rq_pair g = rq_lock_pair(self, dst);
    for (struct task *t = self->runq_head.rq_next;
         t != &self->runq_head; t = t->rq_next) {
        if (__atomic_load_n(&t->cpu_id, __ATOMIC_RELAXED) != (u32)-1) continue;
        if (!cpu_allowed(t, dst)) continue;
        moved = t;
        break;
    }
    if (moved) {
        unlink_from(self, moved);
        __atomic_store_n(&moved->rq_cpu, (int)dst->id, __ATOMIC_RELEASE);
        enqueue_on(dst, moved);
    }
    rq_unlock_pair(&g);

    if (moved) apic_send_ipi(dst->apic_id, IPI_VECTOR_RESCHEDULE, 0, 1);
}

void sched_pull_one(void)
{
    struct cpu_info *self = this_cpu_data();
    if (runq_len(self)) return;

    struct cpu_info *src = NULL;
    u32 best = 0;
    for (u32 i = 0; i < MAX_CPUS; i++) {
        struct cpu_info *c = &cpu_table[i];
        if (c == self || !c->started) continue;
        u32 n = runq_len(c);
        if (n > best) {
            best = n;
            src = c;
        }
    }
    if (!src) return;

    struct task *moved = NULL;
    struct rq_pair g = rq_lock_pair(self, src);
    for (struct task *t = src->runq_head.rq_next;
         t != &src->runq_head; t = t->rq_next) {
        if (__atomic_load_n(&t->cpu_id, __ATOMIC_RELAXED) != (u32)-1) continue;
        if (!cpu_allowed(t, self)) continue;
        moved = t;
        break;
    }
    if (moved) {
        unlink_from(src, moved);
        __atomic_store_n(&moved->rq_cpu, (int)self->id, __ATOMIC_RELEASE);
        enqueue_on(self, moved);
    }
    rq_unlock_pair(&g);
}

bool sched_wake_task(struct task *t)
{
    if (!t) return false;
    /* CAS: atomic sleep check + state change, no lost-wake window */
    if (__sync_val_compare_and_swap(&t->state, T_SLEEPING, T_RUNNABLE) != T_SLEEPING)
        return false;
    runqueue_add(t);
    if (this_cpu_data()->idle && this_cpu_data()->_current == this_cpu_data()->idle)
        this_cpu_data()->need_resched = true;
    return true;
}

void schedule(void)
{
    if (!current) panic("schedule without current");
    struct cpu_info *ci0 = this_cpu_data();
    if (ci0 && ci0->preempt_count)
        panic("schedule with %u preempt-disabled region(s) (%u spinlock(s))",
              (unsigned)ci0->preempt_count, (unsigned)ci0->spin_depth);
    (void)__schedule();
}

static bool __schedule(void)
{
    bool switched = false;
    u64 fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl));
    bool cli_state = !!(fl & 0x200);

    struct task *next = pick_next();

    if (!next) {
        if (current->state == T_RUNNING || current->state == T_RUNNABLE) {
            if (current->pid != 0) current->quantum = 6;
            goto out;
        }
        /* current cannot run: switch to this CPU's idle task. */
        next = this_cpu_data()->idle;
        if (!next || next == current) {
            if (current->state == T_RUNNABLE && current->pid != 0) { current->state = T_RUNNING; }
            goto out;
        }
    } else if (next == current) {
        if (current->state == T_RUNNING && current->pid != 0) current->quantum = 6;
        goto out;
    }

    if (current->state == T_RUNNING && current->pid != 0) {
        current->state = T_RUNNABLE;
        runqueue_add_local(current);
    }
    switched = true;
    switch_to(next); /* pick_next() already took it off this CPU's queue */

out:
    if (cli_state) __asm__ volatile("sti");
    return switched;
}


static void switch_to(struct task *next)
{
    struct task *prev = current;
    extern bool g_pti_on;
    extern bool g_pcid_on;
    next->state = T_RUNNING;
    next->quantum = 6;
    next->cpu_id = this_cpu_data()->id;

    /* P2 KPTI: per-task CR3 pair + real kernel stack top.  cur_kstack_top
     * is read by the entry stub on every ring3 interrupt/syscall, so it is
     * updated unconditionally; kthreads (mm=&kernel_mm, no uroot) and
     * pti=off keep both CR3 slots 0, which the stubs treat as "PTI off". */
    this_cpu_data()->cur_kstack_top = (u64)next->kstack_top;
    pti_refresh_current(next);
    /* P2: unconditional -- under PTI tss_set_rsp0 pins TSS.rsp0 on the
     * trampoline stack (and self-heals any gdt_fill_one memset in between;
     * cpu_init's gdt_init() runs AFTER pti_init and zeroes rsp0). */
    tss_set_rsp0((u64)next->kstack_top);
    if (prev != next) {
        __atomic_fetch_add(&sched_ctxt, 1, __ATOMIC_RELAXED);
        if (prev) {
            __atomic_fetch_add(&prev->nvcsw, 1, __ATOMIC_RELAXED);
            prev->last_cpu = prev->cpu_id; /* still valid here */
        }
        u64 cr3_now;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cr3_now));
        struct cpu_info *ci = this_cpu_data();
        if (prev && prev->mm)
            __atomic_fetch_and(&prev->mm->active_cpus, ~(1ULL << ci->id),
                               __ATOMIC_RELEASE);
        if (next->mm)
            __atomic_fetch_or(&next->mm->active_cpus, 1ULL << ci->id,
                              __ATOMIC_ACQUIRE);
        if (cr3_now != next->mm->pml4) {
            extern void vmm_switch_to_pcid(u64 root, u16 pcid);
            vmm_switch_to_pcid(next->mm->pml4, next->mm->pcid);
            /* P2: the switch-in only flushes the kernel tag; a sleeping
             * period may have left stale user-tag (pcid|0x800) entries on
             * this cpu.  Drop them before ring 3 can run. */
            if (g_pti_on && g_pcid_on && next->mm->uroot)
                invpcid_single_context(((u64)next->mm->pcid & 0x3FF) | 0x800);
        }
    }

    this_cpu_data()->_current = next;
    if (prev) {
        prev->user_fs = rdmsr(MSR_IA32_FS_BASE);
        prev->user_gs = rdmsr(MSR_IA32_KERNEL_GS_BASE);
    }
    wrmsr(MSR_IA32_FS_BASE, next->user_fs);
    wrmsr(MSR_IA32_KERNEL_GS_BASE, next->user_gs);
    this_cpu_data()->switch_prev = prev;
    swtch((u64 *)&prev->ctx, &next->ctx.sp);
    switch_finish();
}

void switch_finish(void)
{
    struct cpu_info *cpu = this_cpu_data();
    struct task *from = cpu->switch_prev;

    if (!from) return;
    cpu->switch_prev = NULL;

    __sync_synchronize();
    __atomic_store_n(&from->cpu_id, (u32)-1, __ATOMIC_RELEASE);

    if (from->state != T_RUNNABLE || from->rq_cpu != -1) return;

    u64 flags;
    spin_lock_irqsave(&cpu->rq_lock, &flags);
    if (enqueue_claim(cpu, from)) cpu->need_resched = true;
    spin_unlock_irqrestore(&cpu->rq_lock, flags);
}


