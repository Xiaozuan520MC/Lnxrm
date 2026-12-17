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

/* Round-robin preemptive scheduler with per-CPU FIFO run queues.
 * A RUNNABLE task sits on exactly one queue and task->rq_cpu names it
 * (-1 == not queued); enqueue appends at the tail, pick takes from the
 * head.  One global runq_lock, always taken with interrupts off, serializes
 * every enqueue/dequeue/pick.  A CPU's idle task is never on any queue. */
#include <sys/sched.h>
#include <sys/percpu.h>
#include <console.h>
#include <mm/mm.h>
#include <cpu.h>
#include <sys/spinlock.h>
#include <apic.h>
#include <sys/smp.h>
#include <fs/disk.h>

/* ---- spinlock: busy-wait mutual exclusion for SMP ------------------------
 * Lives here rather than in a file of its own because this kernel's spinlocks
 * exist *for* the scheduler -- runq_lock below is the reason they have to be
 * irqsave at all -- and a twenty-line primitive did not merit a translation
 * unit.  Reference: Linux kernel/locking/spinlock.c.
 *
 * The irqsave variant is the default: every lock here except the one named
 * in spin_lock_irqon() can be taken from interrupt context (handlers print,
 * the tick calls the scheduler), so a lock held with interrupts on would
 * self-deadlock when the same CPU re-enters it from an IRQ.
 * spin_lock_irqon() takes just that shape, for exactly one lock and
 * under the contract spelled out in <sys/spinlock.h>. Static
 * initialization goes through SPINLOCK_INIT. */
void spin_lock_irqsave(spinlock_t *l, u64 *flags)
{
    u64 fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl));
    *flags = fl;
    while (__sync_lock_test_and_set(&l->locked, 1));
    __sync_synchronize();
}

void spin_unlock_irqrestore(spinlock_t *l, u64 flags)
{
    __sync_synchronize();
    __sync_lock_release(&l->locked);
    __asm__ volatile("push %0; popfq" ::"r"(flags) : "memory");
}

/* same mutual exclusion, interrupt state left alone -- this lock never
 * cli's and never restores a saved IF.  Every current caller already runs
 * at IF=0 (interrupt-gate entry), so this is a contract change, not a
 * behavioural one: it drops the cli/popfq pair and keeps the lock correct
 * for a future IF-on kernel path, where irqsave would stop this
 * CPU's tick for the length of each FS operation. */
void spin_lock_irqon(spinlock_t *l)
{
    while (__sync_lock_test_and_set(&l->locked, 1));
    __sync_synchronize();
}

void spin_unlock_irqon(spinlock_t *l)
{
    __sync_synchronize();
    __sync_lock_release(&l->locked);
}

/* (panic side door): a panic that fires while holding this very lock
 * must still be able to reach `hlt`, so the panic path acquires without
 * ever waiting.  On denial interrupts are restored and nothing changes. */
bool spin_trylock_irqsave(spinlock_t *l, u64 *flags)
{
    u64 fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl));
    *flags = fl;
    if (__sync_lock_test_and_set(&l->locked, 1)) {
        __asm__ volatile("push %0; popfq" ::"r"(fl) : "memory");
        return false;
    }
    __sync_synchronize();
    return true;
}

static struct task task_table[NR_TASKS];

/* Every idle task parks on the kernel master table and owns no user memory,
 * so they all share this one mm.  It is never put: an idle is never reaped,
 * and the master page table is not an mm_put()'s to destroy (pml4 == 0 means
 * exactly that to mm_put).  pml4 is filled in at sched_init time. */
static struct mm_struct kernel_mm;

/* The kernel's own execution contexts are tasks too.  KTEST runs the whole
 * self-test suite on the BSP idle before the first user process exists, and
 * those cases use descriptors, the cwd and signal dispositions like any other
 * code -- so an idle carries a static set of the same resources, handed out
 * once here and never put (an idle never exits).  Otherwise current->files
 * would be NULL for the one context that cannot fork one. */
static struct files_struct kernel_files;
static struct fs_struct kernel_fs;
static struct sighand kernel_sig;
/* one monotonic generation handed out on every slot claim, guarded by
 * task_table_lock.  It is global rather than per-slot on purpose: two *live*
 * slots may both be on their first occupant (generation 1 each), and only a
 * value no other slot can hold makes a stale (pid, gen) reference unambiguous
 * even after pid_counter wraps. */
static u32 task_generation_counter;

/* Global lock covering all per-CPU run queues. Always taken irqsave. */
static spinlock_t runq_lock = SPINLOCK_INIT;
/* Guards task_table allocation state (T_UNUSED <-> in-use). */
static spinlock_t task_table_lock = SPINLOCK_INIT;

