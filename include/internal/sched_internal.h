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

/* The seam between sched.c, idle.c and task_table.c: the table itself and
 * the lock that guards its T_UNUSED <-> in-use transitions.  Private to
 * kernel/sched/. */
#pragma once
#include <sys/sched.h>
#include <sys/spinlock.h>

#ifdef __cplusplus
extern "C" {
#endif

extern struct task task_table[NR_TASKS];
extern spinlock_t task_table_lock;

#ifdef __cplusplus
}
#endif
