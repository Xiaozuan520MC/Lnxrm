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

/* Page-fault dispatch: demand paging, lazy stack
 * growth and copy-on-write. */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct intr_frame;
struct task;

/* Try to RESOLVE a user-mode page fault before the caller reports or kills.
 * Returns true if the fault was fixed (the caller should iretq back and
 * retry the faulting instruction); false means "not mine" (the caller falls
 * through to the existing SIGSEGV/panic path, which stays the safe default).
 *
 * Only ever called for a user-mode #PF (isr.c gates on cs&3).  A kernel #PF
 * still panics: there is no fixup table, and a ring-0 fault is a bug. */
bool page_fault_try_fix(struct intr_frame *f, u64 cr2);

/* Break the COW sharing on `page` in `t`'s address space (copy the frame,
 * take it writable, clear PG_COW).  True when the page no longer blocks a
 * write -- including when it was never COW; false when it is not present
 * or the copy ran out of frames.  Called by the #PF fixer above and by
 * task.c's user_ptr_writable() before any ring-0 store through a user
 * address (fork leaves every writable page read-only on both sides). */
bool page_cow_break(struct task *t, u64 page);

#ifdef __cplusplus
}
#endif