/* In SMP mode, `current` is a function reading from per-CPU data. */
#ifndef CONFIG_SMP
struct task *current;
#else
struct task *get_current(void)
{ return this_cpu_data()->_current; }
#endif

/* Diagnostic only: which LIVE task, if any, owns address-space root `pml4`.
 * The #PF report calls this when CR3 != current->mm->pml4: an owner means the
 * CPU is paging with another task's (still valid) tables, no owner means
 * the root was destroyed -- execve frees the old pml4 -- and its frame has
 * been recycled, so the CPU is walking garbage.  Walks the whole table on
 * purpose: this only runs from the exception path. */
struct task *task_find_by_pml4(u64 pml4)
{
    if (!pml4) return NULL;
    for (int i = 0; i < NR_TASKS; i++) {
        struct task *t = &task_table[i];
        if (t->state != T_UNUSED && t->mm->pml4 == pml4) return t;
    }
    return NULL;
}

static void switch_to(struct task *next);

/* Defined below; called from arch/x86_64/boot/entry64.S glue_first as well, so it must
 * stay global and its name is part of the asm/C seam. */
void switch_finish(void);

/* Per-CPU pick_next: find runnable task from this CPU's queue.
 * The head read runs under runq_lock: cross-CPU enqueues write that
 * pointer (and a linked-in task's rq_next), so reading it bare would race
 * them.  The critical section is one pointer read; removal of the picked
 * task happens in runqueue_remove, under the same lock. */
static struct task *pick_next(void)
{
    struct cpu_info *cpu = this_cpu_data();
    u64 flags;
    struct task *head;
    spin_lock_irqsave(&runq_lock, &flags);
    head = cpu->runq_head.rq_next;
    spin_unlock_irqrestore(&runq_lock, flags);
    if (head == &cpu->runq_head) return NULL;
    return head;
}

/* Queue depth of one CPU's run queue (call with runq_lock held). */
static u32 runq_len(struct cpu_info *c)
{
    u32 n = 0;
    for (struct task *t = c->runq_head.rq_next; t != &c->runq_head; t = t->rq_next)
        n++;
    return n;
}

/* Choose the CPU that should receive `t`:
 *   1. This CPU if it is idle — the caller is awake here already, so the
 *      task runs with zero IPI/HLT-wakeup cost.
 *   2. Else any idle AP — spreads work off the BSP and keeps the BSP's
 *      queue empty for device IRQs (IOAPIC routes every IRQ to it).
 *   3. Else all CPUs are busy: the shortest queue, so a CPU that keeps
 *      forking cannot pile everything on itself while another drains.
 * Reads of c->idle/_current are advisory (taken under runq_lock but
 * written without it): a stale "idle" just costs one pointless IPI, and
 * a stale "busy" falls through to the next candidate. */
static struct cpu_info *preferred_cpu(void)
{
    struct cpu_info *self = this_cpu_data();

    if (self->started && self->idle && self->_current == self->idle) return self;

    for (u32 i = 1; i < MAX_CPUS; i++) {
        struct cpu_info *c = &cpu_table[i];
        if (c != self && c->started && c->idle && c->_current == c->idle) return c;
    }

    struct cpu_info *best = self;
    u32 best_len = runq_len(self);
    for (u32 i = 0; i < MAX_CPUS; i++) {
        struct cpu_info *c = &cpu_table[i];
        if (c == self || !c->started) continue;
        u32 n = runq_len(c);
        if (n < best_len) {
            best = c;
            best_len = n;
        }
    }
    return best;
}

/* Enqueue `t` at the TAIL of `cpu`'s queue. Caller holds runq_lock.
 * tail insertion is what makes the queue round-robin a fresh wake
 * (or a requeued current) waits behind what is already there instead of
 * barging in at the head, where continuous contention could starve it.
 * The walk is at most NR_TASKS-1 pointer hops, under a lock whose critical
 * sections are a few pointer stores. */
static void enqueue_on(struct cpu_info *cpu, struct task *t)
{
    struct task *sentinel = &cpu->runq_head;
    t->rq_cpu = (int)cpu->id;
    t->rq_next = sentinel;
    struct task *p = sentinel;
    while (p->rq_next && p->rq_next != sentinel) p = p->rq_next;
    p->rq_next = t;
}

/* Add task to a run queue using the placement policy (self / idle CPU /
 * shortest queue). ONLY for tasks that are not executing anywhere
 * (sleepers being woken, fresh work): a running task's context is only
 * saved by its own swtch(), so parking it on a remote queue lets that
 * CPU schedule() it before this CPU has switched away — double run.
 * The outgoing current is requeued with runqueue_add_local() instead. */
