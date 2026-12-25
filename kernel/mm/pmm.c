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

#include <mm/mm.h>
#include <console.h>
#include <boot.h>
#include <sys/spinlock.h>
#include <sys/percpu.h>

#define MAX_ORDER      11
#define MIN_ORDER_BITS 12

struct freelist {
    u64 head;
    u64 count;
};

static struct freelist fl[MAX_ORDER];
static u8 *order_bits[MAX_ORDER];     /* bitmaps, allocated from low scratch */
static u64 order_bit_size[MAX_ORDER]; /* actual bytes per order bitmap */

static u64 bits_base;


static u64 base_addr, top_addr;      /* managed window */
static u64 reserved_lo, reserved_hi; /* [lo,hi) excluded (kernel image etc.) */
static u64 total_pg, free_pg;
static spinlock_t pmm_lock = SPINLOCK_INIT;

#ifndef CONFIG_INIT_ON_ALLOC
#define CONFIG_INIT_ON_ALLOC 1
#endif

static void init_on_alloc(u64 pa, int order)
{
#if CONFIG_INIT_ON_ALLOC
    if (pa) memset((void *)PHYS_TO_VIRT(pa), 0, (size_t)PAGE_SIZE << order);
#else
    (void)pa;
    (void)order;
#endif
}

/* ---- order-0 metadata (COW, mapcount, LRU links) */
#define REF_SLOTS (PMM_WINDOW_TOP >> 12)
static struct page page_meta[REF_SLOTS];

LNXRM_STATIC_ASSERT(sizeof(struct page) == 32,
                    "page metadata stays two cache lines");

struct page *pmm_page(u64 pa)
{
    if (pa >= PMM_WINDOW_TOP) return NULL;
    return &page_meta[pa >> 12];
}

