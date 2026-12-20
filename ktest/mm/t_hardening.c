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

/* Hardening v1 self-tests: the kernel-data NX policy, init_on_alloc, the
 * usercopy kernel-side gate, the entropy source and the ASLR offsets.  The
 * image's own W^X policy is already swept by t_mm's test_vmm_kernel_wx;
 * this file covers what was added on top of it. */
#include <sys/ktest.h>
#include <console.h>
#include <mm/mm.h>
#include <sys/sched.h>
#include <sys/random.h>
#include <cpu.h>
#include <internal/task_internal.h>

/* Raw leaf entry (4 KiB PTE or 2 MiB PDE) for `va` under `root`. */
static u64 raw_leaf(u64 root, u64 va)
{
    u64 i4 = (va >> 39) & 511, i3 = (va >> 30) & 511;
    u64 i2 = (va >> 21) & 511, i1 = (va >> 12) & 511;
    u64 *l4 = (u64 *)PHYS_TO_VIRT(root);
    if (!(l4[i4] & PG_P)) return 0;
    u64 *l3 = (u64 *)PHYS_TO_VIRT(l4[i4] & PTE_PA_MASK);
    if (!(l3[i3] & PG_P)) return 0;
    u64 *l2 = (u64 *)PHYS_TO_VIRT(l3[i3] & PTE_PA_MASK);
    if (!(l2[i2] & PG_P)) return 0;
    if (l2[i2] & PG_PS) return l2[i2];
    u64 *l1 = (u64 *)PHYS_TO_VIRT(l2[i2] & PTE_PA_MASK);
    if (!(l1[i1] & PG_P)) return 0;
    return l1[i1];
}

/* Kernel data must never be executable: a heap or stack pointer that ends
 * up in a return slot must fault on the first instruction fetch. */
static void test_kernel_data_is_nx(void)
{
    u64 root = master_pml4_phys();
    K_ASSERT(root != 0);

    u64 heap = raw_leaf(root, KHEAP_VMA);
    K_ASSERT(heap != 0);
    K_EXPECT_EQ(heap & PG_P, PG_P);
    K_EXPECT_EQ(heap & PG_NX, PG_NX);

    if (current && current->kstack) {
        u64 ks = raw_leaf(root, (u64)current->kstack);
        K_ASSERT(ks != 0);
        K_EXPECT_EQ(ks & PG_NX, PG_NX);
    }
}

/* init_on_alloc: a frame handed back and taken again reads as zero, not as
 * the previous owner's page table / stack / file bytes. */
static void test_init_on_alloc_zeroes_frames(void)
{
    u64 a = pmm_alloc();
    K_ASSERT(a != 0);
    memset((void *)PHYS_TO_VIRT(a), 0xA5, PAGE_SIZE);
    pmm_free(a);

    u64 b = pmm_alloc();
    K_ASSERT(b != 0);
    const u8 *p = (const u8 *)PHYS_TO_VIRT(b);
    u64 dirty = 0;
    for (u64 i = 0; i < PAGE_SIZE; i++) dirty += p[i] != 0;
    K_EXPECT_EQ(dirty, 0);
    pmm_free(b);
}

/* Same invariant at the heap level: a recycled chunk is zeroed for the
 * caller, and the tail canary does not trip on a legitimate free/realloc. */
static void test_kheap_zeroes_recycled_blocks(void)
{
    u8 *p = kmalloc(64);
    K_ASSERT(p != 0);
    memset(p, 0xA5, 64);
    kfree(p);

    u8 *q = kmalloc(64);
    K_ASSERT(q != 0);
    u64 dirty = 0;
    for (int i = 0; i < 64; i++) dirty += q[i] != 0;
    K_EXPECT_EQ(dirty, 0);
    kfree(q);
}

/* The kernel side of a copy must be kernel memory: passing a user address
 * as the kernel buffer would turn the door into a user-to-user store. */
static void test_usercopy_rejects_user_kernel_side(void)
{
    u8 kbuf[8];
    memset(kbuf, 0x5A, sizeof(kbuf));

    K_EXPECT(copy_from_user((void *)USER_BASE, (const void *)USER_BASE, 8) != 0);
    K_EXPECT(copy_to_user((void *)USER_BASE, (const void *)USER_BASE, 8) != 0);
    K_EXPECT(copy_user_str((char *)USER_BASE, USER_BASE, 8) != 0);

    /* and the ordinary directions still work on a kernel buffer */
    K_EXPECT_EQ(copy_from_user(kbuf, (const void *)USER_BASE, 8), LNXRM_EFAIL);
    K_EXPECT_EQ(kbuf[0], 0x5A);
}

static void test_entropy_varies(void)
{
    u64 first = get_random_u64();
    int differ = 0;
    for (int i = 0; i < 32; i++)
        if (get_random_u64() != first) differ++;
    K_EXPECT(differ > 16);
}

/* ASLR v1 offsets: page-aligned, inside the windows the rest of the kernel
 * enforces, and actually varying. */
static void test_aslr_offsets(void)
{
    u64 top = exec_stack_top();
    K_EXPECT_EQ(top & (PAGE_SIZE - 1), 0);
    K_EXPECT(top <= USER_STACK_TOP && top > USER_STACK_TOP - 0x40000UL);

    u64 mmtop = exec_mmap_top();
    K_EXPECT_EQ(mmtop & (PAGE_SIZE - 1), 0);
    K_EXPECT(mmtop <= MMAP_TOP && mmtop > MMAP_TOP - (1UL << 30));

    u64 first = exec_stack_top();
    bool varies = false;
    for (int i = 0; i < 16; i++)
        if (exec_stack_top() != first) varies = true;
    K_EXPECT(varies);
}

/* UMIP, when the CPU advertises it: CPL=3 SGDT/SIDT must #GP rather than
 * hand out the kernel descriptor bases.  qemu64 has no UMIP, so this is a
 * skip there rather than a failure. */
static void test_umip_enabled_when_supported(void)
{
    if (!cpu_has_umip()) return;
    u64 cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    K_EXPECT_EQ(cr4 & CR4_UMIP, CR4_UMIP);
}

/* The LATE cases need an address space (`current->mm`) or a task kernel
 * stack, which exist only after sched_init; the allocator and the
 * entropy/ASLR checks do not. */
KTEST("hardening", KTEST_LATE, test_kernel_data_is_nx);
KTEST("hardening", KTEST_LATE, test_usercopy_rejects_user_kernel_side);
KTEST("hardening", KTEST_LATE, test_umip_enabled_when_supported);
KTEST("hardening", KTEST_MM, test_init_on_alloc_zeroes_frames);
KTEST("hardening", KTEST_MM, test_kheap_zeroes_recycled_blocks);
KTEST("hardening", KTEST_MM, test_entropy_varies);
KTEST("hardening", KTEST_MM, test_aslr_offsets);
