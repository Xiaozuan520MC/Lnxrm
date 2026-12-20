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

/* Sleeping waits and the sleepable mutex.
 *
 * A wait node lives on the waiter's own kernel stack: it is valid exactly
 * while that task is parked, so no allocation is needed on the sleep path
 * and a task that is woken by a signal can always unlink itself before
 * returning.  A waker that pops a node may only touch `node->task`; the
 * node memory belongs to the sleeper until it removes the node.
 *
 * Lock order: wait_queue_head::lock may nest the target CPU's run queue
 * lock (waking calls runqueue_add), never the other way.  The queue lock
 * is never held while schedule() runs. */
#pragma once
#include <types.h>
#include <sys/spinlock.h>

#if defined(__cplusplus)
extern "C" {
#endif

struct task;

struct wait_node {
    struct task *task;
    struct wait_node *next;
    bool queued;
    /* false: a pending signal must not wake this wait (mutex-style,
     * uninterruptible).  true: signal wake is allowed and the waiter is
     * expected to re-check its condition. */
    bool interruptible;
};

struct wait_queue_head {
    spinlock_t lock;
    struct wait_node *head;
    struct wait_node *tail;
};

#define WAIT_QUEUE_INIT { SPINLOCK_INIT, 0, 0 }

/* Sleepable mutex.  State is only written with waiters.lock held; the
 * uncontended acquire additionally has a lock-free CAS fast path.  Ownership
 * is handed directly from unlock to the first waiter, so a fresh contender
 * cannot barge in between the two.  Recursive locking is a bug and panics. */
struct mutex {
    struct task *owner;
    struct wait_queue_head waiters;
};

#define MUTEX_INIT { 0, WAIT_QUEUE_INIT }

void waitq_init(struct wait_queue_head *q);
/* Caller holds q->lock: append n (FIFO). */
void waitq_link_locked(struct wait_queue_head *q, struct wait_node *n);
/* Caller holds q->lock: remove n if still linked. */
bool waitq_unlink_locked(struct wait_queue_head *q, struct wait_node *n);
/* Caller holds q->lock: pop the oldest node, clearing its queued flag. */
struct wait_node *waitq_pop_locked(struct wait_queue_head *q);
/* Caller holds q->lock and has linked n: set SLEEPING, drop q, schedule,
 * reacquire q and unlink n if a waker did not already pop it.  Returns with
 * q->lock held and the task RUNNING. */
void waitq_park_locked(struct wait_queue_head *q, struct wait_node *n,
                       u64 *flags);

void mutex_init(struct mutex *m);
void mutex_lock(struct mutex *m);
bool mutex_trylock(struct mutex *m);
void mutex_unlock(struct mutex *m);
bool mutex_is_locked(const struct mutex *m);

#if defined(__cplusplus)
}
#endif