static bool frame_ref_drop(u64 pa)
{
    u16 *r = &page_meta[pa >> 12].refcount;
    u16 v = __atomic_load_n(r, __ATOMIC_RELAXED);
    for (;;) {
        if (!v) return false; /* untracked */
        if (!__atomic_compare_exchange_n(r, &v, (u16)(v - 1), false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            continue; /* CAS failed: v now holds the live value, retry */
        return v > 1;
    }
}

#define RESV_MAX 20
static struct {
    u64 lo, hi;
} resv[RESV_MAX];
static int resv_n;

void pmm_reserve(u64 lo, u64 hi)
{
    if (lo >= hi || resv_n >= RESV_MAX) return;
    resv[resv_n].lo = lo;
    resv[resv_n].hi = hi;
    resv_n++;
}

static int resv_hits(u64 pa, u64 size)
{
    for (int i = 0; i < resv_n; i++)
        if (pa < resv[i].hi && pa + size > resv[i].lo) return 1;
    return 0;
}

static inline u64 bits_bytes(int order)
{
    u64 blocks = (top_addr - base_addr) >> (MIN_ORDER_BITS + order);
    return (blocks + 7) / 8 + 1;
}

static inline int bit_get(int order, u64 pa)
{
    u64 idx = (pa - base_addr) >> (MIN_ORDER_BITS + order);
    return !!(order_bits[order][idx >> 3] & (1 << (idx & 7)));
}

static inline void bit_set(int order, u64 pa)
{
    u64 idx = (pa - base_addr) >> (MIN_ORDER_BITS + order);
    order_bits[order][idx >> 3] |= 1 << (idx & 7);
}

static inline void bit_clr(int order, u64 pa)
{
    u64 idx = (pa - base_addr) >> (MIN_ORDER_BITS + order);
    order_bits[order][idx >> 3] &= ~(1 << (idx & 7));
}

static inline u64 buddy_of(u64 pa, int order)
{
    u64 sz = 1UL << (MIN_ORDER_BITS + order);
    return pa ^ sz;
}

void pmm_init(void)
{
    extern u8 __kernel_start[], __bss_end[];
    u64 kern_start = VIRT_TO_PHYS((uptr)__kernel_start);
    u64 kern_end = ALIGN_UP(VIRT_TO_PHYS((uptr)__bss_end), PAGE_SIZE);

    u64 span_lo = 0, span_hi = 0;
    for (int i = 0; i < bootinfo.map_len; i++) {
        struct e820_entry *e = &bootinfo.map[i];
        if (e->type != E820_RAM) continue;
        u64 lo = MAX(e->addr, 0x100000UL);
        u64 hi = e->addr + e->size;
        if (lo >= hi || lo >= 0x100000000UL) /* stay under 4 GiB for DMA ease */
            continue;
        hi = MIN(hi, 0x100000000UL);
        hi = MIN(hi, PMM_WINDOW_TOP); /* ... and inside the mapped window */
        if (lo >= hi) continue;
        if (!span_lo || lo < span_lo) span_lo = lo;
        if (hi > span_hi) span_hi = hi;
    }

    if (!span_lo || span_hi < kern_end + (18UL << 20))
        panic("pmm: no usable e820 RAM for kernel+heap (map_len=%d top=%#lx)",
              bootinfo.map_len, span_hi);

    extern void kheap_place(u64 * region_top, u64 size);
    u64 heap_size = 16 << 20;
    u64 heap_top = 0;
    for (int i = 0; i < bootinfo.map_len; i++) {
        struct e820_entry *e = &bootinfo.map[i];
        if (e->type != E820_RAM) continue;
        u64 lo = MAX(e->addr, 0x100000UL);
        u64 hi = MIN(e->addr + e->size, PMM_WINDOW_TOP);
        if (lo >= hi) continue;
        u64 top = ALIGN_DOWN(hi, 0x200000UL);
        if (top < lo + heap_size) continue; /* window does not fit here */
        if (top - heap_size < kern_end + 0x200000UL) continue;
        if (top > heap_top) heap_top = top;
    }
    if (!heap_top)
        panic("pmm: no usable e820 region can hold the %lu MiB heap",
              heap_size >> 20);
    kheap_place(&heap_top, heap_size); /* reserves downward, returns new top */

    reserved_lo = kern_start & ~(PAGE_SIZE - 1);
    reserved_hi = kern_end + 0x200000UL;
    base_addr = span_lo;
    top_addr = heap_top;
    if (base_addr >= top_addr)
        panic("pmm: managed window is empty (%#lx..%#lx)", base_addr, top_addr);

    bits_base = ALIGN_UP(kern_end, PAGE_SIZE);
    u64 bit_total = 0;
    for (int o = 0; o < MAX_ORDER; o++) {
        order_bit_size[o] = bits_bytes(o);
        order_bits[o] = (u8 *)bits_base + bit_total;
        bit_total += order_bit_size[o];
    }
    if (bits_base + bit_total > reserved_hi)
        panic("pmm: bitmaps end %#lx past the reserved image window %#lx",
              bits_base + bit_total, reserved_hi);
    for (int i = 0; i < resv_n; i++)
        if (bits_base < resv[i].hi && bits_base + bit_total > resv[i].lo)
            panic("pmm: bitmaps %#lx..%#lx overlap reserved %#lx..%#lx",
                  bits_base, bits_base + bit_total, resv[i].lo, resv[i].hi);
    memset((u8 *)bits_base, 0, bit_total);

    pmm_reserve(reserved_lo, reserved_hi);

    {
        u64 hp, hs;
        vmm_heap_region(&hp, &hs);
        bool inside = false;
        for (int i = 0; i < bootinfo.map_len; i++) {
            struct e820_entry *e = &bootinfo.map[i];
            if (e->type == E820_RAM && hp >= e->addr && hp + hs <= e->addr + e->size) {
                inside = true;
                break;
            }
        }
        if (!inside)
            panic("pmm: heap %#lx..%#lx is not inside one usable e820 region", hp,
                  hp + hs);
    }

    total_pg = 0;
    free_pg = 0;

    for (int i = 0; i < bootinfo.map_len; i++) {
        struct e820_entry *e = &bootinfo.map[i];
        if (e->type != E820_RAM) continue;
        u64 lo = MAX(e->addr, base_addr);
        u64 hi = MIN(e->addr + e->size, top_addr);
        if (lo >= hi) continue;
        lo = ALIGN_UP(lo, PAGE_SIZE);
        hi = ALIGN_DOWN(hi, PAGE_SIZE);
        u64 cur = lo;
        while (cur < hi) {
            int o = 0;
            while (o + 1 < MAX_ORDER &&
                   ((cur & ((2UL << (MIN_ORDER_BITS + o)) - 1)) == 0) &&
                   cur + (2UL << (MIN_ORDER_BITS + o)) <= hi)
                o++;
            /* shrink a block until it clears every reserved MMIO range */
            while (o > 0 && resv_hits(cur, 1UL << (MIN_ORDER_BITS + o))) o--;
            u64 blk = 1UL << (MIN_ORDER_BITS + o);
            if (resv_hits(cur, blk)) { /* only order 0 can reach this */
                cur += blk;
                continue;
            }
            pmm_free_order(cur, o);
            total_pg += blk >> MIN_ORDER_BITS;
            cur += blk;
        }
    }
    kprintf("[pmm] frames %#lx..#%lx (%lu KiB), %lu KiB managed\n", base_addr,
            top_addr, (top_addr - base_addr) >> 10,
            total_pg << (MIN_ORDER_BITS - 10));
}

static int oom_inject;

void pmm_inject_oom(int n)
{
    oom_inject = n;
}

/* ---- raw take/put on the global free lists (caller holds pmm_lock) */
static u64 buddy_take_locked(int order)
{
    int o = order;
    if (o >= MAX_ORDER) return 0;
    while (o < MAX_ORDER && fl[o].count == 0) o++;
    if (o >= MAX_ORDER) return 0;

    u64 addr = fl[o].head;
    fl[o].head = *(u64 *)(uptr)addr;
    fl[o].count--;
    bit_clr(o, addr);

    while (o > order) { /* split down to the requested order */
        o--;
        u64 half = addr + (1UL << (MIN_ORDER_BITS + o));
        *(u64 *)(uptr)half = fl[o].head;
        fl[o].head = half;
        fl[o].count++;
        bit_set(o, half);
    }
    return addr;
}

static void buddy_put_locked(u64 pa, int order)
{
    int o = order;
    while (o + 1 < MAX_ORDER) {
        u64 bud = buddy_of(pa, o);
        if (bud < base_addr || bud >= top_addr) break; /* buddy outside managed window */
        if (!bit_get(o, bud)) break;
        u64 *p = &fl[o].head;
        while (*p != bud) p = (u64 *)(uptr)*p;
        *p = *(u64 *)(uptr)bud;
        fl[o].count--;
        bit_clr(o, bud);
        pa = MIN(pa, bud);
        o++;
    }
    *(u64 *)(uptr)pa = fl[o].head;
    fl[o].head = pa;
    fl[o].count++;
    bit_set(o, pa);
}

static inline u64 irq_save(void)
{
    u64 f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    return f;
}
static inline void irq_restore(u64 f)
{
    __asm__ volatile("push %0; popfq" :: "r"(f) : "memory", "cc");
}

static const u8 pcp_cap[PCP_ORDERS] = {32, 16, 8};

static void pcp_refill(struct cpu_info *ci, int order)
{
    u64 flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    int got = 0;
    while (got < pcp_cap[order]) {
        u64 a = buddy_take_locked(order);
        if (!a) break;
        ci->pcache[order][got++] = a;
    }
    ci->pcache_n[order] = (u8)got;
    spin_unlock_irqrestore(&pmm_lock, flags); /* back to IRQs-off */
}

u64 pmm_alloc_order(int order)
{
    if (order < 0 || order >= MAX_ORDER) return 0;

    if (__atomic_load_n(&oom_inject, __ATOMIC_RELAXED) > 0) {
        __atomic_fetch_sub(&oom_inject, 1, __ATOMIC_RELAXED);
        return 0;
    }

    if (order < PCP_ORDERS) {
        struct cpu_info *ci = this_cpu_data();
        u64 f = irq_save();
        if (ci->pcache_n[order] == 0) pcp_refill(ci, order);
        if (ci->pcache_n[order] == 0) {
            irq_restore(f);
            if (order != 0 || !mm_reclaim_active() || !reclaim_pages(1)) return 0;
            f = irq_save();
            if (ci->pcache_n[order] == 0) pcp_refill(ci, order);
            if (ci->pcache_n[order] == 0) { irq_restore(f); return 0; }
        }
        u64 addr = ci->pcache[order][--ci->pcache_n[order]];
        __atomic_fetch_sub(&free_pg, 1UL << order, __ATOMIC_RELAXED);
        if (order == 0 && addr < PMM_WINDOW_TOP) {
            struct page *m = &page_meta[addr >> 12];
            memset(m, 0, sizeof(*m)); /* no LRU links or flags from the last owner */
            m->refcount = 1;
        }
        irq_restore(f);
        init_on_alloc(addr, order);
        oom_frame_granted();
        return addr;
    }

    u64 flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    u64 addr = buddy_take_locked(order);
    if (addr) __atomic_fetch_sub(&free_pg, 1UL << order, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&pmm_lock, flags);
    if (addr && order == 0 && addr < PMM_WINDOW_TOP) {
        struct page *m = &page_meta[addr >> 12];
        memset(m, 0, sizeof(*m));
        m->refcount = 1;
    }
    if (addr) init_on_alloc(addr, order);
    if (addr) oom_frame_granted();
    return addr;
}

void pmm_free_order(u64 pa, int order)
{
    if (order < 0 || order >= MAX_ORDER) return;
    if (order == 0 && pa < PMM_WINDOW_TOP && frame_ref_drop(pa)) return;

    if (order < PCP_ORDERS) {
        struct cpu_info *ci = this_cpu_data();
        u64 f = irq_save();
        if (ci->pcache_n[order] < pcp_cap[order]) {
            ci->pcache[order][ci->pcache_n[order]++] = pa;
            __atomic_fetch_add(&free_pg, 1UL << order, __ATOMIC_RELAXED);
            irq_restore(f);
            return;
        }
        /* row full: hand this block straight to the buddy under the lock */
        u64 flags;
        spin_lock_irqsave(&pmm_lock, &flags);
        buddy_put_locked(pa, order);
        __atomic_fetch_add(&free_pg, 1UL << order, __ATOMIC_RELAXED);
        spin_unlock_irqrestore(&pmm_lock, flags);
        irq_restore(f);
        return;
    }

    u64 flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    buddy_put_locked(pa, order);
    __atomic_fetch_add(&free_pg, 1UL << order, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&pmm_lock, flags);
}

u32 pmm_drain_stash(void)
{
    struct cpu_info *ci = this_cpu_data();
    u64 f = irq_save();
    u32 n = 0;
    for (int o = 0; o < PCP_ORDERS; o++)
        n += (u32)ci->pcache_n[o] << o;
    if (!n) {
        irq_restore(f);
        return 0;
    }
    u64 flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    for (int o = 0; o < PCP_ORDERS; o++) {
        for (int i = 0; i < ci->pcache_n[o]; i++) buddy_put_locked(ci->pcache[o][i], o);
        ci->pcache_n[o] = 0;
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
    irq_restore(f);
    return n;
}

u64 pmm_free_bytes(void)
{ return free_pg << MIN_ORDER_BITS; }

u64 pmm_order_free(int order)
{
    if (order < 0 || order >= MAX_ORDER) return 0;
    u64 flags, n;
    spin_lock_irqsave(&pmm_lock, &flags);
    n = fl[order].count;
    spin_unlock_irqrestore(&pmm_lock, flags);
    return n;
}

u64 pmm_total_bytes(void)
{ return total_pg << MIN_ORDER_BITS; }

void pmm_ref(u64 pa)
{
    if (pa >= PMM_WINDOW_TOP) return;
    __atomic_fetch_add(&page_meta[pa >> 12].refcount, 1, __ATOMIC_RELAXED);
}

u16 pmm_refcount(u64 pa)
{
    if (pa >= PMM_WINDOW_TOP) return 0;
    return __atomic_load_n(&page_meta[pa >> 12].refcount, __ATOMIC_RELAXED);
}

int pmm_max_order(void)
{ return MAX_ORDER; }
