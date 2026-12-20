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

/* Stack-protector support.  The compiler is told to use a GLOBAL guard
 * (-mstack-protector-guard=global), not the x86_64 TLS slot: ring 0's
 * IA32_FS_BASE is whatever the current user program wrote through
 * arch_prctl, so a %fs:0x28 canary would be readable and writable from
 * ring 3.  The global is re-seeded from the kernel entropy pool in
 * random_init(); the constant below only covers the few instructions
 * between _start64 and that call. */
#include <types.h>
#include <console.h>

u64 __stack_chk_guard = 0x6c6e78726d5f6775ULL;

__attribute__((noreturn)) void __stack_chk_fail(void)
{
    panic("kernel stack canary corrupted (stack overflow or out-of-bounds store)");
}
