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

/* Swap v1 bookkeeping: the PTE encoding, refusal without a usable backend,
 * and slot allocation/release.  Swap-in itself is covered by the smoke
 * `swaptest` step, not here. */
#include <sys/ktest.h>
#include <console.h>
#include <mm/swapfile.h>
#include <mm/mm.h>
#include <mm/vma.h>
#include <sys/sched.h>

static void test_swap_entry_roundtrip(void)
{
    for (u32 s = 0; s < 8; s++) {
        u64 pte = SWP_PTE_BIT | ((u64)s << SWP_SLOT_SHIFT);
        K_EXPECT_EQ((u64)swap_pte_is_entry(pte), 1);
        K_EXPECT_EQ((u64)swap_pte_slot(pte), (u64)s);
    }
    K_EXPECT_EQ((u64)swap_pte_is_entry(PG_P | 0x2000), 0); /* present */
    K_EXPECT_EQ((u64)swap_pte_is_entry(0), 0);
}

static void test_swap_real_backend(void)
{
    /* KTEST boots the same ext2 root as the release image: /swap.img is
     * there, and swapon is explicit now.  Repeat calls are idempotent. */
    K_EXPECT_EQ((u64)swap_init("/swap.img"), 0);
    K_EXPECT_EQ((u64)swap_enabled(), 1);
    K_EXPECT_EQ((u64)swap_total_pages(), 2048);
    K_EXPECT_EQ((u64)swap_init("/swap.img"), 0);
    K_EXPECT_EQ((u64)swap_total_pages(), 2048);
}

/* swapon/swapoff: the real backend is enabled explicitly now.  swapoff must
 * drain every slot (none are in use here) and leave the area disabled; the
 * following swapon proves the teardown released the tables cleanly. */
static void test_swap_on_off(void)
{
    K_EXPECT_EQ((u64)swap_init("/swap.img"), 0);
    K_EXPECT_EQ((u64)swap_enabled(), 1);
    K_EXPECT_EQ((u64)swap_total_pages(), 2048);
    K_EXPECT_EQ((u64)sys_swapoff(), 0);
    K_EXPECT_EQ((u64)swap_enabled(), 0);
    K_EXPECT_EQ((u64)swap_total_pages(), 0);
    K_EXPECT_EQ((u64)sys_swapoff(), -LNXRM_EINVAL); /* nothing to switch off */
    K_EXPECT_EQ((u64)swap_init("/swap.img"), 0);
    K_EXPECT_EQ((u64)swap_enabled(), 1);
}

static void test_swap_slots(void)
{
    swap_test_reset(); /* drop the real backend: the RAM one needs the slot */
    K_EXPECT_EQ((u64)swap_enabled(), 0);
    K_ASSERT(swap_test_bind(8));
    K_EXPECT_EQ((u64)swap_enabled(), 1);
    K_EXPECT_EQ((u64)swap_total_pages(), 8);

    u32 first = swap_test_slot_alloc();
    K_ASSERT(first < 8);
    K_EXPECT_EQ((u64)swap_used_pages(), 1);
    for (u32 i = 1; i < 7; i++) K_ASSERT(swap_test_slot_alloc() < 8);
    K_EXPECT_EQ((u64)swap_used_pages(), 7);

    /* An external release may not reclaim an in-flight (PENDING) slot: a
     * teardown racing the swapper must not hand the slot to a second page. */
    swap_slot_free(first);
    K_EXPECT_EQ((u64)swap_used_pages(), 7);
    swap_slot_abort(first); /* the swapper aborting its own slot may */
    K_EXPECT_EQ((u64)swap_used_pages(), 6);

    K_ASSERT(swap_test_slot_alloc() < 8); /* refill */
    u32 last = swap_test_slot_alloc();
    K_ASSERT(last < 8);
    K_EXPECT_EQ((u64)swap_used_pages(), 8);
    K_EXPECT_EQ((u64)swap_test_slot_alloc(), (u64)SWP_MAX_SLOTS); /* exhausted */

    swap_test_slot_mark_valid(last); /* as if the writeback finished */
    u64 entry = SWP_PTE_BIT | ((u64)last << SWP_SLOT_SHIFT);
    swap_pte_release(entry); /* a settled slot is externally releasable */
    K_EXPECT_EQ((u64)swap_used_pages(), 7);
    swap_pte_release(entry); /* idempotent */
    K_EXPECT_EQ((u64)swap_used_pages(), 7);

    swap_test_unbind();
    K_EXPECT_EQ((u64)swap_enabled(), 0);
}

/* swap_in_all walks the page table for fork: an entry whose VMA vanished must
 * still give its slot back. */
static void test_swap_in_all_releases_slot(void)
{
    static struct task t;
    static struct mm_struct mm;

    swap_test_reset();
    K_ASSERT(swap_test_bind(8));
    memset(&mm, 0, sizeof(mm));
    memset(&t, 0, sizeof(t));
    mm.pml4 = vmm_new_user_aspace();
    K_ASSERT(mm.pml4 != 0);
    t.mm = &mm;

    u64 dummy = pmm_alloc();
    K_ASSERT(dummy != 0);
    K_ASSERT(vmm_map_user(mm.pml4, USER_BASE, dummy, true, true, false) == 0);

    u32 slot = swap_test_slot_alloc();
    K_ASSERT(slot < 8);
    swap_test_slot_mark_valid(slot); /* as if the writeback finished */
    u64 entry = SWP_PTE_BIT | ((u64)slot << SWP_SLOT_SHIFT);
    K_ASSERT(vmm_user_pte_store(mm.pml4, USER_BASE, entry) == 0);
    pmm_free(dummy); /* the PTE no longer maps it */

    swap_in_all(&t, false); /* no VMA covers the address: the slot must be freed */
    K_EXPECT_EQ((u64)swap_used_pages(), 0);
    K_EXPECT_EQ(vmm_user_pte_raw(mm.pml4, USER_BASE), 0);

    /* The teardown runs under mm->pt_lock and must hand every table page
     * (root, pdpt, pd, pt) back to the buddy allocator. */
    u64 before = pmm_free_bytes();
    vmm_destroy_user_aspace(&mm, mm.pml4);
    K_EXPECT_EQ(pmm_free_bytes() - before, 4 * PAGE_SIZE);
    mm.pml4 = 0;
    swap_test_unbind();
    K_EXPECT_EQ((u64)swap_enabled(), 0);
}

KTEST("swap", KTEST_LATE, test_swap_entry_roundtrip);
KTEST("swap", KTEST_LATE, test_swap_real_backend);
KTEST("swap", KTEST_LATE, test_swap_on_off);
KTEST("swap", KTEST_LATE, test_swap_slots);
KTEST("swap", KTEST_LATE, test_swap_in_all_releases_slot);
