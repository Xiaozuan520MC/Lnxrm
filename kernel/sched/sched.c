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
 * head.  Each queue has its OWN lock (cpu_info.rq_lock), so a wake or a
 * pick on one CPU does not serialize against the other CPUs; a task moves
 * between queues only under both locks, always taken in CPU-id order.  A
 * CPU's idle task is never on any queue. */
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




/* ---- per-CPU run queue protocol ----------------------------------------
 *  - cpu_info.rq_lock protects one queue's links and its nr_running.  It is
 *    a leaf lock: nothing that can sleep (I/O, schedule(), another rq_lock)
 *    ever happens while it is held, and any wakeup is done after dropping
 *    it, so the lock never spans a device transfer.
 *  - task->rq_cpu is the ownership token (-1 == on no queue).  It is only
 *    changed to a CPU id while that CPU's queue lock is held, so concurrent
 *    enqueue and remove cannot both believe they won.
 *  - task->cpu_id is the other half of the truth: != -1 means the task is
 *    still executing (or is picked and about to), and only its own
 *    switch_finish() may hand it to a queue.  Balancing skips such tasks,
 *    which is what keeps a requeued current from being run twice.
 *  - Moving a task between two queues takes both locks in ascending CPU-id
 *    order (rq_lock_pair); that is the only nesting these locks allow.
 *  - nr_running is updated under the owning lock and read unlocked elsewhere
 *    (advisory placement decisions), so it is touched with __atomic ops. */

/* /proc/stat's ctxt column: one increment per real context switch. */
u64 sched_ctxt;
/* /proc/stat's processes column: one per pid handed out. */
u64 sched_forks;

/* In SMP mode, `current` is a function reading from per-CPU data. */
#ifndef CONFIG_SMP
struct task *current;
#else
struct task *get_current(void)
{ return this_cpu_data()->_current; }
#endif


static void switch_to(struct task *next);

/* Defined below; called from arch/x86_64/boot/entry64.S glue_first as well, so it must
 * stay global and its name is part of the asm/C seam. */
void switch_finish(void);

/* Pop the head of this CPU's queue and claim it.  The task leaves the queue
 * under the queue's own lock, and cpu_id is published while that lock is
 * still held: a waker arriving between here and switch_to() reads "still
 * owned" and defers to switch_finish() instead of queueing it twice. */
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

/* Does `t` allow running on `c`?  cpus_allowed == 0 means "any CPU". */
static bool cpu_allowed(const struct task *t, const struct cpu_info *c)
{
    if (!t->cpus_allowed) return true;
    if (c->id >= 64) return false;
    return (t->cpus_allowed >> c->id) & 1;
}

/* Choose the CPU that should receive `t`:
 *   1. This CPU if it is idle — the caller is awake here already, so the
 *      task runs with zero IPI/HLT-wakeup cost.
 *   2. Else any idle AP — spreads work off the BSP and keeps the BSP's
 *      queue empty for device IRQs.
 *   3. Else all CPUs are busy: the shortest queue, so a CPU that keeps
 *      forking cannot pile everything on itself while another drains.
 * Reads of c->idle/_current are advisory: a stale "idle" just costs one
 * pointless IPI, and a stale "busy" falls through to the next candidate. */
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

/* Two run queues, locked in CPU-id order.  Balance-only; the guard also
 * carries the two saved interrupt states (the inner irqsave runs with IF
 * already off, so restoring only the outer one re-enables interrupts). */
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

/* Enqueue `t` at the TAIL of `cpu`'s queue. Caller holds cpu->rq_lock.
 * tail insertion is what makes the queue round-robin a fresh wake
 * (or a requeued current) waits behind what is already there instead of
 * barging in at the head, where continuous contention could starve it. */
static void enqueue_on(struct cpu_info *cpu, struct task *t)
{
    struct task *sentinel = &cpu->runq_head;
    t->rq_next = sentinel;
    struct task *p = sentinel;
    while (p->rq_next && p->rq_next != sentinel) p = p->rq_next;
    p->rq_next = t;
    __atomic_fetch_add(&cpu->nr_running, 1, __ATOMIC_RELAXED);
}

/* Claim `t` for cpu's queue and link it.  FALSE when it is already queued
 * somewhere (the CAS is the ownership decision).  Caller holds the lock. */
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

/* Add task to a run queue using the placement policy (self / idle CPU /
 * shortest queue). ONLY for tasks that are not executing anywhere
 * (sleepers being woken, fresh work): a running task's context is only
 * saved by its own swtch(), so parking it on a remote queue lets that
 * CPU schedule() it before this CPU has switched away — double run.
 * The outgoing current is requeued with runqueue_add_local() instead.
 *
 * A waker can still hit the window between a task's "state = T_SLEEPING"
 * and its swtch(): the state already says parked, but the CPU is still
 * executing on that kernel stack.  cpu_id names that CPU until the
 * incoming side publishes -1 in switch_finish(), so such an enqueue is
 * deferred there (the task stays T_RUNNABLE and switch_finish queues it
 * once the stack is really parked).
 *
 * The fence is what closes that handshake without a shared lock: the
 * caller's state store must be visible to switch_finish's check, and its
 * cpu_id clear must be visible here.  Without it both sides can read the
 * stale value (the store-buffer shape) and the wake is lost. */
