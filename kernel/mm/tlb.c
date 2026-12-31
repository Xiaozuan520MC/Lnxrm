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
    extern bool g_pti_on;
    extern bool g_pcid_on;
    if (len >= (u64)TLB_FLUSH_ALL_PAGES * PAGE_SIZE) {
        /* P2: with PTI+PCID a CR3 reload only clears the live tag -- user
         * -tag (pcid|0x800) entries of this mm would survive.  INVPCID
         * type2 drops every non-global entry regardless of tag. */
        if (g_pti_on && g_pcid_on) {
            extern void invpcid_all_non_global(void);
            invpcid_all_non_global();
        } else {
            u64 cr3 = read_cr3();
            __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
        }
        return;
    }
    u64 end = va + len;
    for (u64 p = va & ~0xfffULL; p < end; p += PAGE_SIZE)
        __asm__ volatile("invlpg (%0)" ::"r"(p) : "memory");
}

/* P1: one pending kernel-tlb payload; INVPCID.type1 for a dying pcid and/or
 * invlpg for a kernel-half range.  invlpg is the only flush that drops G=1
 * entries.  Idempotent: safe to run from both the IPI and the poll path.
 * Non-static on purpose: spin_lock_irqsave spins call it too, so ANY cli
 * spinner drains the request a peer is waiting for (fork-storm deadlock
 * fix: holder broadcasts inside pt_lock while the spinner waits bare). */
void ktlb_process_pending(void)
{
    struct cpu_info *ci = this_cpu_data();
    u32 kid = __atomic_load_n(&ci->ktlb_req, __ATOMIC_ACQUIRE);
    if ((int)(kid - __atomic_load_n(&ci->ktlb_ack, __ATOMIC_ACQUIRE)) > 0) {
        if (ci->ktlb_pcid) {
            extern void invpcid_single_context(u64 pcid);
            /* P2: an mm owns two tags once PTI is live -- kernel side
             * (pcid) and user side (pcid|0x800); drop both. */
            invpcid_single_context(ci->ktlb_pcid);
            invpcid_single_context((u64)ci->ktlb_pcid | 0x800);
        }
        if (ci->ktlb_lo != ci->ktlb_hi)
            for (u64 p = ci->ktlb_lo; p < ci->ktlb_hi; p += PAGE_SIZE)
                __asm__ volatile("invlpg (%0)" ::"r"(p) : "memory");
        __atomic_store_n(&ci->ktlb_ack, kid, __ATOMIC_RELEASE);
    }
}

void tlb_ipi_handler(void)
{
    struct cpu_info *ci = this_cpu_data();
    u32 id = __atomic_load_n(&ci->tlb_req, __ATOMIC_ACQUIRE);
    /* mm-range requests carry no payload: the CR3 reload below drops every
     * non-global entry.  GLOBAL kernel entries survive it by definition --
     * only the precise invlpg path (kernel broadcast) clears those. */
    bool mm_pending =
        (int)(id - __atomic_load_n(&ci->tlb_ack, __ATOMIC_ACQUIRE)) > 0;
    ktlb_process_pending();
    if (mm_pending) {
        /* P2: PTI+PCID needs the tag-blind type2 flush (see
         * flush_local_range); the plain reload stays for the legacy paths. */
        extern bool g_pti_on;
        extern bool g_pcid_on;
        if (g_pti_on && g_pcid_on) {
            extern void invpcid_all_non_global(void);
            invpcid_all_non_global();
        } else {
            u64 cr3 = read_cr3();
            __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
        }
        __atomic_store_n(&ci->tlb_ack, id, __ATOMIC_RELEASE);
    }
}

/* irqsave acquisition: the holder must never be preempted or re-enter, or
 * the lock value leaks (observed: two cpus both spinning on a lock whose
 * owner was rescheduled away).  While spinning, poll our own pending
 * kernel-tlb request: the holder may be waiting for exactly that ack, and
 * a cli spinner would otherwise starve it behind IF=0. */
static void tlb_send_lock_take(u64 *flags)
{
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(*flags) :: "memory");
    for (;;) {
        ktlb_process_pending();
        if (!__atomic_test_and_set(&tlb_send_lock.locked, __ATOMIC_ACQUIRE))
            return;
        __asm__ volatile("pause");
    }
}

