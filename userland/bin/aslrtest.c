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

/* Three addresses that exec-time ASLR is supposed to move, printed for the
 * systest black-box case that execs this binary twice and compares them:
 *   - the image's runtime address (a PIE is linked at 0, so &main moves
 *     with the load bias the kernel picked),
 *   - the initial stack (rsp at main's entry),
 *   - the first anonymous mmap (placed top-down from mm->mmap_top).
 * The format is one line: "aslr 0x... 0x... 0x...". */
#include "ulib.h"

int main(void)
{
    volatile u64 sp;
    __asm__ volatile("movq %%rsp, %0" : "=r"(sp));

    long m = kmmap(4096, LNXRM_PROT_READ | LNXRM_PROT_WRITE);
    xprintf("aslr %x %x %x\n", (u64)&main, (u64)sp, (u64)m);
    if (m > 0) kmunmap(m, 4096);
    return 0;
}
