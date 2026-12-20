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

/* Kernel entropy: the one source the stack canary and the address-space
 * randomization draw from.  Hardware RDRAND/RDSEED when the CPU has it,
 * otherwise a TSC/jiffies mix -- weaker, but enough to break fixed-address
 * attacks (and stated as such in docs/COMPATIBLE/LINUX.md). */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Seed the generator.  Called once from start_kernel() after the IDT is up
 * and before anything randomizes an address. */
void random_init(void);

u64 get_random_u64(void);
void get_random_bytes(void *buf, size_t n);

/* Publish /dev/urandom and /dev/random.  Both are the same non-blocking
 * stream; /dev/random does not pretend to have an entropy estimate. */
void random_register_devs(void);

#ifdef __cplusplus
}
#endif