void runqueue_add(struct task *t)
{
    u64 flags;
    spin_lock_irqsave(&runq_lock, &flags);
    if (t->rq_cpu != -1) {
        /* already queued somewhere */
        spin_unlock_irqrestore(&runq_lock, flags);
        return;
    }
    struct cpu_info *cpu = preferred_cpu();
    enqueue_on(cpu, t);
    spin_unlock_irqrestore(&runq_lock, flags);

    if (cpu == this_cpu_data()) {
        /* Local enqueue: flag it so a returning-to-user (or idle) context
         * reschedules immediately instead of waiting up to a full tick. */
        this_cpu_data()->need_resched = true;
    } else if (cpu->started) {
        /* Wake a remote idle out of HLT; reschedule_ipi_handler sets
         * need_resched so the interrupted context preempts on return. */
        apic_send_ipi(cpu->apic_id, IPI_VECTOR_RESCHEDULE, 0, 1);
    }
}

/* Requeue the outgoing current on THIS CPU's queue. Staying local is
 * both safe (we finish switch_to before anyone else can pick it up)
 * and cheap (no IPI); cross-CPU balancing happens on wakeups instead. */
void runqueue_add_local(struct task *t)
{
    u64 flags;
    spin_lock_irqsave(&runq_lock, &flags);
    if (t->rq_cpu != -1) {
        spin_unlock_irqrestore(&runq_lock, flags);
        return;
    }
    enqueue_on(this_cpu_data(), t);
    spin_unlock_irqrestore(&runq_lock, flags);
}

/* Remove task from whichever run queue owns it (task->rq_cpu).
 * Safe no-op if the task is not currently queued (running tasks live
 * off-queue; rq_cpu == -1). */
void runqueue_remove(struct task *t)
{
    u64 flags;
    spin_lock_irqsave(&runq_lock, &flags);
    int owner = t->rq_cpu;
    if (owner >= 0 && owner < (int)MAX_CPUS) {
        struct cpu_info *cpu = &cpu_table[owner];
        struct task *p = &cpu->runq_head;
        while (p->rq_next && p->rq_next != &cpu->runq_head && p->rq_next != t) p = p->rq_next;
        if (p->rq_next == t) p->rq_next = t->rq_next;
    }
    t->rq_next = NULL;
    t->rq_cpu = -1;
    spin_unlock_irqrestore(&runq_lock, flags);
}

extern void swtch(u64 *old_slot, u64 *new_slot);
void tss_set_rsp0(u64 rsp);

void sched_init(void)
{
    u64 flags;
    spin_lock_irqsave(&task_table_lock, &flags);
    memset(task_table, 0, sizeof(task_table));
    for (int i = 0; i < NR_TASKS; i++) {
        task_table[i].rq_cpu = -1; /* memset would leave 0 == "CPU 0"! */
        task_table[i].cpu_id = -1;
    }
    spin_unlock_irqrestore(&task_table_lock, flags);

    /* init BSP per-cpu data */
    struct cpu_info *bsp = this_cpu_data();
    bsp->id = 0;
    bsp->bsp = true;
    bsp->started = true;
    bsp->need_resched = false;

    /* set up idle task (pid 0) in task_table */
    struct task *idle = &task_table[0];
    idle->pid = 0;
    strcpy(idle->name, "idle");
    idle->state = T_RUNNING;
    idle->cpu_id = 0;
    idle->rq_cpu = -1;
    /* Idle must map the kernel PML4: switch_to() compares the incoming
     * mm->pml4 against the live CR3 whenever it changes tasks, and a zero CR3
     * would triple-fault the moment we park on idle. */
    kernel_mm.refcnt = 1;
    kernel_mm.pml4 = master_pml4_phys();
    idle->mm = &kernel_mm;
    /* the kernel's own resource set: never put, never reaped (see above). */
    kernel_files.refcnt = 1;
    kernel_fs.refcnt = 1;
    strcpy(kernel_fs.cwd, "/");
    kernel_sig.refcnt = 1;
    idle->files = &kernel_files;
    idle->fs = &kernel_fs;
    idle->sig = &kernel_sig;
    /* idle guards kernel integrity -- highest tier, and it never
     * makes a syscall (syscall_entry BUG_ONs on kxld). */
    idle->cred.kind = CRED_KXLD;
    idle->cred.uid = CRED_UID_PRIV;

    /* BSP current = idle; expose it to preferred_cpu()/AP bring-up. */
    bsp->idle = idle;
    bsp->_current = idle;

    /* set GS base for BSP */
    cpu_set_gs_base((u64)bsp);

    kprintf("[sched] task table %d slots, BSP idle ready\n", NR_TASKS);
}

