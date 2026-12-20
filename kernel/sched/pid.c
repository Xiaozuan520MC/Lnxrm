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

/* pid allocation: the monotonic counter and its lock.  Split out of
 * task.c so fork/clone/spawn share the one allocator. */
#include <sys/sched.h>
#include <sys/spinlock.h>

static u32 pid_counter;
static spinlock_t pid_lock = SPINLOCK_INIT;

u32 next_pid(void)
{
    u64 flags;
    spin_lock_irqsave(&pid_lock, &flags);
    u32 pid = ++pid_counter;
    spin_unlock_irqrestore(&pid_lock, flags);
    __atomic_fetch_add(&sched_forks, 1, __ATOMIC_RELAXED);
    return pid;
}
