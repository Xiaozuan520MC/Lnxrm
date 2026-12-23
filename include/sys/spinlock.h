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

bool spin_trylock_irqsave(spinlock_t *l, u64 *flags);

#ifdef __cplusplus
}
#endif
