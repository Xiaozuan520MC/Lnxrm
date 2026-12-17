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
static void *freelist[NBINS];
static spinlock_t kheap_lock = SPINLOCK_INIT;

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
{
    return heap_used;
}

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
 * short-lived objects would otherwise hold those frames forever. */
u32 kheap_trim(void)
{
    u64 flags;
    spin_lock_irqsave(&kheap_lock, &flags);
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
    if (n > (4UL << 20) - sizeof(struct hdr)) return NULL;
    struct hdr *h;

    u64 flags;
    spin_lock_irqsave(&kheap_lock, &flags);

    if (n + sizeof(struct hdr) > 4096) {
        int order = 0;
        size_t need = ALIGN_UP(n + sizeof(struct hdr), PAGE_SIZE);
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
        /* account the whole buddy block, exactly what kfree() subtracts */
        heap_used += (u64)PAGE_SIZE << order;
        spin_unlock_irqrestore(&kheap_lock, flags);
        return (u8 *)h + sizeof(struct hdr);
    }

    int b = bin_of(n + sizeof(struct hdr));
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
    heap_used += 1UL << (b + 4);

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

    u64 flags;
    spin_lock_irqsave(&kheap_lock, &flags);

    /* Magic is validated INSIDE the lock (TOCTOU fix, ). Checked
     * outside, two CPUs kfree()ing the same pointer could both read the
     * live magic before either poisoned it, and the block would be pushed
     * onto a freelist twice -- a duplicate-listed chunk that two later
     * allocations then alias.  Under the lock the second free sees the
     * poison written by the first. */
    if (h->magic != HEAP_MAGIC) {
/* kfree poisons magic to 0 on the way onto a freelist, so a
         * block that is freed, then freed again, reads 0 here: that is a
         * double free.  Any other value is a wild pointer or a clobbered
         * header.  Either way the heap cannot be trusted -- stop here, where
         * the fault is legible, rather than corrupting a freelist and dying
         * later in an unrelated allocation.  (Panic does not return and does
         * not need this lock, so holding it across the panic is harmless.) */
        if (h->magic == 0) panic("kfree: double free %p", p);
        panic("kfree: bad magic %p (wild pointer or corrupt header)", p);
    }

    if (h->bin_or_order & 0x80) {
        int order = h->bin_or_order & 0x7f;
        heap_used -= PAGE_SIZE << order;
        pmm_free_order(VIRT_TO_PHYS((uptr)h), order);
        spin_unlock_irqrestore(&kheap_lock, flags);
        return;
    }
    /* Before linking onto a freelist, require a sane bin and correct
     * chunk alignment.  A wild or interior pointer whose header happens to
     * read back HEAP_MAGIC would otherwise seed a free list with a bogus
     * address and surface much later as corruption in an unrelated alloc. */
    int b = h->bin_or_order;
    if (b >= NBINS) panic("kfree: bad block %p (bin %d out of range)", p, b);
    size_t chunk = 1UL << (b + 4);
    if ((uptr)h & (chunk - 1)) panic("kfree: bad block %p (bin %d misaligned)", p, b);

    *(void **)p = freelist[b];
    freelist[b] = p;
    heap_used -= chunk;
/* poison the magic so a second kfree of this block is caught
     * above as a double free.  The freelist link lives at p (8 bytes past
     * the header), so this does not disturb it; kmalloc() re-arms the magic
     * when the block is handed out again. */
    h->magic = 0;

    spin_unlock_irqrestore(&kheap_lock, flags);
}
