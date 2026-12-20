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

/* struct page metadata: one entry per frame, refcount semantics identical to
 * the old u16 table (0 = untracked and freeable), mapcount/LRU links start
 * clean.  This pins the substrate the reclaim work will build on. */
#include <sys/ktest.h>
#include <mm/mm.h>

static void test_page_meta_roundtrip(void)
{
    u64 pa = pmm_alloc();
    K_ASSERT(pa != 0);

    struct page *pg = pmm_page(pa);
    K_ASSERT(pg != NULL);
    K_EXPECT_EQ((u64)pg->refcount, 1); /* the allocating owner */
    K_EXPECT_EQ((u64)pg->mapcount, 0);

    pmm_ref(pa);
    pmm_ref(pa);
    K_EXPECT_EQ((u64)pmm_refcount(pa), 3);

    pmm_free(pa); /* two owners left: the frame must NOT go back */
    K_EXPECT_EQ((u64)pmm_refcount(pa), 2);
    pmm_free(pa);
    K_EXPECT_EQ((u64)pmm_refcount(pa), 1);

    pmm_free(pa); /* last owner: released */
    K_EXPECT_EQ((u64)pmm_refcount(pa), 0);

    K_ASSERT(pmm_page(PMM_WINDOW_TOP) == NULL);
}

static void test_page_meta_outside_window(void)
{
    K_ASSERT(pmm_page(0) != NULL); /* frame 0 is inside the window */
    K_ASSERT(pmm_page(PMM_WINDOW_TOP - 4096) != NULL);
    K_ASSERT(pmm_page(PMM_WINDOW_TOP) == NULL);
    K_ASSERT(pmm_page(PMM_WINDOW_TOP + 4096) == NULL);
}

KTEST("page", KTEST_MM, test_page_meta_roundtrip);
KTEST("page", KTEST_MM, test_page_meta_outside_window);
