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

/* Physical frame buddy allocator (MAX_ORDER 10 => 4 MiB blocks).
 * Free lists are intrusive: the first 8 bytes of each free block hold the
 * next-free pointer. Per-order bitmaps record which blocks are free so the
 * buddy of a block being freed can be found and coalesced. */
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

/* safe zone: 0x10000 (64 KiB) -- above trampoline/GDT/E820, below EBDA */
#define BITS_BASE 0x10000UL

/* PMM_WINDOW_TOP (include/mm/mm.h) caps the managed window at the size of
 * the identity map / high-half alias.  See the comment there: a 4 GiB
 * clamp would send the seeding loop straight into unmapped VA 0x40000000 on any
 * real machine with >= ~1.1 GiB of RAM, and with no IDT yet installed that
 * is a triple fault, not a panic. */

static u64 base_addr, top_addr;      /* managed window */
static u64 reserved_lo, reserved_hi; /* [lo,hi) excluded (kernel image etc.) */
static u64 total_pg, free_pg;
static spinlock_t pmm_lock = SPINLOCK_INIT;

/* ---- order-0 reference counts (COW, see mm.h) ----
 * One u16 per 4 KiB frame of the managed window: PMM_WINDOW_TOP is 2 GiB,
 * so 524288 slots = 1 MiB of .bss, zeroed with the rest at boot.  Only
 * order-0 frames are counted (only they back user mappings); orders above
 * 0 bypass this entirely.  Counts are touched with relaxed atomics: the
 * interesting races are two address spaces dropping the last two
 * references of one shared frame concurrently, and a CAS loop settles
 * that without a global lock (the pmm_lock never covers a counted frame's
 * residency -- it guards the free lists, which a still-referenced frame is
 * not on).  u16 headroom is NR_TASKS (64) deep-fork chains at worst. */
#define REF_SLOTS (PMM_WINDOW_TOP >> 12)
static u16 frame_ref[REF_SLOTS];

/* Drop one owner.  Returns true when another owner still holds the frame
 * (so the caller must NOT free it), false when this was the last one --
 * or when nothing tracked the frame at all (a seed frame, or one that never
 * entered the count table), which must still be freed: a count of 0 must
 * never make a frame un-freeable. */