/* Create a fresh idle task for the given CPU. Never enqueued. */
struct task *sched_create_idle(int cpu_id)
{
    u64 flags;
    struct task *t = NULL;
    spin_lock_irqsave(&task_table_lock, &flags);
    /* index 0 is the BSP idle; AP idles start at 1 */
    for (int i = (cpu_id == 0 ? 0 : 1); i < NR_TASKS; i++) {
        if (task_table[i].state == T_UNUSED) {
            task_table[i].state = T_EMBRYO;
            t = &task_table[i];
            break;
        }
    }
    spin_unlock_irqrestore(&task_table_lock, flags);
    if (!t) return NULL;

    t->pid = 0;
    if (cpu_id == 0)
        strcpy(t->name, "idle");
    else {
        /* "apN" — short enough for TASK_NAME_LEN */
        t->name[0] = 'a';
        t->name[1] = 'p';
        t->name[2] = (char)('0' + cpu_id);
        t->name[3] = 0;
    }
    t->state = T_RUNNING;
    t->cpu_id = cpu_id;
    t->rq_cpu = -1;
    t->rq_next = NULL;
    t->con_next = NULL;
    t->parent_pid = 0; /* an idle task has no parent */
    t->parent_gen = 0;
    /* and no segment bases either.  This slot was claimed straight
     * straight from the table rather than through task_alloc_slot(), so it
     * may be carrying a dead occupant's -- and switch_to() installs whichever
     * pair it finds on every switch to an idle task.  An idle never returns
     * to ring 3, but the MSRs it parks there must still be this task's own
     * (which is to say: none). */
    t->user_fs = 0;
    t->user_gs = 0;
    t->kstack = NULL;
    t->kstack_top = NULL;
    /* Same justification as BSP idle: switch_to may load this as CR3.  The
     * shared kernel mm already carries the master table (sched_init), and the
     * shared kernel resource set keeps descriptor/cwd/signal state valid if
     * an AP ever runs kernel code that wants them. */
    t->mm = &kernel_mm;
    t->files = &kernel_files;
    t->fs = &kernel_fs;
    t->sig = &kernel_sig;
    t->ctx.sp = 0; /* filled by first swtch() away from this idle */
    /* every per-CPU idle is kxld, the kernel-protecting tier. */
    t->cred.kind = CRED_KXLD;
    t->cred.uid = CRED_UID_PRIV;
    return t;
}

void sched_maybe_preempt(struct intr_frame *f)
{
    if (!this_cpu_data()->need_resched || !current) return;
    if (current->state != T_RUNNING) return;
    /* User tasks only preempt on ring-3 return; the idle task (pid 0)
     * may also be preempted from its sti;hlt loop (kernel mode) so a
     * cross-CPU runqueue_add can land work without waiting for the
     * next explicit schedule() at the bottom of the idle loop. */
    if ((f->cs & 3) == 3 || current->pid == 0) {
        this_cpu_data()->need_resched = false;
        schedule();
    }
}

void sched_tick(void)
{
    /* Wake sleepers FIRST — must run even when idle is current, or a
     * nanosleep that switched to idle never gets picked up again
     * (PIT only fires on the BSP, so an early return on idle must not
     * skip this loop). */
    for (int i = 1; i < NR_TASKS; i++) {
        struct task *t = &task_table[i];
        if (t->state == T_SLEEPING && jiffies >= t->sleep_until) {
            t->state = T_RUNNABLE;
            runqueue_add(t);
            this_cpu_data()->need_resched = true;
        }
    }

    if (!current || current->pid == 0) return; /* no quantum to burn on idle */
}

/* Wake ONE parked task: the exact dance send_signal / sched_tick perform
 * inline (T_SLEEPING -> T_RUNNABLE + runqueue_add), extracted so input_wait
 * can reuse it.  The transition itself is lock-free like those callers:
 * runqueue_add() takes runq_lock internally, so wrapping THIS in a second
 * runq_lock acquire would self-deadlock the waker (observed as an infinite
 * spin in spin_lock_irqsave from the input-wait wake).  Double-wake is not
 * a hazard: both wakers read T_SLEEPING, both write T_RUNNABLE, and
 * runqueue_add() re-checks rq_cpu under its own lock, making the second
 * call a no-op.  Defensive: NULL or a task not in T_SLEEPING answers false
 * and touches nothing, so producer code and test fakes can call it without
 * a guard of their own.
 *
 * Caller must NOT hold evq_lock: runqueue_add takes runq_lock below, and
 * runq_lock must never nest inside evq_lock. */
