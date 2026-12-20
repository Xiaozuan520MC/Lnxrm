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

/* Kernel heap: power-of-two segregated free lists over a reserved physical
 * region already mapped at KHEAP_VMA. Blocks >= 4 KiB go through the buddy.
 * Every allocation carries an 8-byte header storing the bin index / order. */
#include <mm/mm.h>
#include <console.h>
#include <sys/spinlock.h>
#include <sys/percpu.h>

#define NBINS KHEAP_NBINS /* 16,32,...,4096 */

/* The three constants below must agree or the small-block path silently
 * mis-sizes: NBINS decides how many free lists exist, PAGE_SIZE decides how
 * many chunks a refill page carves, and 4096 is the small/large cutoff in
 * kmalloc().  These asserts make a drift a build failure instead of heap
 * corruption. */
LNXRM_STATIC_ASSERT(PAGE_SIZE == 4096, "kheap refill math assumes 4 KiB pages");
LNXRM_STATIC_ASSERT(1UL << (KHEAP_NBINS - 1 + 4) == 4096,
                    "last bin must cover exactly 4096 bytes");
LNXRM_STATIC_ASSERT(PAGE_SIZE >> (KHEAP_NBINS - 1 + 4) >= 1,
                    "refill must carve >= 1 chunk per page in every bin");

static u64 heap_start, heap_end; /* virtual (== KHEAP_VMA window) */
static u64 heap_used;
struct hdr {
    u32 bin_or_order;
    u32 magic;
#define HEAP_MAGIC 0xECEC0001
};

/* Per-block tail canary: the last word of every chunk.  The header magic
 * catches double frees and wild pointers; this catches the other half --
 * a store that ran past the requested size and is about to land in the
 * next chunk's header.  The value is pointer-dependent so a linear
 * overflow cannot reproduce it by copying the previous chunk. */
#define HEAP_TAIL_MAGIC 0xECEC5A5AC0DE7A11ULL

static inline u64 *heap_tail_slot(const struct hdr *h, size_t chunk)
{ return (u64 *)((u8 *)h + chunk - sizeof(u64)); }

static inline void heap_tail_arm(struct hdr *h, size_t chunk)
{ *heap_tail_slot(h, chunk) = HEAP_TAIL_MAGIC ^ (uptr)h; }

static inline void heap_tail_check(const struct hdr *h, size_t chunk)
{
    if (*heap_tail_slot(h, chunk) != (HEAP_TAIL_MAGIC ^ (uptr)h))
        panic("kheap: tail canary smashed (overflow past %p)", (const void *)h);
}
static void *freelist[NBINS];
static spinlock_t kheap_lock = SPINLOCK_INIT;

/* Per-CPU magazines: the last few frees of each bin stay on the CPU that
 * freed them, so the common alloc/free pair never takes the global lock.
 * Only the owning CPU touches its row, always with interrupts off; the
 * global freelists and the buddy stay under kheap_lock.  Caps are in bytes
 * per row (~8 KiB max) so a warm magazine cannot park a large slice of the
 * heap: small chunks get the deep row, page-sized ones only a couple. */
#define KMAG_SLOT 8
struct kmag {
    void *slot[KMAG_SLOT];
    u8 n;
};
static struct kmag kmags[NBINS][MAX_CPUS];

static inline int kmag_cap(int b)
{ return (1UL << (b + 4)) <= 1024 ? KMAG_SLOT : 2; }

static inline u64 heap_irq_save(void)
{
    u64 f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    return f;
}
static inline void heap_irq_restore(u64 f)
{
    __asm__ volatile("push %0; popfq" :: "r"(f) : "memory", "cc");
}

/* Scratch cap for the trim walk: one entry per distinct page of one bin.
 * Two hundred and fifty-six pages is 1 MiB of a single chunk size; past that
 * a bin is busy enough that reclaim can wait for the next pass. */
#define KHEAP_TRIM_PAGES 256

void kheap_init(void)
{
    u64 phys, size;
    vmm_heap_region(&phys, &size);
    heap_start = KHEAP_VMA;
    heap_end = KHEAP_VMA + size;
    kprintf("[kheap] %lu MiB window at 0x%lx (phys 0x%lx)\n", size >> 20, heap_start, phys);
}

static inline int bin_of(size_t n)
{
    int b = 4; /* smallest bin covers <=16 */
    /* b < 63: for a huge n the shift would reach bit 64 and beyond, which is
     * undefined behaviour.  Clamped, an oversized n returns a bin index far
     * past KHEAP_NBINS -- the documented "no bin" sentinel -- instead of
     * stepping off the end of the shift. */
    while (b < 63 && (1UL << b) < n) b++;
    return b - 4;
}

