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

/* Bitmaps live directly above .bss (see pmm_init): the old fixed 0x10000
 * was only safe while PMM_WINDOW_TOP stayed small enough that the order-0
 * bitmap could not reach the page tables at 0x50000. */
static u64 bits_base;

/* PMM_WINDOW_TOP (include/mm/mm.h) caps the managed window at the size of
 * the identity map / high-half alias.  See the comment there: a 4 GiB
 * clamp would send the seeding loop straight into unmapped VA 0x40000000 on any
 * real machine with >= ~1.1 GiB of RAM, and with no IDT yet installed that
 * is a triple fault, not a panic. */

static u64 base_addr, top_addr;      /* managed window */
static u64 reserved_lo, reserved_hi; /* [lo,hi) excluded (kernel image etc.) */
static u64 total_pg, free_pg;
static spinlock_t pmm_lock = SPINLOCK_INIT;

/* init_on_alloc: every frame changes hands zeroed.  A caller that forgets
 * to clear would otherwise leak whatever the previous owner left -- a page
 * table, a kernel stack, another process's file data -- into user space. */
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

/* ---- order-0 metadata (COW, mapcount, LRU links) ----
 * One struct page per 4 KiB frame of the managed window: PMM_WINDOW_TOP is
 * 2 GiB, so 524288 slots x 16 B = 8 MiB of .bss, zeroed with the rest at
 * boot.  Only order-0 frames are tracked (only they back user mappings);
 * orders above 0 bypass this entirely.  Counts are touched with relaxed
 * atomics: the interesting races are two address spaces dropping the last
 * two references of one shared frame concurrently, and a CAS loop settles
 * that without a global lock (the pmm_lock never covers a counted frame's
 * residency -- it guards the free lists, which a still-referenced frame is
 * not on).  u16 headroom is NR_TASKS (64) deep-fork chains at worst. */
#define REF_SLOTS (PMM_WINDOW_TOP >> 12)
static struct page page_meta[REF_SLOTS];

LNXRM_STATIC_ASSERT(sizeof(struct page) == 16, "page metadata stays compact");

struct page *pmm_page(u64 pa)
{
    if (pa >= PMM_WINDOW_TOP) return NULL;
    return &page_meta[pa >> 12];
}

/* Drop one owner.  Returns true when another owner still holds the frame
 * (so the caller must NOT free it), false when this was the last one --
 * or when nothing tracked the frame at all (a seed frame, or one that never
 * entered the count table), which must still be freed: a count of 0 must
 * never make a frame un-freeable. */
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

/* MMIO ranges (the LFB) that must never be handed out as frames.
 * 16: the LFB, its two PD windows and the fixed high-half alias slots take
 * up to 7, boot_reserve_firmware() adds up to 4 EFI/ACPI pages before
 * pmm_init() builds the free lists, and pmm_init() adds the kernel image
 * itself.  20 leaves headroom: a silently dropped reservation would hand the
 * running kernel's own frames to the buddy. */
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
    extern u8 __kernel_start[], __bss_end[];
    u64 kern_start = VIRT_TO_PHYS((uptr)__kernel_start);
    u64 kern_end = ALIGN_UP(VIRT_TO_PHYS((uptr)__bss_end), PAGE_SIZE);

    /* The managed span is every usable region inside the window, not just
     * the largest one.  Holes between regions keep their bitmap bits clear,
     * so the buddy never hands them out and never coalesces across them. */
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

    /* Not enough low RAM for the kernel image + the 16 MiB heap: say so and
     * stop.  Falling through would underflow kheap_place()'s subtraction,
     * wrap top_addr to ~2^64, and then memset() the bitmap below with a
     * wrapped-around length. */
    if (!span_lo || span_hi < kern_end + (18UL << 20))
        panic("pmm: no usable e820 RAM for kernel+heap (map_len=%d top=%#lx)",
              bootinfo.map_len, span_hi);

    /* carve the kernel heap out of the top before the buddy sees it */
    extern void kheap_place(u64 * region_top, u64 size);
    u64 heap_top = ALIGN_DOWN(span_hi, 0x200000UL);
    kheap_place(&heap_top, 16 << 20); /* reserves downward, returns new top */

    /* The image is kept out of the buddy as a reserved range, not by raising
     * the window floor: KASLR can load it tens of megabytes above 1 MiB and
     * the RAM underneath it is ordinary usable memory -- a floor at the
     * image end threw that away (at -m 128 a 50 MiB slide halved the pool,
     * and the systest quota case could no longer hand out its 64 MiB).  The
     * 2 MiB above the image hold the boot-time bitmaps. */
    reserved_lo = kern_start & ~(PAGE_SIZE - 1);
    reserved_hi = kern_end + 0x200000UL;
    base_addr = span_lo;
    top_addr = heap_top;
    if (base_addr >= top_addr)
        panic("pmm: managed window is empty (%#lx..%#lx)", base_addr, top_addr);

    /* Account the bitmap size before trusting the margin: if a future
     * window raise makes the bitmaps overflow it, fail here instead of
     * scribbling over the first seeded frames. */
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
    /* The bitmaps sit in ordinary RAM the firmware can also describe as
     * its own (EFI runtime pages are typically right above .bss). */
    for (int i = 0; i < resv_n; i++)
        if (bits_base < resv[i].hi && bits_base + bit_total > resv[i].lo)
            panic("pmm: bitmaps %#lx..%#lx overlap reserved %#lx..%#lx",
                  bits_base, bits_base + bit_total, resv[i].lo, resv[i].hi);
    memset((u8 *)bits_base, 0, bit_total);

    /* Reserve the image (and the bitmaps above it) only now: the checks
     * above are about *firmware* ranges, and this one deliberately contains
     * the bitmaps themselves. */
    pmm_reserve(reserved_lo, reserved_hi);

    /* The heap was carved from the top of the highest usable region; prove
     * it did not spill into a hole when the E820 map is fragmented. */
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

    /* Seed every usable region in [base_addr, top_addr) separately.  A
     * block never crosses a region end (the alignment loop is bounded by
     * `hi`), and a hole's bits stay clear, so buddy_put cannot merge into
     * memory that was never handed out. */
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

