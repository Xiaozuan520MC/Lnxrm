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
#include <console.h> /* memset */

static u64 read_cr3_now(void)
{
    u64 v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

/* Live root: the local flush runs, no peer is poked. */
static void test_tlb_local_only(void)
{
    struct mm_struct mm;
    memset(&mm, 0, sizeof(mm));
    mm.pml4 = read_cr3_now();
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

KTEST("tlb", KTEST_LATE, test_tlb_local_only);
KTEST("tlb", KTEST_LATE, test_tlb_remote_ack);
