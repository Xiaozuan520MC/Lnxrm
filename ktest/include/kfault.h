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

/* The synthetic user #PF a test case builds by hand to drive the page-fix
 * path without waiting for a real fault, plus the one helper every case
 * that needs a user page mapped in shares: fault the range in and answer
 * the frame it landed on.  t_mmap.c keeps its own copy of pf_frame with a
 * wider error-code set (write / fetch codes); the cases that share this
 * header only ever raise a not-present read. */
#ifndef LNXRM_KFAULT_H
#define LNXRM_KFAULT_H

#include <types.h>
#include <console.h>     /* memset */
#include <sys/sched.h>   /* struct intr_frame, current */
#include <mm/mm.h>       /* vmm_translate_in */
#include <mm/pagefault.h> /* page_fault_try_fix */

#define PF_NP_R 0x00 /* not present, read: the fixers run, cs = 3 says
                      * ring 3 so it reads as a user access */

static inline void pf_frame(struct intr_frame *f, u64 err)
{
    memset(f, 0, sizeof(*f));
    f->cs = 3;
    f->err = err;
}

/* Fault a shared range in and answer the frame it landed on (0 on failure). */
static inline u64 map_in(long va)
{
    struct intr_frame f;
    pf_frame(&f, PF_NP_R);
    if (!page_fault_try_fix(&f, (u64)va)) return 0;
    return vmm_translate_in(current->mm->pml4, (u64)va);
}

#endif
