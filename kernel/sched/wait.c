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

/* Wait queues and the sleepable mutex (see <sys/wait.h> for the contract).
 *
 * The interesting races:
 *
 *  - Wake-before-sleep: the caller links the node and checks its condition
 *    under the queue lock, then parks with the same lock held, so a waker
 *    either sees the node (and wakes it) or runs before the link, in which
 *    case the condition check sees its effect.
 *
 *  - Signal wake: sched's send_signal() wakes T_SLEEPING tasks directly,
 *    without knowing about this queue.  The node therefore stays linked
 *    until the waiter itself removes it after schedule(); a waker that pops
 *    it first clears `queued`, and the waiter's unlink becomes a no-op.
 *
 *  - CPU ownership: a waker may run while the sleeper is still between
 *    "state = T_SLEEPING" and swtch().  runqueue_add() refuses to enqueue a
 *    task that still owns a CPU; switch_finish() queues it once the stack is
 *    parked, so the wake is not lost.  This is what makes it safe to call
 *    runqueue_add() from a waker while holding the queue lock.
 */
#include <sys/wait.h>
#include <sys/sched.h>
#include <sys/percpu.h>
#include <console.h>

void waitq_init(struct wait_queue_head *q)
{
    q->lock.locked = 0;
    q->lock.pad = 0;
    q->head = NULL;
    q->tail = NULL;
}

void waitq_link_locked(struct wait_queue_head *q, struct wait_node *n)
{
    if (n->queued) panic("waitq_link: node already queued");
    n->next = NULL;
    n->queued = true;
    if (q->tail)
        q->tail->next = n;
    else
        q->head = n;
    q->tail = n;
}

bool waitq_unlink_locked(struct wait_queue_head *q, struct wait_node *n)
{
    struct wait_node **pp = &q->head;
    while (*pp) {
        if (*pp == n) {
            *pp = n->next;
            if (q->tail == n) q->tail = NULL;
            /* find the new tail when the removed node was the last one */
            if (!n->next) {
                struct wait_node *t = q->head;
                while (t && t->next) t = t->next;
                q->tail = t;
            }
            n->next = NULL;
            n->queued = false;
            return true;
        }
        pp = &(*pp)->next;
    }
    return false;
}

struct wait_node *waitq_pop_locked(struct wait_queue_head *q)
{
    struct wait_node *n = q->head;
    if (!n) return NULL;
    q->head = n->next;
    if (!q->head) q->tail = NULL;
    n->next = NULL;
    n->queued = false;
    return n;
}

void waitq_park_locked(struct wait_queue_head *q, struct wait_node *n,
                       u64 *flags)
{
    struct task *t = n->task;

    t->state = T_SLEEPING;
    t->sleep_until = ~0ULL;
    t->no_signal_wake = !n->interruptible;
    runqueue_remove(t);

    spin_unlock_irqrestore(&q->lock, *flags);
    schedule();
    spin_lock_irqsave(&q->lock, flags);

    /* A waker normally popped us; a signal wake leaves the node linked. */
    if (n->queued) waitq_unlink_locked(q, n);
    t->no_signal_wake = false;
    t->state = T_RUNNING;
}

void mutex_init(struct mutex *m)
{
    m->owner = NULL;
    waitq_init(&m->waiters);
}

static void mutex_assert_caller(const struct mutex *m, const char *what)
{
    if (!current) panic("mutex %s without a current task", what);
    if (m->owner == current) panic("mutex %s: recursive lock", what);
}

void mutex_lock(struct mutex *m)
{
    struct task *self = current;
    if (!self) panic("mutex_lock without a current task");
    struct cpu_info *ci = this_cpu_data();
    if (ci && ci->spin_depth)
        panic("mutex_lock with %u spinlock(s) held", (unsigned)ci->spin_depth);

    /* Uncontended: one CAS, no queue lock. */
    struct task *o = __atomic_load_n(&m->owner, __ATOMIC_ACQUIRE);
    if (!o && __sync_bool_compare_and_swap(&m->owner, NULL, self)) {
        if (ci) ci->mutex_lock++;
        return;
    }
    if (ci) ci->mutex_slow++;

    struct wait_node n;
    n.task = self;
    n.next = NULL;
    n.queued = false;
    n.interruptible = false; /* a mutex wait is uninterruptible */

    for (;;) {
        u64 flags;
        spin_lock_irqsave(&m->waiters.lock, &flags);
        mutex_assert_caller(m, "lock");
        if (!m->owner) {
            m->owner = self;
            spin_unlock_irqrestore(&m->waiters.lock, flags);
            return;
        }

        waitq_link_locked(&m->waiters, &n);
        waitq_park_locked(&m->waiters, &n, &flags);

        /* Unlock either handed ownership to us or released it to nobody;
         * in the latter case the loop retries and may win the claim.  A
         * signal wake lands here with the node already removed. */
        bool mine = (m->owner == self);
        spin_unlock_irqrestore(&m->waiters.lock, flags);
        if (mine) return;
    }
}

bool mutex_trylock(struct mutex *m)
{
    struct task *self = current;
    if (!self) return false;
    if (__atomic_load_n(&m->owner, __ATOMIC_ACQUIRE)) return false;
    return __sync_bool_compare_and_swap(&m->owner, NULL, self);
}

void mutex_unlock(struct mutex *m)
{
    struct task *self = current;
    u64 flags;
    spin_lock_irqsave(&m->waiters.lock, &flags);
    if (m->owner != self) panic("mutex_unlock: not the owner");
    struct wait_node *n = waitq_pop_locked(&m->waiters);
    if (n) {
        /* Direct handoff: the first waiter becomes owner now, so a fresh
         * contender cannot steal the lock in the gap. */
        struct task *t = n->task;
        m->owner = t;
        if (t->state == T_SLEEPING) {
            t->state = T_RUNNABLE;
            runqueue_add(t);
        }
    } else {
        m->owner = NULL;
    }
    spin_unlock_irqrestore(&m->waiters.lock, flags);
}

bool mutex_is_locked(const struct mutex *m)
{
    return __atomic_load_n(&m->owner, __ATOMIC_ACQUIRE) != NULL;
}
