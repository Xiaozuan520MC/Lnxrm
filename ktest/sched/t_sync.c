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

/* Wait queue and sleepable-mutex state machine.
 *
 * Real contention needs two runnable tasks, which the boot-time harness does
 * not have; these cases drive the queue and the handoff with synthetic task
 * slots, exactly like t_task/t_futex do.  The parts that involve an actual
 * context switch are exercised end to end by the FS lock conversion: every
 * smoke run now takes ext2_fs_lock through the mutex.
 */
#include <sys/ktest.h>
#include <sys/wait.h>
#include <sys/sched.h>
#include <sys/spinlock.h>

static struct task *fake_task(u32 pid)
{
    struct task *t = task_alloc_slot();
    if (!t) return NULL;
    t->pid = pid;
    t->state = T_SLEEPING;
    t->cpu_id = (u32)-1;
    t->rq_cpu = -1;
    return t;
}

static void free_fake(struct task *t)
{
    runqueue_remove(t);
    task_free_slot(t);
}

/* Uncontended mutex: one CAS acquires, unlock releases, trylock reports the
 * ownership truthfully. */
static void test_mutex_uncontended(void)
{
    struct mutex m = MUTEX_INIT;

    K_ASSERT(!mutex_is_locked(&m));
    mutex_lock(&m);
    K_EXPECT_EQ((u64)m.owner, (u64)current);
    K_ASSERT(mutex_is_locked(&m));
    K_ASSERT(!mutex_trylock(&m)); /* already held */

    mutex_unlock(&m);
    K_ASSERT(!mutex_is_locked(&m));

    K_ASSERT(mutex_trylock(&m));
    K_EXPECT_EQ((u64)m.owner, (u64)current);
    mutex_unlock(&m);
    K_ASSERT(!mutex_is_locked(&m));
}

/* A queued waiter is handed the mutex directly by unlock and put back on a
 * runqueue; nobody can barge in between. */
static void test_mutex_handoff(void)
{
    struct mutex m = MUTEX_INIT;
    struct task *w = fake_task(9101);
    K_ASSERT(w);

    struct wait_node n = {
        .task = w, .next = NULL, .queued = false, .interruptible = false};
    m.owner = current;

    u64 flags;
    spin_lock_irqsave(&m.waiters.lock, &flags);
    waitq_link_locked(&m.waiters, &n);
    spin_unlock_irqrestore(&m.waiters.lock, flags);

    mutex_unlock(&m);

    K_EXPECT_EQ((u64)m.owner, (u64)w);
    K_EXPECT_EQ((u64)w->state, (u64)T_RUNNABLE);
    K_ASSERT(!n.queued);
    K_ASSERT(m.waiters.head == NULL);
    K_ASSERT(m.waiters.tail == NULL);

    free_fake(w);
    m.owner = NULL;
}

/* Queue is FIFO, an interior unlink is exact, and a popped node reports
 * "not queued" so the waiter's own cleanup is a no-op. */
static void test_waitq_fifo_unlink(void)
{
    struct wait_queue_head q;
    waitq_init(&q);

    struct task *a = fake_task(9102);
    struct task *b = fake_task(9103);
    K_ASSERT(a && b);

    struct wait_node na = {
        .task = a, .next = NULL, .queued = false, .interruptible = true};
    struct wait_node nb = {
        .task = b, .next = NULL, .queued = false, .interruptible = true};

    u64 flags;
    spin_lock_irqsave(&q.lock, &flags);
    waitq_link_locked(&q, &na);
    waitq_link_locked(&q, &nb);
    K_EXPECT_EQ((u64)q.head, (u64)&na);
    K_EXPECT_EQ((u64)q.tail, (u64)&nb);

    struct wait_node *p = waitq_pop_locked(&q);
    K_EXPECT_EQ((u64)p, (u64)&na);
    K_ASSERT(!na.queued);
    K_ASSERT(nb.queued);

    K_ASSERT(waitq_unlink_locked(&q, &nb));
    K_ASSERT(q.head == NULL && q.tail == NULL);
    K_ASSERT(!waitq_unlink_locked(&q, &nb)); /* second unlink is a no-op */
    spin_unlock_irqrestore(&q.lock, flags);

    free_fake(a);
    free_fake(b);
}

/* An uninterruptible wait (mutex) records the pending signal but must not
 * be woken: unlock may already have handed it the lock, and an early resume
 * would return with the mutex held by nobody.  Once the flag clears, the
 * same signal wakes it normally. */
static void test_no_signal_wake_blocks_term_and_kill(void)
{
    struct task *w = fake_task(9104);
    K_ASSERT(w);

    w->no_signal_wake = true;
    w->signal_pending = 0;

    send_signal(w, SIGTERM);
    K_EXPECT_EQ((u64)w->state, (u64)T_SLEEPING);
    K_ASSERT((w->signal_pending & (1ULL << SIGTERM)) != 0);
    K_ASSERT(w->rq_cpu == -1);

    /* Even SIGKILL waits for the lock handoff; the bit is recorded. */
    send_signal(w, SIGKILL);
    K_EXPECT_EQ((u64)w->state, (u64)T_SLEEPING);
    K_ASSERT((w->signal_pending & (1ULL << SIGKILL)) != 0);
    K_ASSERT(w->rq_cpu == -1);

    /* Flag cleared: the ordinary path wakes a sleeper again. */
    w->no_signal_wake = false;
    send_signal(w, SIGTERM);
    K_EXPECT_EQ((u64)w->state, (u64)T_RUNNABLE);
    K_ASSERT(w->rq_cpu != -1);

    free_fake(w);
}

/* SIGSTOP/SIGCONT obey the same gate. */
static void test_no_signal_wake_blocks_stop_cont(void)
{
    struct task *w = fake_task(9105);
    K_ASSERT(w);

    w->no_signal_wake = true;
    w->signal_pending = 0;
    send_signal(w, SIGSTOP);
    K_EXPECT_EQ((u64)w->state, (u64)T_SLEEPING);
    K_ASSERT((w->signal_pending & (1ULL << SIGSTOP)) != 0);
    K_ASSERT(w->rq_cpu == -1);

    /* A stopped task with the flag set is not resurrected by SIGCONT. */
    w->state = T_STOPPED;
    send_signal(w, SIGCONT);
    K_EXPECT_EQ((u64)w->state, (u64)T_STOPPED);
    K_ASSERT((w->signal_pending & (1ULL << SIGCONT)) != 0);

    w->no_signal_wake = false;
    send_signal(w, SIGCONT);
    K_EXPECT_EQ((u64)w->state, (u64)T_RUNNABLE);

    free_fake(w);
}

KTEST("sync", KTEST_LATE, test_mutex_uncontended);
KTEST("sync", KTEST_LATE, test_mutex_handoff);
KTEST("sync", KTEST_LATE, test_waitq_fifo_unlink);
KTEST("sync", KTEST_LATE, test_no_signal_wake_blocks_term_and_kill);
KTEST("sync", KTEST_LATE, test_no_signal_wake_blocks_stop_cont);