/* published for the boot self-test: bin_of() is the one place where an
 * off-by-one turns into a silently mis-sized free list. */
int kheap_bin_of(size_t n)
{
    return bin_of(n);
}

u64 kheap_used_bytes(void)
{ return __atomic_load_n(&heap_used, __ATOMIC_RELAXED); }

/* Give back every page of bin `b` whose chunks are ALL on its free list.
 * Caller holds kheap_lock.  Returns the pages handed to the buddy.
 *
 * A page is carved into `PAGE_SIZE / chunk` chunks of the same bin, so "all
 * of this page's chunks are free" is exactly "the page shows up that many
 * times on the list".  The chunks of a freed page are unlinked from the list
 * before the frame goes back: leaving them linked would hand the buddy's
 * next owner a free list that points into memory somebody else now owns.
 *
 * The cost is O(distinct pages * list length), paid only by an explicit
 * reclaim pass (mm_reclaim) -- never on the ordinary alloc/free path.  That
 * is deliberate: reclaiming from kfree would move buddy totals in the
 * middle of a test (and of an ordinary operation), so the heap only shrinks
 * when somebody actually needs the memory. */
static u32 bin_trim_locked(int b)
{
    const size_t chunk = 1UL << (b + 4);
    const u32 per_page = (u32)(PAGE_SIZE / chunk);
    u64 pages[KHEAP_TRIM_PAGES];
    u32 npages = 0;
    u32 freeable = 0;
    u32 freed = 0;

    for (void *p = freelist[b]; p; p = *(void **)p) {
        u64 pg = ((u64)(uptr)p) & ~(u64)(PAGE_SIZE - 1);
        u32 i = 0;
        while (i < npages && pages[i] != pg) i++;
        if (i < npages) continue;
        if (npages == KHEAP_TRIM_PAGES) return 0; /* too many: leave as is */
        pages[npages++] = pg;
    }

    for (u32 i = 0; i < npages; i++) {
        u32 have = 0;
        for (void *p = freelist[b]; p; p = *(void **)p)
            if ((((u64)(uptr)p) & ~(u64)(PAGE_SIZE - 1)) == pages[i]) have++;
        if (have == per_page) freeable++;
    }
    /* Keep ONE empty page per bin as a magazine: an allocator that has just
     * given memory back is likely to ask for the same size again, and
     * reusing a page it still owns avoids a free/refill oscillation.  Bins
     * with nothing but that page to give therefore answer "nothing". */
    if (freeable <= 1) return 0;

    for (u32 i = 0; i < npages && freeable > 1; i++) {
        u32 have = 0;
        for (void *p = freelist[b]; p; p = *(void **)p)
            if ((((u64)(uptr)p) & ~(u64)(PAGE_SIZE - 1)) == pages[i]) have++;
        if (have != per_page) continue; /* a live chunk shares this page */

        /* Unlink this page's chunks: the next-pointer lives at the chunk. */
        u8 **link = (u8 **)&freelist[b];
        while (*link) {
            u8 *c = *link;
            if ((((u64)(uptr)c) & ~(u64)(PAGE_SIZE - 1)) == pages[i])
                *link = *(u8 **)c;
            else
                link = (u8 **)c;
        }
        /* The page was collected through the high-half alias; the buddy
         * speaks physical addresses only. */
        pmm_free(VIRT_TO_PHYS((uptr)pages[i]));
        freeable--;
        freed++;
    }
    return freed;
}

/* Hand every fully-empty page of every bin back to the buddy.  This is the
 * pressure path (mm_reclaim): a long-lived system that once had a burst of
 * short-lived objects would otherwise hold those frames forever.  The local
 * CPU's magazines are emptied into the freelists first -- otherwise their
 * chunks would pin pages this pass is supposed to free.  Other CPUs' rows
 * are private to them and are left alone (their own pressure path drains
 * them). */
u32 kheap_trim(void)
{
    struct cpu_info *ci = this_cpu_data();
    u64 flags;
    spin_lock_irqsave(&kheap_lock, &flags);
    if (ci && ci->id < MAX_CPUS) {
        for (int b = 0; b < NBINS; b++) {
            struct kmag *m = &kmags[b][ci->id];
            while (m->n) {
                void *p = m->slot[--m->n];
                *(void **)p = freelist[b];
                freelist[b] = p;
            }
        }
    }
    u32 n = 0;
    for (int b = 0; b < NBINS; b++) n += bin_trim_locked(b);
    spin_unlock_irqrestore(&kheap_lock, flags);
    return n;
}