static void tlb_send_lock_give(u64 flags)
{
    __atomic_store_n(&tlb_send_lock.locked, 0, __ATOMIC_RELEASE);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

static u32 tlb_send_all(u64 lo, u64 hi, u16 pcid)
{
    struct cpu_info *self = this_cpu_data();
    u8 idx[MAX_CPUS];
    u32 n = 0;

    for (u32 i = 0; i < MAX_CPUS; i++) {
        struct cpu_info *c = &cpu_table[i];
        if (!c->started || c == self) continue;
        __atomic_store_n(&c->ktlb_lo, lo, __ATOMIC_RELAXED);
        __atomic_store_n(&c->ktlb_hi, hi, __ATOMIC_RELAXED);
        __atomic_store_n(&c->ktlb_pcid, pcid, __ATOMIC_RELAXED);
        __atomic_fetch_add(&c->ktlb_req, 1u, __ATOMIC_ACQ_REL);
        idx[n++] = (u8)i;
        apic_send_ipi(c->apic_id, IPI_VECTOR_TLB, 0, 1);
    }
    return n;
}

/* Caller holds tlb_send_lock with IF=0.  Peers can always make progress:
 * a peer in user/kernel mode with IF=1 takes the IPI directly; a peer that
 * also waits for this lock polls its pending request from the spin loop. */
static void tlb_wait_all(u8 *idx, u32 n)
{
    for (u32 k = 0; k < n; k++) {
        struct cpu_info *c = &cpu_table[idx[k]];
        u64 spins = 0;
        while ((int)(__atomic_load_n(&c->ktlb_ack, __ATOMIC_ACQUIRE) -
                     __atomic_load_n(&c->ktlb_req, __ATOMIC_RELAXED)) < 0) {
            __asm__ volatile("pause");
            if (++spins > 400000000ULL)
                panic("tlb broadcast timeout cpu %u", (unsigned)idx[k]);
        }
    }
}

/* P1: kernel-half mappings are shared by every address space, so a kernel
 * VA change is broadcast to all started cpus.  Synchronous: the caller may
 * free or remap the frame the moment this returns.  The send lock is held
 * for the whole publish+wait so a single pending slot stays safe. */
void tlb_shootdown_kernel(u64 va, u64 len)
{
    if (!len) return;
    u64 lo = va & ~0xfffULL;
    u64 hi = ALIGN_UP(va + len, PAGE_SIZE);

    for (u64 p = lo; p < hi; p += PAGE_SIZE)
        __asm__ volatile("invlpg (%0)" ::"r"(p) : "memory");

    u64 flags;
    u8 idx[MAX_CPUS];
    tlb_send_lock_take(&flags);
    u32 n = tlb_send_all(lo, hi, 0);
    if (n) tlb_wait_all(idx, n);
    tlb_send_lock_give(flags);
}

/* P1: drop one pcid on every started cpu, synchronously.  mm_put calls
 * this before the pcid returns to the free list, so a later mm reusing it
 * can never observe stale translations. */
void tlb_flush_pcid_all_cpus(u16 pcid)
{
    extern void invpcid_single_context(u64 pcid);
    u64 flags;
    u8 idx[MAX_CPUS];
    tlb_send_lock_take(&flags);
    u32 n = tlb_send_all(0, 0, pcid);
    /* P2: self flushes both tags of the dying mm (kernel + user side) */
    invpcid_single_context(pcid);
    invpcid_single_context((u64)pcid | 0x800);
    if (n) tlb_wait_all(idx, n);
    tlb_send_lock_give(flags);
}

/* Publish the request on every active peer and send its IPI.  mm requests
 * carry no payload (the handler reloads CR3 when one is pending), so no
 * publication lock is needed -- concurrent senders just bump the counter.
 * The kernel-range and pcid senders serialize on tlb_send_lock instead. */
static u32 shootdown_send(struct mm_struct *mm, u8 *idx, u32 *id)
{
    u64 mask = __atomic_load_n(&mm->active_cpus, __ATOMIC_ACQUIRE);
    mask &= ~(1ULL << this_cpu_data()->id);
    if (!mask) return 0;

    u32 n = 0;
    for (u32 i = 0; i < MAX_CPUS; i++) {
        if (!(mask & (1ULL << i))) continue;
        struct cpu_info *c = &cpu_table[i];
        if (!c->started) continue;
        idx[n] = (u8)i;
        id[n] = __atomic_add_fetch(&c->tlb_req, 1, __ATOMIC_ACQ_REL);
        n++;
        apic_send_ipi(c->apic_id, IPI_VECTOR_TLB, 0, 1);
    }
    return n;
}

/* Waits up to `max_spins` per peer.  Returns false on timeout; the IPI is
 * already in flight and the peer will acknowledge as soon as it runs. */
bool tlb_shootdown_mm_try(struct mm_struct *mm, u64 va, u64 len, u64 max_spins)
{
    if (!mm || !mm->pml4 || !len) return true;

    /* P1: the live CR3 carries the pcid in bits [11:0]; compare roots only,
     * or the sender skips its own local flush after a tagged switch. */
    if ((read_cr3() & ~0xFFFULL) == mm->pml4) flush_local_range(va, len);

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

    if ((read_cr3() & ~0xFFFULL) == mm->pml4) flush_local_range(va, len);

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
            if (++spins > 400000000ULL) {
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
                panic("tlb shootdown timeout: cpu %u req %u ack %u",
                      (unsigned)idx[k], (unsigned)id[k],
                      (unsigned)__atomic_load_n(&c->tlb_ack, __ATOMIC_RELAXED));
            }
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
