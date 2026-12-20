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

/* User<->kernel copies: the pointer gate, the per-page materialization it
 * needs, and the copy doors every syscall uses.  Split out of task.c. */
#include <sys/sched.h>
#include <mm/mm.h>
#include <mm/pagefault.h>
#include <console.h>
#include <cpu.h> /* smap_enter/smap_leave */

/* Materialize a not-present user page exactly the way a real #PF would.
       *
 * The two gates below run BEFORE the copy, so a lazy page -- an mmap
 * region's first touch, a stack page below the watermark -- that the copy
 * itself would have faulted in must be faulted in here.  Without this,
 * read() into an untouched mmap buffer answers -EFAULT where Linux's
 * copy_to_user simply takes the #PF and carries on, which would leave
 * anonymous mmap usable only after the program has poked every page
 * itself.
       *
 * Nothing else changes: the fixers keep every rule (VMA prot, quota, the
 * stack guard, the RSP window), so a kernel address, a non-canonical one,
 * a hole in the window and a read-only page under a write all still fail
 * the gate.  err is the real not-present code (bit 1 set for a write) so
 * demand_page asks the VMA for the right permission; cs marks it CPL3 and
 * ussp stays 0, which is outside user space, so stack_grow's RSP window
 * is skipped -- this pointer was NAMED by the caller, not arrived at by a
 * running stack, and it is still confined to the stack window, the guard
 * and the quota. */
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
        /* a not-present page is materialized first (see user_page_in) --
         * then, and only then, is it worth asking whether it is writable */
        if (!vmm_translate_in(current->mm->pml4, pg) && !user_page_in(pg, true))
            return false;
        /* After fork every writable page is read-only ON BOTH SIDES
         * (PG_W clear, PG_COW set), so the writability check below would
         * reject a perfectly legitimate store into this task's own memory.
         * Resolve the copy first -- page_cow_break is a no-op for a page
         * that is not COW, so text/.rodata keep refusing exactly as they
         * always did.  One rule, at the one gate every kernel store path
         * already funnels through (copy_to_user, the signal frame push in
         * signal.c, the vfs writes): no caller has to remember COW. */
        if (!page_cow_break(current, pg)) return false;
        if (!vmm_writable_in(current->mm->pml4, pg)) return false;
    }
    return true;
}

/* ================= user<->kernel copies ================= */
int copy_user_str(char *kdst, u64 usrc, size_t max)
{
    if (!max || !kdst) return LNXRM_EFAIL;
    /* The kernel side of the copy must really be kernel memory: a user
     * pointer here would turn the string copy into a user-to-user store
     * with no SMAP gate at all. */
    if (vmm_is_user_range((u64)kdst, (u64)kdst + max)) return LNXRM_EFAIL;
    /* One SMAP window around the whole scan (the inner copy_from_user
     * windows nest: each saves AC=1 and restores it).  Saves a
     * pushfq/stac/popfq per byte on the common path. */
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
    /* Same rule as copy_user_str: the destination is the kernel's side of
     * the copy and must not be a user address. */
    if (vmm_is_user_range((u64)kdst, (u64)kdst + n)) return LNXRM_EFAIL;
    if (!user_ptr_ok((u64)usrc, n)) return LNXRM_EFAIL;
    /* SMAP: a ring-0 load from a U/S=1 page needs AC=1 (STAC).  Without
     * the window every copy would #PF the moment cpu_protect_init ran. */
    u64 ac = smap_enter();
    memcpy(kdst, usrc, n);
    smap_leave(ac);
    return 0;
}

int copy_to_user(void *udst, const void *ksrc, size_t n)
{
    if (!ksrc) return LNXRM_EFAIL;
    /* The source is the kernel's side: a user address here would make this
     * a user-to-user copy through a syscall, bypassing the boundary the
     * two doors exist to enforce. */
    if (vmm_is_user_range((u64)ksrc, (u64)ksrc + n)) return LNXRM_EFAIL;
    /* Every destination page must be mapped WRITABLE: with CR0.WP on a
     * ring-0 store to a read-only user page faults, and there is no #PF
     * fixup table to recover from it.  Refusing here matches POSIX (a
     * read() into a text/.rodata page answers -EFAULT) and, unlike the
     * pre-WP behaviour, no longer overwrites the process's read-only
     * segments behind its back.  SMAP then needs the AC window for the
     * store itself (a *load* likewise for copy_from_user above). */
    if (!user_ptr_writable((u64)udst, n)) return LNXRM_EFAIL;
    u64 ac = smap_enter();
    memcpy(udst, ksrc, n);
    smap_leave(ac);
    return 0;
}

