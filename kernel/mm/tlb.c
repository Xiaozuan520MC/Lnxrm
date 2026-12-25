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

void tlb_ipi_handler(void)
{
    struct cpu_info *ci = this_cpu_data();
    u32 id = __atomic_load_n(&ci->tlb_req, __ATOMIC_ACQUIRE);
    u64 cr3 = read_cr3();
    __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
    __atomic_store_n(&ci->tlb_ack, id, __ATOMIC_RELEASE);
}

/* Publish the request on every active peer and send its IPI.  The send
 * lock only covers publication, never the ack wait. */
static u32 shootdown_send(struct mm_struct *mm, u8 *idx, u32 *id)
{
    u64 mask = __atomic_load_n(&mm->active_cpus, __ATOMIC_ACQUIRE);
    mask &= ~(1ULL << this_cpu_data()->id);
    if (!mask) return 0;

    u32 n = 0;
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
    return n;
}

/* Waits up to `max_spins` per peer.  Returns false on timeout; the IPI is
 * already in flight and the peer will acknowledge as soon as it runs. */
bool tlb_shootdown_mm_try(struct mm_struct *mm, u64 va, u64 len, u64 max_spins)
{
    if (!mm || !mm->pml4 || !len) return true;

    if (read_cr3() == mm->pml4) flush_local_range(va, len);

    u8 idx[MAX_CPUS];
    u32 id[MAX_CPUS];
    u32 n = shootdown_send(mm, idx, id);
    if (!n) return true;

    __asm__ volatile("sti" ::: "memory");
    bool ok = true;
    for (u32 k = 0; k < n && ok; k++) {
        struct cpu_info *c = &cpu_table[idx[k]];
        u64 spins = 0;
        while ((int)(__atomic_load_n(&c->tlb_ack, __ATOMIC_ACQUIRE) - id[k]) < 0) {
            __asm__ volatile("pause");
            if (++spins > max_spins) {
                extern bool diag;
                if (diag) {
                    struct task *t = c->_current;
                    kprintf("[tlb] no ack cpu=%u req=%u ack=%u depth=%u pre=%u"
                            " pid=%u state=%u sys=%u w=%#lx\n",
                            (unsigned)idx[k], (unsigned)id[k],
                            (unsigned)__atomic_load_n(&c->tlb_ack, __ATOMIC_RELAXED),
                            (unsigned)c->spin_depth, (unsigned)c->preempt_count,
                            t ? (unsigned)t->pid : 0u, t ? (unsigned)t->state : 0u,
                            t ? (unsigned)t->last_sys : 0u,
                            (unsigned long)c->wait_lock);
                }
                ok = false;
                break;
            }
        }
    }
    __asm__ volatile("cli" ::: "memory"); /* every caller is IF=1 already */
    return ok;
}

void tlb_shootdown_mm(struct mm_struct *mm, u64 va, u64 len)
{
    if (!mm || !mm->pml4 || !len) return;

    if (read_cr3() == mm->pml4) flush_local_range(va, len);

    u8 idx[MAX_CPUS];
    u32 id[MAX_CPUS];
    u32 n = shootdown_send(mm, idx, id);
    if (!n) return;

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
    __asm__ volatile("cli" ::: "memory");
}

#ifdef CONFIG_KTEST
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
