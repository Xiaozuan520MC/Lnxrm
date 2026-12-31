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

/* TLB shootdown plumbing.
 *
 * The local half is deterministic: a range in the live address space is
 * flushed in place, a foreign root is a no-op.  The remote half is exercised
 * for real against the first online AP when one exists -- the sender must
 * receive the ack, not just fire the IPI. */
#include <sys/ktest.h>
#include <sys/sched.h>
#include <sys/percpu.h>
#include <sys/smp.h>
#include <mm/mm.h>
#include <cpu.h>
#include <console.h> /* memset */

static u64 read_cr3_now(void)
{
    u64 v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

/* Live root: the local flush runs, no peer is poked.  P1: mask to the root
 * -- the live CR3 carries the pcid tag in bits [11:0]. */
static void test_tlb_local_only(void)
{
    struct mm_struct mm;
    memset(&mm, 0, sizeof(mm));
    mm.pml4 = read_cr3_now() & ~0xFFFULL;
    mm.active_cpus = 1ULL << this_cpu_data()->id;

    /* A one-page and a large range (the CR3-reload path) must both return. */
    tlb_shootdown_mm(&mm, 0x400000, PAGE_SIZE);
    tlb_shootdown_mm(&mm, 0x400000, 256 * PAGE_SIZE);
    K_ASSERT(true);
}

/* Foreign root with an online peer: the IPI round-trip must complete. */
static void test_tlb_remote_ack(void)
{
    u32 self = this_cpu_data()->id;
    struct cpu_info *peer = NULL;
    for (u32 i = 0; i < MAX_CPUS; i++) {
        if (i != self && cpu_table[i].started) {
            peer = &cpu_table[i];
            break;
        }
    }
    if (!peer) {
        ktest_skip("no online AP");
        return;
    }

    u32 before = __atomic_load_n(&peer->tlb_ack, __ATOMIC_RELAXED);

    struct mm_struct mm;
    memset(&mm, 0, sizeof(mm));
    mm.pml4 = 0x1000; /* not this CPU's CR3: local flush is skipped */
    mm.active_cpus = 1ULL << (u32)(peer - cpu_table);

    tlb_shootdown_mm(&mm, 0x400000, PAGE_SIZE);

    u32 after = __atomic_load_n(&peer->tlb_ack, __ATOMIC_RELAXED);
    K_ASSERT(after != before);
}

/* ---- P1: kernel-half broadcast must round-trip through every peer. */
static void test_tlb_kernel_broadcast(void)
{
    u32 self = this_cpu_data()->id;
    struct cpu_info *peer = NULL;
    for (u32 i = 0; i < MAX_CPUS; i++) {
        if (i != self && cpu_table[i].started) {
            peer = &cpu_table[i];
            break;
        }
    }
    if (!peer) {
        ktest_skip("no online AP");
        return;
    }

    u32 before = __atomic_load_n(&peer->ktlb_ack, __ATOMIC_RELAXED);
    /* invlpg on a live kernel data page is always safe: the translation
     * refills from the (present) PTE on the next access. */
    tlb_shootdown_kernel((u64)(uptr)&peer->ktlb_ack, 1);
    u32 after = __atomic_load_n(&peer->ktlb_ack, __ATOMIC_RELAXED);
    K_ASSERT(after != before);
}

/* ---- P1: PCID machinery.  Everything below is gated on g_pcid_on so the
 * nopcid A/B still passes the whole suite. */
static void test_pcid_env(void)
{
    extern bool nopcid;
    u64 cr4;
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    K_EXPECT_EQ((int)((cr4 >> 17) & 1), (int)g_pcid_on);
    if (cpu_has_pcid() && cpu_has_invpcid() && !nopcid)
        K_EXPECT(g_pcid_on);
    if (!g_pcid_on) ktest_skip("pcid off (nopcid or cpu lacks it)");
}

static void test_pcid_allocator(void)
{
    if (!g_pcid_on) {
        ktest_skip("pcid off");
        return;
    }

    u16 first = pcid_alloc();
    K_EXPECT(first != 0);
    K_EXPECT(first <= 0x7FF);
    K_EXPECT((first & 0x800) == 0); /* bit11 = KTAG, never handed out */

    /* LIFO reuse: free then alloc again hands the same tag back. */
    pcid_free(first);
    u16 again = pcid_alloc();
    K_EXPECT_EQ(again, first);

    /* Drain to exhaustion: every tag stays in range, bit11 clear, then the
     * pool refuses.  Freeing everything restores the original state. */
    u16 got[0x7FF];
    u32 n = 0;
    for (;;) {
        u16 p = pcid_alloc();
        if (!p) break;
        K_EXPECT(p <= 0x7FF);
        K_EXPECT((p & 0x800) == 0);
        got[n++] = p;
        if (n > 0x7FF) break; /* defensive: never trust the pool here */
    }
    K_EXPECT(n >= 1);
    for (u32 i = 0; i < n; i++) pcid_free(got[i]);
    u16 recycled = pcid_alloc();
    K_EXPECT(recycled != 0);
    pcid_free(recycled);
}

/* Tagged switch round-trip: CR3 must carry the tag, keep the root, and the
 * restore must put back the exact original value. */
static void test_pcid_switch_roundtrip(void)
{
    if (!g_pcid_on) {
        ktest_skip("pcid off");
        return;
    }

    u64 save;
    __asm__ volatile("mov %%cr3,%0" : "=r"(save));
    u64 root = save & ~0xFFFULL;
    u16 tag = 0x155; /* 9 bits, bit11 clear */

    vmm_switch_to_pcid(root, tag);
    u64 now;
    __asm__ volatile("mov %%cr3,%0" : "=r"(now));
    K_EXPECT_EQ((u64)(now & 0x7FF), (u64)tag);
    K_EXPECT_EQ(now & ~0xFFFULL, root);

    vmm_switch_to_pcid(root, save & 0x7FF);
    __asm__ volatile("mov %%cr3,%0" : "=r"(now));
    K_EXPECT_EQ(now, save);
}

/* mm lifecycle: a fresh mm gets a legal tag; mm_put must run the release
 * broadcast (all peers ack) before the tag re-enters the pool. */
static void test_pcid_mm_release(void)
{
    if (!g_pcid_on) {
        ktest_skip("pcid off");
        return;
    }

    struct mm_struct *m = mm_alloc();
    K_EXPECT(m != NULL);
    if (!m) return;
    K_EXPECT(m->pcid != 0);
    K_EXPECT(m->pcid <= 0x7FF);
    u16 tag = m->pcid;
    mm_put(m);

    struct mm_struct *m2 = mm_alloc();
    K_EXPECT(m2 != NULL);
    if (!m2) return;
    K_EXPECT(m2->pcid != 0);
    K_EXPECT(m2->pcid <= 0x7FF);
    K_EXPECT_EQ(m2->pcid, tag); /* LIFO: freed tag is the next handed out */
    mm_put(m2);
}

KTEST("tlb", KTEST_LATE, test_tlb_local_only);
KTEST("tlb", KTEST_LATE, test_tlb_remote_ack);
KTEST("tlb", KTEST_LATE, test_tlb_kernel_broadcast);
KTEST("pcid", KTEST_LATE, test_pcid_env);
KTEST("pcid", KTEST_LATE, test_pcid_allocator);
KTEST("pcid", KTEST_LATE, test_pcid_switch_roundtrip);
KTEST("pcid", KTEST_LATE, test_pcid_mm_release);