/* Per-order stash caps.  The budget is bytes, not blocks: a CPU parks at
 * most ~128 KiB in each row, so a stash cannot hide a meaningful slice of
 * RAM from a pressure reclaim.  Order 0 is the hot one (page faults, COW,
 * page tables) and gets the deepest row; larger orders are refilled in
 * smaller batches because each block is worth more frames. */
static const u8 pcp_cap[PCP_ORDERS] = {32, 16, 8};

/* Move a batch from the buddy into this CPU's stash.  The frames were
 * already counted free, and they stay counted free while stashed (see
 * buddy_take_locked above), so free_pg does not move here. */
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

    /* fault injection bypasses the stash so the OOM self-test still sees
     * a dry allocator even when the per-CPU cache is warm. */
    if (__atomic_load_n(&oom_inject, __ATOMIC_RELAXED) > 0) {
        __atomic_fetch_sub(&oom_inject, 1, __ATOMIC_RELAXED);
        return 0;
    }

    if (order < PCP_ORDERS) {
        struct cpu_info *ci = this_cpu_data();
        u64 f = irq_save();
        if (ci->pcache_n[order] == 0) pcp_refill(ci, order);
        if (ci->pcache_n[order] == 0) { irq_restore(f); return 0; } /* buddy dry */
        u64 addr = ci->pcache[order][--ci->pcache_n[order]];
        __atomic_fetch_sub(&free_pg, 1UL << order, __ATOMIC_RELAXED);
        /* first owner takes the count (see mm.h): store, not add -- a free
         * frame's count is 0 by construction, so 1 is the truth and a
         * non-zero residue would be a bug the store must not amplify */
        if (order == 0 && addr < PMM_WINDOW_TOP)
            __atomic_store_n(&page_meta[addr >> 12].refcount, 1, __ATOMIC_RELAXED);
        irq_restore(f);
        init_on_alloc(addr, order);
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
    if (addr) init_on_alloc(addr, order);
    if (addr) oom_frame_granted();
    return addr;
}

void pmm_free_order(u64 pa, int order)
{
    if (order < 0 || order >= MAX_ORDER) return;
    /* COW: another address space may still map this frame.  Dropping
     * our reference is all THIS owner owes -- only the last one hands
     * the frame to the stash/buddy below.  See mm.h for why an
     * untracked (0) count still falls through to the real free. */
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

/* Pressure reclaim: hand this CPU's stashed blocks back to the buddy.  The
 * stash is private to its CPU and only touched here with IRQs off, so no IPI
 * or cross-CPU protocol is needed -- a fault path calls this on its own CPU.
 * free_pg does not move: stashed frames already count as free, this only
 * shortens the path back to the global lists.  The return value is in
 * frames, so a drain of one order-2 block reports four. */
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

/* Free blocks of exactly this order on the buddy lists (each block is
 * 2^order frames).  /proc/buddyinfo reports one column per order. */
u64 pmm_order_free(int order)
{
    if (order < 0 || order >= MAX_ORDER) return 0;
    u64 flags, n;
    spin_lock_irqsave(&pmm_lock, &flags);
    n = fl[order].count;
    spin_unlock_irqrestore(&pmm_lock, flags);
    return n;
}

/* Total managed frames as bytes (the kernel's "physical memory" figure). */
u64 pmm_total_bytes(void)
{ return total_pg << MIN_ORDER_BITS; }

void pmm_ref(u64 pa)
{
    /* Frames outside the managed window are never handed out as order-0
     * pages (the buddy only serves [base_addr, top_addr)), so there is no
     * slot to speak of -- and nothing that could share them either. */
    if (pa >= PMM_WINDOW_TOP) return;
    __atomic_fetch_add(&page_meta[pa >> 12].refcount, 1, __ATOMIC_RELAXED);
}

u16 pmm_refcount(u64 pa)
{
    if (pa >= PMM_WINDOW_TOP) return 0;
    return __atomic_load_n(&page_meta[pa >> 12].refcount, __ATOMIC_RELAXED);
}

/* The first order the buddy refuses (orders 0..MAX_ORDER-1 are valid).
 * Published so a test can assert the *actual* boundary instead of a
 * hardcoded order number that goes stale the moment MAX_ORDER moves. */
int pmm_max_order(void)
{ return MAX_ORDER; }