bool sched_wake_task(struct task *t)
{
    if (!t || t->state != T_SLEEPING) return false;
    t->state = T_RUNNABLE;
    runqueue_add(t);
    /* Nudge this CPU's scheduler if it is idle (no IPI here: cross-CPU
     * wakeups are picked up by the target's tick, same as nanosleep). */
    if (this_cpu_data()->idle && this_cpu_data()->_current == this_cpu_data()->idle)
        this_cpu_data()->need_resched = true;
    return true;
}

void schedule(void)
{
    if (!current) panic("schedule without current");
    bool cli_state = false;
    u64 fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl));
    cli_state = !!(fl & 0x200);

    struct task *next = pick_next();

    if (!next) {
        /* This CPU's queue is empty.
         *  - If current can still run (RUNNABLE/RUNNING user), just
         *    refresh its quantum and return (we are the only choice).
         *  - If current cannot run (SLEEPING/STOPPED/ZOMBIE — the
         *    caller already set state and expects us to leave), fall
         *    through to idle; a busy-loop here would spin
         *    forever with IF=0 (the nanosleep hang / exit deadlock). */
        if (current->state == T_RUNNING || current->state == T_RUNNABLE) {
            if (current->pid != 0) current->quantum = 6;
            goto out;
        }
        /* current cannot run: switch to this CPU's idle task. */
        next = this_cpu_data()->idle;
        if (!next || next == current) {
            /* No idle available (should not happen once sched_init /
             * ap_main are correct). Last resort: requeue a runnable
             * current, otherwise just leave. */
            if (current->state == T_RUNNABLE && current->pid != 0) { current->state = T_RUNNING; }
            goto out;
        }
        /* Do NOT requeue a non-running current here — handle below. */
    } else if (next == current) {
        if (current->state == T_RUNNING && current->pid != 0) current->quantum = 6;
        /* A task that is current should never sit on a runqueue; drop
         * a stale entry if one exists (e.g. raced wake while sleeping). */
        if (current->rq_cpu != -1) runqueue_remove(current);
        goto out;
    }

    /* Requeue current only if it is a non-idle task that can still run.
     * Idle is never enqueued; SLEEPING/STOPPED/ZOMBIE stay off-queue so
     * a later wake (send_signal / sched_tick) can runqueue_add them.
     * Local requeue is mandatory here: current's context only becomes
     * valid for another CPU after this function's switch_to — parking it
     * on a remote queue would let that CPU pick it too early (double run). */
    if (current->state == T_RUNNING && current->pid != 0) {
        current->state = T_RUNNABLE;
        runqueue_add_local(current);
    }
    runqueue_remove(next); /* idle is rq_cpu==-1 → no-op */
    switch_to(next);

out:
    if (cli_state) __asm__ volatile("sti");
}

/* Entered from start_kernel on the BSP (and, after the first switch
 * away, whenever the BSP idle is scheduled back in). Never returns.
 *
 * the idle loop is also where the timer's armed block-cache writeback
 * runs.  It has to happen in a context with interrupts enabled, and this is
 * the one the kernel always returns to; the tick itself only sets a flag, so
 * no device transfer is ever started from an IRQ handler. */
void idle_loop(void)
{
    for (;;) {
        blk_cache_kick();
        schedule();
        __asm__ volatile("sti; hlt");
    }
}

