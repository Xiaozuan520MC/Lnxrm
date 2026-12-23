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

#include <sys/sched.h>
#include <mm/mm.h>
#include <mm/pagefault.h>
#include <console.h>
#include <cpu.h> /* smap_enter/smap_leave */

static bool user_page_in(u64 page, bool write)
{
    struct intr_frame f;
    memset(&f, 0, sizeof(f));
    f.cs = 3;
    f.err = write ? 2 : 0;
    return page_fault_try_fix(&f, page);
}

bool user_ptr_ok(u64 p, u64 n)
{
    if (!n || !vmm_is_user_range(p, p + n)) return false;
    u64 lo = p & ~4095ULL;
    u64 hi = (p + n - 1) & ~4095ULL;
    for (u64 pg = lo; pg <= hi; pg += 4096)
        if (!vmm_translate_in(current->mm->pml4, pg) && !user_page_in(pg, false))
            return false;
    return true;
}

bool user_ptr_writable(u64 p, u64 n)
{
    if (!n || !vmm_is_user_range(p, p + n)) return false;
    u64 lo = p & ~4095ULL;
    u64 hi = (p + n - 1) & ~4095ULL;
    for (u64 pg = lo; pg <= hi; pg += 4096) {
        if (!vmm_translate_in(current->mm->pml4, pg) && !user_page_in(pg, true))
            return false;
        if (!page_cow_break(current, pg)) return false;
        if (!vmm_writable_in(current->mm->pml4, pg)) return false;
    }
    return true;
}

int copy_user_str(char *kdst, u64 usrc, size_t max)
{
    if (!max || !kdst) return LNXRM_EFAIL;
    if (vmm_is_user_range((u64)kdst, (u64)kdst + max)) return LNXRM_EFAIL;
    u64 ac = smap_enter();
    int rc = 0;
    bool done = false;
    for (size_t i = 0; i < max; i++) {
        char c;
        if (copy_from_user(&c, (const void *)(usrc + i), 1) < 0) {
            kdst[0] = 0;
            rc = LNXRM_EFAIL;
            break;
        }
        kdst[i] = c;
        if (!c) {
            done = true;
            break;
        }
    }
    if (rc == 0 && !done) kdst[max - 1] = 0;
    smap_leave(ac);
    return rc;
}

int copy_from_user(void *kdst, const void *usrc, size_t n)
{
    if (!kdst) return LNXRM_EFAIL;
    if (vmm_is_user_range((u64)kdst, (u64)kdst + n)) return LNXRM_EFAIL;
    if (!user_ptr_ok((u64)usrc, n)) return LNXRM_EFAIL;
    u64 ac = smap_enter();
    memcpy(kdst, usrc, n);
    smap_leave(ac);
    return 0;
}

int copy_to_user(void *udst, const void *ksrc, size_t n)
{
    if (!ksrc) return LNXRM_EFAIL;
    if (vmm_is_user_range((u64)ksrc, (u64)ksrc + n)) return LNXRM_EFAIL;
    if (!user_ptr_writable((u64)udst, n)) return LNXRM_EFAIL;
    u64 ac = smap_enter();
    memcpy(udst, ksrc, n);
    smap_leave(ac);
    return 0;
}