void runqueue_add(struct task *t)
{
    __sync_synchronize();
    /* still owned by a CPU: switch_finish() will queue it */
    if (__atomic_load_n(&t->cpu_id, __ATOMIC_ACQUIRE) != (u32)-1) return;

    struct cpu_info *cpu = preferred_cpu(t);
    u64 flags;
    spin_lock_irqsave(&cpu->rq_lock, &flags);
    bool queued = enqueue_claim(cpu, t);
    spin_unlock_irqrestore(&cpu->rq_lock, flags);
    if (!queued) return;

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
 * and cheap (no IPI); cross-CPU balancing happens on wakeups and in the
 * tick, and both skip a task whose cpu_id still names this CPU. */
void runqueue_add_local(struct task *t)
{
    struct cpu_info *cpu = this_cpu_data();
    u64 flags;
    spin_lock_irqsave(&cpu->rq_lock, &flags);
    enqueue_claim(cpu, t); /* already queued: nothing to do */
    spin_unlock_irqrestore(&cpu->rq_lock, flags);
}

/* Remove task from whichever run queue owns it (task->rq_cpu).
 * Safe no-op if the task is not currently queued (running tasks live
 * off-queue; rq_cpu == -1).  The retry covers a balance move that changed
 * the owner between the read and the lock. */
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

    /* The tick is the push point: if this CPU is queueing more work than it
     * can run while a peer sits in HLT, hand one task over. */
    sched_balance();
}

/* Move ONE queued task from this CPU to an idle peer.  Only tasks that are
 * provably parked (cpu_id == -1) may move: the outgoing current sits on
 * this queue until switch_finish() publishes it off-CPU, and running it
 * early on another CPU would be a double run. */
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

/* Idle-side pull: steal ONE parked task from the busiest peer.  Called by
 * the idle loops just before schedule(), so an idle CPU does not sit in HLT
 * while another queue backs up (push alone depends on the busy CPU's tick,
 * which may be masked or descheduled). */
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

/* Wake ONE parked task: the exact dance send_signal / sched_tick perform
 * inline (T_SLEEPING -> T_RUNNABLE + runqueue_add), extracted so input_wait
 * can reuse it.  The transition itself is lock-free like those callers:
 * runqueue_add() takes the target queue's lock internally, so wrapping
 * THIS in a second queue-lock acquire would self-deadlock the waker
 * (observed as an infinite spin in spin_lock_irqsave from the input-wait
 * wake).  Double-wake is not a hazard: both wakers read T_SLEEPING, both
 * write T_RUNNABLE, and runqueue_add() claims rq_cpu with a CAS, making
 * the second call a no-op.  Defensive: NULL or a task not in T_SLEEPING
 * answers false and touches nothing, so producer code and test fakes can
 * call it without a guard of their own.
 *
 * Caller must NOT hold evq_lock: runqueue_add takes a run queue lock
 * below, and those must never nest inside evq_lock. */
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
    /* lockdep-lite: scheduling while holding a raw spinlock is the one
     * deadlock no timeout can recover from (the lock's owner would have to
     * run to release it).  Catch it at the seam instead. */
    struct cpu_info *ci0 = this_cpu_data();
    if (ci0 && ci0->spin_depth)
        panic("schedule with %u spinlock(s) held", (unsigned)ci0->spin_depth);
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
        /* pick_next() already detached the stale entry this CPU was
         * holding for itself; nothing is left to unqueue. */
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
    switch_to(next); /* pick_next() already took it off this CPU's queue */

out:
    if (cli_state) __asm__ volatile("sti");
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
        __atomic_fetch_add(&sched_ctxt, 1, __ATOMIC_RELAXED);
        if (prev) {
            __atomic_fetch_add(&prev->nvcsw, 1, __ATOMIC_RELAXED);
            prev->last_cpu = prev->cpu_id; /* still valid here */
        }
        u64 cr3_now;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cr3_now));
        /* Publish address-space activity around the CR3 change: a CPU
         * leaving mm cannot hold its translations once CR3 is written, and
         * a CPU entering it has none yet.  The set happens before the
         * install, so a shootdown that fires in between only causes a
         * redundant flush after the switch -- never a missed one. */
        struct cpu_info *ci = this_cpu_data();
        if (prev && prev->mm)
            __atomic_fetch_and(&prev->mm->active_cpus, ~(1ULL << ci->id),
                               __ATOMIC_RELEASE);
        if (next->mm)
            __atomic_fetch_or(&next->mm->active_cpus, 1ULL << ci->id,
                              __ATOMIC_ACQUIRE);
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
 * names the per-CPU block); a resumed one from switch_to's tail.
 *
 * This is also where a wake that raced the switch is completed: a waker
 * that saw the outgoing task T_SLEEPING while it still owned its CPU set
 * the state to T_RUNNABLE but runqueue_add() refused to queue it.  The
 * pair of fences around the cpu_id clear (here and in runqueue_add) makes
 * exactly one side queue the task. */
void switch_finish(void)
{
    struct cpu_info *cpu = this_cpu_data();
    struct task *from = cpu->switch_prev;

    if (!from) return;
    cpu->switch_prev = NULL;

    /* Everything from's swtch() saved must be visible before cpu_id says
     * it may be reused or freed; the store is release for the same reason.
     * This is also the other half of the wake handshake in runqueue_add():
     * the fence + cpu_id clear paired with the waker's fence makes "waker
     * saw an owned CPU" imply "this side sees the T_RUNNABLE it set". */
    __sync_synchronize();
    __atomic_store_n(&from->cpu_id, (u32)-1, __ATOMIC_RELEASE);

    /* A wake that raced the switch left the task RUNNABLE but unqueued
     * (runqueue_add refused: cpu_id still named this CPU).  Queue it here,
     * where the stack is provably parked; the CAS loses harmlessly if the
     * waker already won.
     */
    if (from->state != T_RUNNABLE || from->rq_cpu != -1) return;

    u64 flags;
    spin_lock_irqsave(&cpu->rq_lock, &flags);
    if (enqueue_claim(cpu, from)) cpu->need_resched = true;
    spin_unlock_irqrestore(&cpu->rq_lock, flags);
}