static void switch_to(struct task *next)
{
    struct task *prev = current;
    next->state = T_RUNNING;
    next->quantum = 6;
    next->cpu_id = this_cpu_data()->id;
    /* NOT "prev->cpu_id = -1" here.  prev is still executing this function
     * (it is about to enter swtch()), so publishing "off CPU" this early
     * lets a reaper on another CPU free prev's kernel stack while swtch()'s
     * ret -- and, for a dying task, sys_exit's tail -- is still running on
     * it: a #DF with rsp inside a recycled stack.  The clear happens on the
     * INCOMING side, in switch_finish(), once this CPU is provably no
     * longer on prev's stack (Linux's finish_task_switch). */

    tss_set_rsp0((u64)next->kstack_top);
    /* Load the next address space by comparing against the LIVE CR3, never
     * against prev->mm->pml4.  "CR3 == current->mm->pml4" is an invariant this
     * kernel cannot actually guarantee -- sys_execve() loads the new root
     * before it publishes current->mm->pml4 -- and comparing against prev->mm->pml4
     * lets a desync survive every later switch between tasks whose pml4
     * happen to compare equal, so the task runs ring-3 code against somebody
     * else's page tables (#PF on an instruction fetch, while the report walks
     * current->mm->pml4 and cheerfully prints "present").  Reading CR3 costs
     * one instruction and makes every switch self-healing. */
    if (prev != next) {
        u64 cr3_now;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cr3_now));
        if (cr3_now != next->mm->pml4) vmm_switch_to(next->mm->pml4);
    }

    this_cpu_data()->_current = next;
    /* The ring-3 segment bases.  IA32_FS_BASE and
     * IA32_KERNEL_GS_BASE are per-CPU but the values they hold are per-task,
     * so the swap belongs on this seam -- and both halves belong on the
     * INCOMING side of swtch(), not split across it.  A task resumed from
     * swtch() would find whichever pair whoever switched to it left there,
     * and a brand-new one going through glue_first has never returned from a
     * swtch at all, so a post-swtch restore would never run for it: the only
     * ordering that covers both is "save outgoing, install incoming, then
     * switch".  Nothing can observe the swap in between -- we are in ring 0
     * the whole time, ring 0 never runs SWAPGS, and the interrupt stubs
     * branch on their frame's cs rather than on "is GS stale". */
    if (prev) {
        prev->user_fs = rdmsr(MSR_IA32_FS_BASE);
        prev->user_gs = rdmsr(MSR_IA32_KERNEL_GS_BASE);
    }
    wrmsr(MSR_IA32_FS_BASE, next->user_fs);
    wrmsr(MSR_IA32_KERNEL_GS_BASE, next->user_gs);
    /* Publish the outgoing task to the incoming side BEFORE the switch.
     * Whoever we land in -- this function on the way back from swtch(), or
     * glue_first for a brand-new task -- calls switch_finish() and clears
     * prev's cpu_id.  A NULL prev (first-ever switch out of a context with
     * no task) is simply left there; switch_finish ignores it. */
    this_cpu_data()->switch_prev = prev;
    swtch((u64 *)&prev->ctx, &next->ctx.sp);
    /* Resumed: the task WE switched to is running elsewhere now (or has
     * already moved on), so its switch_finish() has cleared our slot.  Ours
     * to do is the mirror image for the task that switched to us. */
    switch_finish();
}

/* Incoming half of a context switch.  Runs on the CPU that has just landed
 * in a new task, with that task's kernel stack live and the outgoing one
 * untouched since its swtch() saved the context.  Marking the outgoing task
 * "off CPU" here -- not in switch_to() -- is what makes cpu_id == -1 a
 * truthful "no CPU is executing on this stack" for kstack_free_off_cpu().
 * A fresh task reaches this from glue_first (before swapgs, so GS still
 * names the per-CPU block); a resumed one from switch_to's tail. */
void switch_finish(void)
{
    struct cpu_info *cpu = this_cpu_data();
    struct task *from = cpu->switch_prev;

    if (!from) return;
    cpu->switch_prev = NULL;
    /* Store order matters: everything from's swtch() saved must be visible
     * before cpu_id says it may be freed.  x86 orders stores, the fence
     * keeps the compiler from moving anything across the seam. */
    __sync_synchronize();
    from->cpu_id = (u32)-1;
}

long sys_nanosleep(u64 ns, struct lnxrm_timespec *urem)
{
    u64 ms = ns / 1000000;
    if (!ms) ms = 1; /* the tick is the finest granularity we have */
    u64 start = jiffies;
    u64 until = start + ms * HZ / 1000 + 1;
    bool interrupted = false;

    while ((i64)(jiffies - until) < 0) {
        /* Abort only for a signal that would actually do something: a
         * pending-but-ignored SIGCHLD must not cut the sleep short. */
        u64 ready = current->signal_pending & ~current->sig_blocked;
        interrupted = false;
        for (int s = 1; ready && s < _NSIG; s++) {
            if ((ready & (1ULL << s)) && !signal_ignored(current, s)) {
                interrupted = true;
                break;
            }
        }
        if (interrupted) break;

        current->sleep_until = until;
        current->state = T_SLEEPING;
        runqueue_remove(current);
        schedule();
    }

    if (urem) {
        /* Report what is left of the caller's own request, not of the
         * tick-rounded deadline, so the value is in the same units the
         * caller passed in. */
        i64 elapsed_ns = (i64)(jiffies - start) * (1000000000LL / HZ);
        i64 left_ns = (i64)ns - elapsed_ns;
        struct lnxrm_timespec rem;

        if (left_ns < 0) left_ns = 0;
        rem.tv_sec = left_ns / 1000000000LL;
        rem.tv_nsec = left_ns % 1000000000LL;
        if (copy_to_user(urem, &rem, sizeof(rem)) < 0) return LNXRM_EFAULT;
    }

    if (interrupted) return LNXRM_EINTR;
    return 0;
}