#ifdef CONFIG_KTEST
/* Bytes parked on the segregated free lists.  A refill page is taken from the
 * buddy once and never handed back (kfree only links its chunks onto a free
 * list), so a case that compares buddy totals across its own allocations must
 * count these bytes as still-owned: otherwise the refill it happened to
 * trigger reads as a leaked frame.  Walking the lists is fine here -- this is
 * a test hook, not a hot path. */
u64 kheap_cached_bytes(void)
{
    u64 n = 0, flags;
    spin_lock_irqsave(&kheap_lock, &flags);
    for (int b = 0; b < NBINS; b++)
        for (void *p = freelist[b]; p; p = *(void **)p) n += 1UL << (b + 4);
    /* Magazine chunks are cached just like freelist chunks: a caller that
     * compares buddy totals across its own allocations must see them. */
    for (int c = 0; c < MAX_CPUS; c++)
        for (int b = 0; b < NBINS; b++)
            n += (u64)kmags[b][c].n * (1UL << (b + 4));
    spin_unlock_irqrestore(&kheap_lock, flags);
    return n;
}
#endif

void *kmalloc(size_t n)
{
    if (!n) n = 1;
    /* Guard the buddy path against a size_t wrap.  For a huge n, n + hdr sits
     * near 2^64 and ALIGN_UP() in the buddy branch below overflows down to a
     * tiny `need`, so a small block would be handed out as though it were
     * enormous -- a caller-driven heap overflow.  Nothing larger than the
     * buddy's biggest block (4 MiB) is satisfiable anyway, so reject it here
     * as a plain allocation failure.  (Buffers that outgrow this are paged,
     * not widened: the FAT32 driver holds its table as fat_npages frames.) */
    if (n > (4UL << 20) - sizeof(struct hdr) - sizeof(u64)) return NULL;

    /* Per-CPU magazine fast path: a block this CPU freed recently is still
     * ours, so handing it back needs no lock and no buddy walk.  The
     * zeroing and canary re-arm are the same as the shared path. */
    int bin = bin_of(n + sizeof(struct hdr) + sizeof(u64));
    struct cpu_info *ci = this_cpu_data();
    if (bin >= 0 && bin < NBINS && ci && ci->id < MAX_CPUS) {
        struct kmag *m = &kmags[bin][ci->id];
        u64 mf = heap_irq_save();
        if (m->n) {
            void *mp = m->slot[--m->n];
            heap_irq_restore(mf);
            struct hdr *mh = (struct hdr *)((u8 *)mp - sizeof(struct hdr));
            size_t mchunk = 1UL << (bin + 4);
            mh->magic = HEAP_MAGIC;
            heap_tail_arm(mh, mchunk);
            memset(mp, 0, mchunk - sizeof(*mh) - sizeof(u64));
            __atomic_fetch_add(&heap_used, mchunk, __ATOMIC_RELAXED);
            return mp;
        }
        heap_irq_restore(mf);
    }

    struct hdr *h;

    u64 flags;
    spin_lock_irqsave(&kheap_lock, &flags);

    if (n + sizeof(struct hdr) + sizeof(u64) > 4096) {
        int order = 0;
        size_t need = ALIGN_UP(n + sizeof(struct hdr) + sizeof(u64), PAGE_SIZE);
        while ((PAGE_SIZE << order) < need) order++;
        u64 pa = pmm_alloc_order(order);
        if (!pa) {
            /* an out-of-memory allocation is an error return, never
             * a panic -- otherwise a user program that loops brk()/fork()
             * until the buddy is dry takes the kernel down with it. */
            spin_unlock_irqrestore(&kheap_lock, flags);
            return NULL;
        }
        h = (struct hdr *)(PHYS_TO_VIRT(pa));
        h->bin_or_order = 0x80 | order;
        h->magic = HEAP_MAGIC;
        heap_tail_arm(h, (size_t)PAGE_SIZE << order);
        /* init_on_alloc at the heap level: the page may have been zeroed,
         * but a recycled buddy block is not, and the caller asked for n. */
        memset((u8 *)h + sizeof(*h), 0, n);
        /* account the whole buddy block, exactly what kfree() subtracts */
        __atomic_fetch_add(&heap_used, (u64)PAGE_SIZE << order, __ATOMIC_RELAXED);
        spin_unlock_irqrestore(&kheap_lock, flags);
        return (u8 *)h + sizeof(struct hdr);
    }

    int b = bin_of(n + sizeof(struct hdr) + sizeof(u64));
    if (!freelist[b]) {
        /* carve a fresh block from the buddy: one page per refill */
        u64 pa = pmm_alloc();
        if (!pa) {
            spin_unlock_irqrestore(&kheap_lock, flags);
            return NULL;
        }
        u8 *base = (u8 *)PHYS_TO_VIRT(pa);
        size_t sz = PAGE_SIZE >> (b + 4); /* chunks per page */
        for (size_t i = 0; i < sz; i++) {
            h = (struct hdr *)(base + i * (1UL << (b + 4)));
            h->bin_or_order = b;
            h->magic = HEAP_MAGIC;
            *(void **)((u8 *)h + sizeof(struct hdr)) = freelist[b];
            freelist[b] = (u8 *)h + sizeof(struct hdr);
        }
    }
    /* Defensive: the static asserts above prove sz >= 1 for every in-range
     * bin, so a successful refill leaves the list non-empty.  A NULL here
     * would be a silent constant drift; fail loudly as OOM instead. */
    if (!freelist[b]) {
        spin_unlock_irqrestore(&kheap_lock, flags);
        return NULL;
    }
    void *p = freelist[b];
    freelist[b] = *(void **)p;
    h = (struct hdr *)((u8 *)p - sizeof(struct hdr));
/* re-arm the magic. kfree poisons it on the way onto the
     * freelist (so a double free is caught), so a recycled block must have
     * it restored before it is handed out again. */
    h->magic = HEAP_MAGIC;
    size_t chunk = 1UL << (b + 4);
    heap_tail_arm(h, chunk);
    memset(p, 0, chunk - sizeof(*h) - sizeof(u64));
    __atomic_fetch_add(&heap_used, chunk, __ATOMIC_RELAXED);

    spin_unlock_irqrestore(&kheap_lock, flags);
    return p;
}

