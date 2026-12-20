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

/* Spinlock: busy-wait mutual exclusion for SMP.
 * The irqsave variant is the default: most locks in this kernel can be
 * taken from interrupt context (handlers print, the tick calls the
 * scheduler), so a lock held with interrupts on would self-deadlock when
 * the same CPU re-enters it from an IRQ.  Locks that may sleep (the FS
 * mutation sequences) are `struct mutex` in <sys/wait.h> instead.
 * static initialization goes through SPINLOCK_INIT. */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    volatile u32 locked; /* 0=free, 1=held */
    u32 pad;
} spinlock_t;

#define SPINLOCK_INIT {0, 0}

/* Disable interrupts, acquire lock, save old IF into *flags. */
void spin_lock_irqsave(spinlock_t *l, u64 *flags);
/* Restore old IF and release lock. */
void spin_unlock_irqrestore(spinlock_t *l, u64 flags);

/* panic path: acquire only when free, never wait. Same irqsave
 * contract; false denies without touching the lock. */
bool spin_trylock_irqsave(spinlock_t *l, u64 *flags);

#ifdef __cplusplus
}
#endif