/* ---- task table helpers used by task.c ---- */
struct task *task_alloc_slot(void)
{
    for (;;) {
        u64 flags;
        struct task *t = NULL, *corpse = NULL;
        spin_lock_irqsave(&task_table_lock, &flags);
        for (int i = 1; i < NR_TASKS; i++) {
            if (task_table[i].state == T_UNUSED) {
                /* Claim immediately so a concurrent alloc cannot hand out
                 * the same slot. Caller may overwrite state to T_EMBRYO. */
                task_table[i].state = T_EMBRYO;
                task_table[i].pid = 0; /* drop the old pid NOW: until the
                  * caller assigns a fresh one, find_task(old_pid) must not
                  * match this half-built task. Every caller assigns its own
                  * pid right after alloc (fork/spawn/idle). */
                /* this claim is a NEW incarnation -- and none of the
                 * previous occupant's links may survive it.  parent is cleared
                 * here (not only where a caller remembers to set it) because
                 * kernel_spawn never assigned one: without this line a recycled
                 * slot would hand init the dead occupant's parent. */
                task_table[i].generation = ++task_generation_counter;
                task_table[i].parent_pid = 0;
                task_table[i].parent_gen = 0;
                task_table[i].con_next = NULL;
                task_table[i].rq_cpu = -1;
                task_table[i].rq_next = NULL;
                task_table[i].cpu_id = -1;
                /* and never the previous occupant's ring-3 segment
                 * bases -- switch_to() reinstalls them from here on every
                 * switch, so a recycled slot must start at "no base set". */
                task_table[i].user_fs = 0;
                task_table[i].user_gs = 0;
                /* Slots are reused without being cleared, so a recycled task
                 * must not inherit the previous occupant's signal state. */
                task_table[i].signal_pending = 0;
                task_table[i].sig_blocked = 0;
                task_table[i].sig_saved_blocked = 0;
                task_table[i].sig_in_handler = false;
                memset(&task_table[i].saved_tf, 0, sizeof(task_table[i].saved_tf));
                task_table[i].sig_fault_rip = 0;
                /* ...and never the previous occupant's working directory:
                 * every task starts at "/" (sys_chdir is the only writer
                 * of this field).  fs_alloc() below hands it a fresh one. */
                /* recycled slots start unprivileged. Callers that
                 * know better overwrite this at once (fork inherits, spawn
                 * is root, idle is kxld) -- but a slot must never hand a
                 * fresh task the previous occupant's tier. */
                task_table[i].cred.kind = CRED_USER;
                task_table[i].cred.uid = CRED_UID_USER;
                /* and never the previous occupant's stack watermark --
                 * a stale non-zero value would let a fresh task "grow" a stack
                 * it never mapped.  0 means "no stack tracked", so every growth
                 * attempt declines until exec/spawn/fork sets it. */
                task_table[i].ustack_lo = 0;
                /* A fresh slot is its own thread group until fork/spawn says
                 * otherwise, and it was cloned with no clear-tid word. */
                task_table[i].tgid = 0;
                task_table[i].clear_child_tid = 0;
                /* ...nor its process resources.  task_free_slot() put them
                 * before the slot came back here, so this is the belt to that
                 * pair of braces: a fresh task owns nothing until fork/spawn
                 * allocates (or clone shares) something. */
                task_table[i].mm = NULL;
                task_table[i].files = NULL;
                task_table[i].fs = NULL;
                task_table[i].sig = NULL;
                t = &task_table[i];
                break;
            }
            /* A zombie carrying the no-adopter marker (0,0) can never
             * be reaped by any waiter, so under slot pressure reclaim one
             * instead of answering NULL.  Claim it inside the lock so a
             * concurrent alloc cannot free the same corpse twice.  cpu_id
             * must already be -1: a zombie that has not completed its final
             * switch still owns its kernel stack (switch_finish has not run
             * on the CPU that took over from it). */
            if (!corpse && task_table[i].state == T_ZOMBIE &&
                task_table[i].parent_pid == 0 && task_table[i].parent_gen == 0 &&
                task_table[i].cpu_id == (u32)-1) {
                task_table[i].state = T_EMBRYO;
                corpse = &task_table[i];
            }
        }
        spin_unlock_irqrestore(&task_table_lock, flags);
        if (t) return t;
        if (!corpse) return NULL;
        kstack_free_off_cpu(corpse);
        corpse->kstack = NULL;
        /* An unreapable corpse (no adopter) is being reclaimed under slot
         * pressure: its resources go with it, by the same last-put rule a
         * reaped zombie follows. */
        mm_put(corpse->mm);
        corpse->mm = NULL;
        files_put(corpse->files);
        corpse->files = NULL;
        fs_put(corpse->fs);
        corpse->fs = NULL;
        sig_put(corpse->sig);
        corpse->sig = NULL;
        task_free_slot(corpse);
    }
}

