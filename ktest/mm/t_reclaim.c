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

/* Memory reclaim: the three sources mm_reclaim() drains when a fault cannot
 * get a frame.  Each case forces its source to exist, then checks that the
 * page really travelled back to the buddy -- ktest has no user-visible
 * meminfo, so the frame counts ARE the evidence.
 *
 *   1. heap  -- a burst of small objects then freed: every page whose chunks
 *               are all free must leave the heap (kheap_trim / empty-bin).
 *   2. file  -- a MAP_SHARED page with no mapping left holds only the
 *               cache's reference and must be evicted (filepage_reclaim).
 *   3. stash -- frames a CPU parked in its allocation stash must be handed
 *               to the buddy on demand (pmm_drain_stash). */
#include <sys/ktest.h>
#include <sys/sched.h>
#include <sys/vfs.h>
#include <mm/mm.h>
#include <mm/vma.h>
#include <mm/filepage.h>
#include <mm/pagefault.h>
#include <console.h>
#include "kfault.h"

/* Page a path string in from ring 3's point of view: SYS_open's copy_user_str
 * refuses a kernel literal, so the bytes live in a faulted user page. */
static long path_page(const char *s)
{
    long p = syscall_probe6(SYS_mmap, 0, PAGE_SIZE,
                            LNXRM_PROT_READ | LNXRM_PROT_WRITE, 0, (u64)-1, 0);
    if (p <= 0) return 0;
    if (!map_in(p)) {
        syscall_probe(SYS_munmap, (u64)p, PAGE_SIZE, 0);
        return 0;
    }
    u64 pa = vmm_translate_in(current->mm->pml4, (u64)p);
    K_EXPECT(pa != 0);
    if (pa) {
        size_t n = 0;
        while (s[n]) n++;
        if (n + 1 > PAGE_SIZE) n = PAGE_SIZE - 1;
        memcpy((void *)PHYS_TO_VIRT(pa), s, n + 1);
    }
    return p;
}

/* ---- 1: an emptied heap bin gives its pages back ---- */
static void test_reclaim_heap_trim(void)
{
    enum { N = 2000 };
    static void *blk[N];

    u64 free0 = pmm_free_bytes();
    u64 cached0 = kheap_cached_bytes();

    for (int i = 0; i < N; i++) {
        blk[i] = kmalloc(200);
        if (!blk[i]) K_EXPECT(false); /* 512 KiB is not a lot at boot */
    }
    for (int i = 0; i < N; i++) kfree(blk[i]);

    /* The burst either carved pages from the buddy or was served out of a
     * bin that already had them; in both cases every frame is either back in
     * the buddy or still parked as a whole page. */
    u64 free1 = pmm_free_bytes();
    u64 cached1 = kheap_cached_bytes();
    u32 n = kheap_trim();
    K_EXPECT_EQ(pmm_free_bytes(), free1 + (u64)n * PAGE_SIZE);
    K_EXPECT_EQ(kheap_cached_bytes(), cached1 - (u64)n * PAGE_SIZE);
    K_EXPECT(n > 0 || pmm_free_bytes() == free0);
    K_EXPECT_EQ(pmm_free_bytes() + kheap_cached_bytes(), free0 + cached0);

    /* The heap still serves after giving pages away. */
    void *q = kmalloc(200);
    K_EXPECT(q != NULL);
    kfree(q);
}
KTEST("reclaim", KTEST_LATE, test_reclaim_heap_trim);

/* ---- 2: an unmapped MAP_SHARED page is evicted from the cache ---- */
static void test_reclaim_filepage(void)
{
    K_EXPECT(current->mm->vmas == NULL);

    long path = path_page("/README.md");
    K_EXPECT(path > 0);
    if (!path) return;

    long fd = syscall_probe(SYS_open, (u64)path, O_RDONLY, 0);
    K_EXPECT(fd >= 0);
    if (fd < 0) {
        syscall_probe(SYS_munmap, (u64)path, PAGE_SIZE, 0);
        return;
    }

    long m = syscall_probe6(SYS_mmap, 0, PAGE_SIZE, LNXRM_PROT_READ,
                            LNXRM_MAP_SHARED, (u64)fd, 0);
    K_EXPECT(m > 0);
    if (m > 0) {
        struct intr_frame f;
        pf_frame(&f, PF_NP_R);
        K_EXPECT(page_fault_try_fix(&f, (u64)m));
        K_EXPECT_EQ(syscall_probe(SYS_munmap, (u64)m, PAGE_SIZE, 0), 0);
    }

    /* Unmapped: the cache's own reference is the only one left. */
    u64 fp1 = filepage_resident();
    u64 free1 = pmm_free_bytes();
    u32 n = filepage_reclaim();
    K_EXPECT(n >= 1); /* ours was evictable (plus any other stranded entry) */
    K_EXPECT_EQ(filepage_resident(), fp1 - n);
    K_EXPECT_EQ(pmm_free_bytes(), free1 + (u64)n * PAGE_SIZE);

    K_EXPECT_EQ(syscall_probe(SYS_close, (u64)fd, 0, 0), 0);
    K_EXPECT_EQ(syscall_probe(SYS_munmap, (u64)path, PAGE_SIZE, 0), 0);
    K_EXPECT(current->mm->vmas == NULL);
}
KTEST("reclaim", KTEST_LATE, test_reclaim_filepage);

/* ---- 3: a CPU's stashed frames go back to the buddy on demand ---- */
static void test_reclaim_stash_drain(void)
{
    u64 free0 = pmm_free_bytes();
    u64 pa = pmm_alloc();
    K_EXPECT(pa != 0);
    if (!pa) return;
    pmm_free(pa); /* lands in this CPU's stash, already counted as free */

    u32 n = pmm_drain_stash();
    /* The stash was either non-empty (n >= 1) or full, in which case the
     * frame went straight to the buddy (free0 + one page). */
    K_EXPECT(n >= 1 || pmm_free_bytes() == free0 + PAGE_SIZE);
    K_EXPECT(pmm_free_bytes() >= free0);
    u64 q = pmm_alloc();
    K_EXPECT(q != 0);
    if (q) pmm_free(q);
}
KTEST("reclaim", KTEST_LATE, test_reclaim_stash_drain);