/* Bring-up paths where a NULL return would just be dereferenced a line
 * later by code with nowhere to go.  Runtime paths -- anything a user
 * program can reach -- must use kmalloc() and handle the NULL instead of
 * reaching for this. */
void *kmalloc_or_panic(size_t n)
{
    void *p = kmalloc(n);
    if (!p) panic("kmalloc: out of memory (%lu bytes)", n);
    return p;
}

void kfree(void *p)
{
    if (!p) return;
    struct hdr *h = (struct hdr *)((u8 *)p - sizeof(struct hdr));

    /* The buddy path (> 4096) keeps the shared-lock protocol: a page-sized
     * block is not worth a magazine row, and pmm has its own per-order
     * stash behind it. */
    if (h->bin_or_order & 0x80) {
        u64 flags;
        spin_lock_irqsave(&kheap_lock, &flags);
        if (h->magic != HEAP_MAGIC) {
            if (h->magic == 0) panic("kfree: double free %p", p);
            panic("kfree: bad magic %p (wild pointer or corrupt header)", p);
        }
        int order = h->bin_or_order & 0x7f;
        heap_tail_check(h, (size_t)PAGE_SIZE << order);
        __atomic_fetch_sub(&heap_used, (u64)PAGE_SIZE << order, __ATOMIC_RELAXED);
        pmm_free_order(VIRT_TO_PHYS((uptr)h), order);
        spin_unlock_irqrestore(&kheap_lock, flags);
        return;
    }

    /* Small block.  Claim it with a CAS on the magic instead of taking the
     * global lock: exactly one of two racing kfree()s sees HEAP_MAGIC and
     * poisons it, so the loser is caught as a double free below -- the same
     * guarantee the old in-lock check gave. */
    int b = h->bin_or_order;
    if (b >= NBINS) panic("kfree: bad block %p (bin %d out of range)", p, b);
    size_t chunk = 1UL << (b + 4);
    if ((uptr)h & (chunk - 1)) panic("kfree: bad block %p (bin %d misaligned)", p, b);
    if (!__sync_bool_compare_and_swap(&h->magic, HEAP_MAGIC, 0)) {
        if (h->magic == 0) panic("kfree: double free %p", p);
        panic("kfree: bad magic %p (wild pointer or corrupt header)", p);
    }
    heap_tail_check(h, chunk);
    __atomic_fetch_sub(&heap_used, chunk, __ATOMIC_RELAXED);

    struct cpu_info *ci = this_cpu_data();
    if (ci && ci->id < MAX_CPUS) {
        struct kmag *m = &kmags[b][ci->id];
        u64 mf = heap_irq_save();
        if (m->n < kmag_cap(b)) {
            m->slot[m->n++] = p;
            heap_irq_restore(mf);
            return;
        }
        heap_irq_restore(mf);
    }

    u64 flags;
    spin_lock_irqsave(&kheap_lock, &flags);
    *(void **)p = freelist[b];
    freelist[b] = p;
    spin_unlock_irqrestore(&kheap_lock, flags);
}