void task_free_slot(struct task *t)
{
    if (!t) return;
    u64 flags;
    spin_lock_irqsave(&task_table_lock, &flags);
    /* Belt-and-suspenders: never free a task still linked on a queue. */
    if (t->rq_cpu != -1) {
        spin_unlock_irqrestore(&task_table_lock, flags);
        runqueue_remove(t);
        spin_lock_irqsave(&task_table_lock, &flags);
    }
    t->state = T_UNUSED;
    t->cpu_id = -1;
    t->rq_cpu = -1;
    t->rq_next = NULL;
    /* leave the table with no parent link naming the incarnation just
     * released.  sys_exit reparents orphans to init *before* a task can turn
     * into a zombie, so this normally finds nothing -- which is the point:
     * it turns "every caller remembered to reparent first" into a property of
     * the free itself.  A child found here would resolve its parent to NULL,
     * be invisible to init's waitpid, and its zombie would never be reaped. */
    struct task *init_t = NULL;
    for (int i = 0; i < NR_TASKS; i++)
        if (task_table[i].state != T_UNUSED && task_table[i].pid == 1)
            init_t = &task_table[i];
    for (int i = 0; i < NR_TASKS; i++) {
        struct task *c = &task_table[i];
        if (c == t || c->state == T_UNUSED) continue;
        if (c->parent_pid == t->pid && c->parent_gen == t->generation) {
            c->parent_pid = init_t ? init_t->pid : 0;
            c->parent_gen = init_t ? init_t->generation : 0;
        }
    }
    /* The process resources were put by the caller (reap / alloc) before the
     * slot came back: an mm or a descriptor table left here would be one
     * nobody owns.  Drop the pointers so a stale one can never be dereferenced
     * by the next occupant before fork/spawn installs its own. */
    t->mm = NULL;
    t->files = NULL;
    t->fs = NULL;
    t->sig = NULL;
    spin_unlock_irqrestore(&task_table_lock, flags);
}

struct task *find_task(u32 pid)
{
    u64 flags;
    struct task *t = NULL;
    /* Scan under the table lock: without it a concurrent
     * task_free_slot/task_alloc_slot can swap the slot mid-read (we
     * would observe pid from one occupant and state from the next).
     * The returned pointer is still racy afterwards — callers go
     * through send_signal's state recheck (kernel/sched/signal.c). */
    spin_lock_irqsave(&task_table_lock, &flags);
    for (int i = 0; i < NR_TASKS; i++) {
        if (task_table[i].state != T_UNUSED && task_table[i].pid == pid) {
            t = &task_table[i];
            break;
        }
    }
    spin_unlock_irqrestore(&task_table_lock, flags);
    return t;
}

/* the lookup a stale reference performs. find_task answers "whoever
 * holds this pid now", which is what kill()/waitpid() from user space mean; a
 * reference taken *against one incarnation* must also see that incarnation's
 * generation, or a recycled slot answers in someone else's name. */
struct task *find_task_gen(u32 pid, u32 gen)
{
    u64 flags;
    struct task *t = NULL;
    spin_lock_irqsave(&task_table_lock, &flags);
    for (int i = 0; i < NR_TASKS; i++) {
        if (task_table[i].state != T_UNUSED && task_table[i].pid == pid &&
            task_table[i].generation == gen) {
            t = &task_table[i];
            break;
        }
    }
    spin_unlock_irqrestore(&task_table_lock, flags);
    return t;
}

struct task *task_parent(struct task *t)
{
    if (!t || !t->parent_pid) return NULL;
    /* NULL when the slot was freed (state T_UNUSED) or claimed by a later
     * incarnation (generation differs) -- both mean "no parent to speak of"
     * rather than "a stranger wearing the old pid". */
    return find_task_gen(t->parent_pid, t->parent_gen);
}

struct task *task_iter(int *i)
{
    while (*i < NR_TASKS) {
        struct task *t = &task_table[(*i)++];
        if (t->state != T_UNUSED) return t;
    }
    return NULL;
}
