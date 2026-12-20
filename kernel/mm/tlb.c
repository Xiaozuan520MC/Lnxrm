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

/* Cross-CPU TLB invalidation.
 *
 * Only CPUs whose mm->active_cpus bit is set can hold TLB entries for an
 * address space: switch_to() writes CR3 on every address-space change, and
 * that write flushes non-global entries, so a CPU that moved away cannot
 * serve a stale translation.  The bit is set before the incoming CR3 is
 * installed and cleared before the outgoing one is replaced.
 *
 * One global send lock serialises only the "publish sequence + fire IPI"
 * step.  The ack wait happens after the lock is released and with
 * interrupts on: holding it across the wait would deadlock even on -smp 2,
 * because the peer spinning on that lock with IF=0 could never take the
 * IPI that would let us finish.  A later request may bump a target's
 * sequence past ours; the wait accepts "ack >= id" because that later
 * flush also removed the translations we were invalidating.
 */
#include <sys/sched.h>
#include <sys/percpu.h>
#include <sys/smp.h>
#include <apic.h>
#include <mm/mm.h>
#include <console.h>

#define TLB_FLUSH_ALL_PAGES 64 /* beyond this, reload CR3 instead */

static spinlock_t tlb_send_lock = SPINLOCK_INIT;

static inline u64 read_cr3(void)
{
    u64 v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static void flush_local_range(u64 va, u64 len)
{
    if (len >= (u64)TLB_FLUSH_ALL_PAGES * PAGE_SIZE) {
        u64 cr3 = read_cr3();
        __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
        return;
    }
    u64 end = va + len;
    for (u64 p = va & ~0xfffULL; p < end; p += PAGE_SIZE)
        __asm__ volatile("invlpg (%0)" ::"r"(p) : "memory");
}

/* Runs on a peer CPU after IPI_VECTOR_TLB.  Its current CR3 is the only
 * address space that CPU can have cached, so reloading it is the flush; the
 * ack publishes completion to the sender. */
void tlb_ipi_handler(void)
{
    struct cpu_info *ci = this_cpu_data();
    u32 id = __atomic_load_n(&ci->tlb_req, __ATOMIC_ACQUIRE);
    u64 cr3 = read_cr3();
    __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
    __atomic_store_n(&ci->tlb_ack, id, __ATOMIC_RELEASE);
}

void tlb_shootdown_mm(struct mm_struct *mm, u64 va, u64 len)
{
    if (!mm || !mm->pml4 || !len) return;

    if (read_cr3() == mm->pml4) flush_local_range(va, len);

    u64 mask = __atomic_load_n(&mm->active_cpus, __ATOMIC_ACQUIRE);
    mask &= ~(1ULL << this_cpu_data()->id);
    if (!mask) return;

    u8 idx[MAX_CPUS];
    u32 id[MAX_CPUS];
    u32 n = 0;

    /* The send lock covers ONLY publishing this request's sequence number
     * and firing the IPI.  It must not cover the ack wait: a peer doing its
     * own shootdown would spin on this lock with interrupts off, never take
     * our IPI, and both CPUs would wait forever.  Releasing first also lets
     * a later request bump the sequence past ours; the wait accepts
     * "ack >= id" because any later flush also removed our translations. */
    u64 flags;
    spin_lock_irqsave(&tlb_send_lock, &flags);
    for (u32 i = 0; i < MAX_CPUS; i++) {
        if (!(mask & (1ULL << i))) continue;
        struct cpu_info *c = &cpu_table[i];
        if (!c->started) continue;
        idx[n] = (u8)i;
        id[n] = __atomic_add_fetch(&c->tlb_req, 1, __ATOMIC_ACQ_REL);
        n++;
        apic_send_ipi(c->apic_id, IPI_VECTOR_TLB, 0, 1);
    }
    spin_unlock_irqrestore(&tlb_send_lock, flags);
    if (!n) return;

    /* Wait with interrupts enabled: a peer may be shooting this CPU down at
     * the same time, and its IPI has to be able to land here.  The original
     * IF state (captured by irqsave) is restored afterwards. */
    __asm__ volatile("sti" ::: "memory");
    for (u32 k = 0; k < n; k++) {
        struct cpu_info *c = &cpu_table[idx[k]];
        u64 spins = 0;
        while ((int)(__atomic_load_n(&c->tlb_ack, __ATOMIC_ACQUIRE) - id[k]) < 0) {
            __asm__ volatile("pause");
            if (++spins > 400000000ULL)
                panic("tlb shootdown timeout: cpu %u req %u ack %u",
                      (unsigned)idx[k], (unsigned)id[k],
                      (unsigned)__atomic_load_n(&c->tlb_ack, __ATOMIC_RELAXED));
        }
    }
    if (!(flags & 0x200)) __asm__ volatile("cli" ::: "memory");
}

#ifdef CONFIG_KTEST
/* Runs after smp_init(): the boot-time ktest stages precede AP bring-up, so
 * this is the one place that can prove the remote handshake against a live
 * AP before user space starts issuing munmap(). */
void tlb_selftest_after_smp(void)
{
    struct cpu_info *self = this_cpu_data();
    struct cpu_info *peer = NULL;
    for (u32 i = 0; i < MAX_CPUS; i++) {
        if (i != self->id && cpu_table[i].started) {
            peer = &cpu_table[i];
            break;
        }
    }
    if (!peer) {
        kprintf("[ktest] tlb post-smp: no online AP\n");
        return;
    }

    struct mm_struct mm;
    memset(&mm, 0, sizeof(mm));
    mm.pml4 = 0x1000; /* not this CPU's CR3: only the remote path runs */
    mm.active_cpus = 1ULL << (u32)(peer - cpu_table);

    u32 before = __atomic_load_n(&peer->tlb_ack, __ATOMIC_RELAXED);
    tlb_shootdown_mm(&mm, 0x400000, PAGE_SIZE);
    u32 after = __atomic_load_n(&peer->tlb_ack, __ATOMIC_RELAXED);
    if (after == before) panic("tlb post-smp shootdown: no ack from cpu %u",
                               (unsigned)(peer - cpu_table));
    kprintf("[ktest] tlb post-smp shootdown ok (ack %u -> %u)\n",
            (unsigned)before, (unsigned)after);
}
#endif
