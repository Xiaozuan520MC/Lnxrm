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
    bool interruptible;
};

struct wait_queue_head {
    spinlock_t lock;
    struct wait_node *head;
    struct wait_node *tail;
};

#define WAIT_QUEUE_INIT { SPINLOCK_INIT, 0, 0 }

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
