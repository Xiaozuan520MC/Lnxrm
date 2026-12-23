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

#include <console.h>
#include <mm/mm.h> /* vmm_translate_in */

int backtrace(uptr *frames, int max)
{
    if (max <= 0) return 0;

    extern char __text_start[], __text_end[];
    uptr lo = (uptr)__text_start, hi = (uptr)__text_end;
    u64 cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));

    /* Own frame: [fp] = caller's rbp, [fp+8] = return into the caller. */
    uptr fp = (uptr)__builtin_frame_address(0);
    int n = 0;
    while (n < max) {
        if (fp < 0xffff800000000000UL || (fp & 7)) break;
        if (!vmm_translate_in(cr3, fp) || !vmm_translate_in(cr3, fp + 8)) break;
        uptr next = *(uptr *)fp;
        uptr ret = *(uptr *)(fp + 8);
        if (ret < lo || ret >= hi) break;
        if (next <= fp) break;
        frames[n++] = ret;
        fp = next;
    }
    return n;
}