static bool frame_ref_drop(u64 pa)
{
    u16 *r = &frame_ref[pa >> 12];
    u16 v = __atomic_load_n(r, __ATOMIC_RELAXED);
    for (;;) {
        if (!v) return false; /* untracked */
        if (!__atomic_compare_exchange_n(r, &v, (u16)(v - 1), false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            continue; /* CAS failed: v now holds the live value, retry */
        return v > 1;
    }
}

/* MMIO ranges (the LFB) that must never be handed out as frames.
 * 16: the LFB, its two PD windows and the fixed high-half alias slots take
 * up to 7, and boot_reserve_firmware() adds up to 4 EFI/ACPI pages before
 * pmm_init() builds the free lists. */
#define RESV_MAX 16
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

/* does [pa, pa+size) touch any reserved range? */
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

    /* find the largest usable E820 region above 1 MiB */
    u64 best = 0, best_end = 0;
    for (int i = 0; i < bootinfo.map_len; i++) {
        struct e820_entry *e = &bootinfo.map[i];
        if (e->type != E820_RAM) continue;
        u64 lo = MAX(e->addr, 0x100000UL);
        u64 hi = e->addr + e->size;
        if (lo >= hi || lo > 0x100000000UL) /* stay under 4 GiB for DMA ease */
            continue;
        hi = MIN(hi, 0x100000000UL);
        hi = MIN(hi, PMM_WINDOW_TOP); /* ... and inside the mapped window */
        if (lo >= hi) continue;       /* region lives entirely above 1 GiB */
        if (hi - lo > best_end - best) {
            best = lo;
            best_end = hi;
        }
    }
    /* reserve everything up to the END of .bss (which contains the boot
     * stack): __bss_end is a VMA symbol */
    extern u8 __bss_end[];
    u64 kern_end = ALIGN_UP(VIRT_TO_PHYS((uptr)__bss_end), PAGE_SIZE);

    /* Not enough low RAM for the kernel image + the 16 MiB heap: say so and
     * stop.  Falling through would underflow kheap_place()'s subtraction,
     * wrap top_addr to ~2^64, and then memset() the bitmap below with a
     * wrapped-around length -- wiping the live page tables at 0x50000 and
     * triple-faulting one line after the e820 dump. */
    if (best_end < kern_end + (18UL << 20))
        panic("pmm: no usable e820 RAM for kernel+heap (map_len=%d best_end=%#lx)", bootinfo.map_len,
              best_end);

    /* carve the kernel heap out of the top before the buddy sees it */
    extern void kheap_place(u64 * region_top, u64 size);
    u64 heap_top = ALIGN_DOWN(best_end, 0x200000UL);
    kheap_place(&heap_top, 16 << 20); /* reserves downward, returns new top */

    reserved_lo = best;
    reserved_hi = kern_end;
    /* 2 MiB safety margin past the kernel image -- guards against any
     * off-by-frame in early allocations touching image-adjacent RAM */
    base_addr = ALIGN_UP(reserved_hi, PAGE_SIZE) + 0x200000UL;
    top_addr = heap_top;

    /* dynamically size bitmaps: place sequentially starting at BITS_BASE */
    u64 bit_total = 0;
    for (int o = 0; o < MAX_ORDER; o++) {
        order_bit_size[o] = bits_bytes(o);
        order_bits[o] = (u8 *)BITS_BASE + bit_total;
        bit_total += order_bit_size[o];
    }
    memset((u8 *)BITS_BASE, 0, bit_total);

    total_pg = (top_addr - base_addr) >> MIN_ORDER_BITS;
    free_pg = 0;

    /* seed the free lists with maximal aligned power-of-two blocks */
    u64 cur = base_addr;
    while (cur < top_addr) {
        int o = 0;
        while (o + 1 < MAX_ORDER && ((cur & ((2UL << (MIN_ORDER_BITS + o)) - 1)) == 0) &&
               cur + (2UL << (MIN_ORDER_BITS + o)) <= top_addr)
            o++;
        /* shrink a block until it clears every reserved MMIO range */
        while (o > 0 && resv_hits(cur, 1UL << (MIN_ORDER_BITS + o))) o--;
        if (resv_hits(cur, 1UL << MIN_ORDER_BITS)) {
            if (top_addr - cur >= 1UL << MIN_ORDER_BITS) total_pg--;
            cur += 1UL << MIN_ORDER_BITS;
            continue;
        }
        pmm_free_order(cur, o);
        cur += 1UL << (MIN_ORDER_BITS + o);
    }
    kprintf("[pmm] frames %#lx..#%lx (%lu KiB)\n", base_addr, top_addr,
            (top_addr - base_addr) >> 10);
}

/* fault injection, used only by the boot self-test: while armed, the
 * next `n` frame allocations fail exactly as an empty buddy would, so every
 * OOM branch (kmalloc's two, the page-table refill, the aspace root) can be
 * driven to its error return on a machine that has plenty of memory.
 * Exhausting RAM for real would take the whole boot down with it. */
static int oom_inject;

void pmm_inject_oom(int n)
{
    oom_inject = n;
}

/* ---- raw take/put on the global free lists (caller holds pmm_lock) ----
 * These deliberately do NOT touch free_pg: accounting happens at the boundary
 * where a frame actually changes hands between a CPU's stash and a caller, so
 * that moving a batch between the global lists and a per-CPU stash (which does
 * not change how many frames are "free") leaves the count alone. */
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
        /* unlink buddy from list[o] */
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

/* Disable/restore interrupts for the lock-free stash fast path.  The stash is
 * only ever touched by the local CPU with IRQs off, so an interrupt handler
 * that itself allocates/frees cannot interleave with a half-done push/pop. */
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

u64 pmm_alloc_order(int order)
{
    /* fault injection bypasses the stash so the OOM self-test still sees
     * a dry allocator even when the per-CPU cache is warm. */
    if (__atomic_load_n(&oom_inject, __ATOMIC_RELAXED) > 0) {
        __atomic_fetch_sub(&oom_inject, 1, __ATOMIC_RELAXED);
        return 0;
    }

    if (order == 0) {
        struct cpu_info *ci = this_cpu_data();
        u64 f = irq_save();
        if (ci->pcache_n == 0) {
            /* stash empty: bridge a batch in from the buddy.  Holds pmm_lock
             * (irqsave nests, still off) then pops one before re-enabling. */
            u64 flags;
            spin_lock_irqsave(&pmm_lock, &flags);
            int got = 0;
            while (got < PCACHE_N) {
                u64 a = buddy_take_locked(0);
                if (!a) break;
                ci->pcache[got++] = a;
            }
            ci->pcache_n = got;
            spin_unlock_irqrestore(&pmm_lock, flags); /* back to IRQs-off (f) */
            if (ci->pcache_n == 0) { irq_restore(f); return 0; } /* buddy dry */
        }
        u64 addr = ci->pcache[--ci->pcache_n];
        __atomic_fetch_sub(&free_pg, 1, __ATOMIC_RELAXED);
        /* first owner takes the count (see mm.h): store, not add -- a free
         * frame's count is 0 by construction, so 1 is the truth and a
         * non-zero residue would be a bug the store must not amplify */
        if (addr < PMM_WINDOW_TOP)
            __atomic_store_n(&frame_ref[addr >> 12], 1, __ATOMIC_RELAXED);
        irq_restore(f);
        /* A frame changed hands: memory flows again, so a shortage that
         * killed somebody earlier may kill again (kernel/mm/oom.c). */
        oom_frame_granted();
        return addr;
    }

    u64 flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    u64 addr = buddy_take_locked(order);
    if (addr) __atomic_fetch_sub(&free_pg, 1UL << order, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&pmm_lock, flags);
    if (addr) oom_frame_granted();
    return addr;
}

void pmm_free_order(u64 pa, int order)
{
    if (order == 0) {
        /* COW: another address space may still map this frame.  Dropping
         * our reference is all THIS owner owes -- only the last one hands
         * the frame to the stash/buddy below.  See mm.h for why an
         * untracked (0) count still falls through to the real free. */
        if (pa < PMM_WINDOW_TOP && frame_ref_drop(pa)) return;
        struct cpu_info *ci = this_cpu_data();
        u64 f = irq_save();
        if (ci->pcache_n < PCACHE_N) {
            ci->pcache[ci->pcache_n++] = pa;
            __atomic_fetch_add(&free_pg, 1, __ATOMIC_RELAXED);
            irq_restore(f);
            return;
        }
        /* stash full: hand this frame straight to the buddy under the lock */
        u64 flags;
        spin_lock_irqsave(&pmm_lock, &flags);
        buddy_put_locked(pa, 0);
        __atomic_fetch_add(&free_pg, 1, __ATOMIC_RELAXED);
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

/* Pressure reclaim: hand this CPU's stashed frames back to the buddy.  The
 * stash is private to its CPU and only touched here with IRQs off, so no IPI
 * or cross-CPU protocol is needed -- a fault path calls this on its own CPU.
 * free_pg does not move: a frame in the stash already counts as free, this
 * only shortens the path back to the global lists. */
u32 pmm_drain_stash(void)
{
    struct cpu_info *ci = this_cpu_data();
    u64 f = irq_save();
    u32 n = (u32)ci->pcache_n;
    if (!n) {
        irq_restore(f);
        return 0;
    }
    u64 flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    for (u32 i = 0; i < n; i++) buddy_put_locked(ci->pcache[i], 0);
    ci->pcache_n = 0;
    spin_unlock_irqrestore(&pmm_lock, flags);
    irq_restore(f);
    return n;
}

u64 pmm_free_bytes(void)
{ return free_pg << MIN_ORDER_BITS; }

void pmm_ref(u64 pa)
{
    /* Frames outside the managed window are never handed out as order-0
     * pages (the buddy only serves [base_addr, top_addr)), so there is no
     * slot to speak of -- and nothing that could share them either. */
    if (pa >= PMM_WINDOW_TOP) return;
    __atomic_fetch_add(&frame_ref[pa >> 12], 1, __ATOMIC_RELAXED);
}

u16 pmm_refcount(u64 pa)
{
    if (pa >= PMM_WINDOW_TOP) return 0;
    return __atomic_load_n(&frame_ref[pa >> 12], __ATOMIC_RELAXED);
}

/* The first order the buddy refuses (orders 0..MAX_ORDER-1 are valid).
 * Published so a test can assert the *actual* boundary instead of a
 * hardcoded order number that goes stale the moment MAX_ORDER moves. */
int pmm_max_order(void)
{ return MAX_ORDER; }
