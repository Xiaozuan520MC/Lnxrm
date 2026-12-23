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
#include <sys/spinlock.h>
#include <sys/percpu.h>

#define NBINS KHEAP_NBINS /* 16,32,...,4096 */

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
    while (b < 63 && (1UL << b) < n) b++;
    return b - 4;
}

int kheap_bin_of(size_t n)
{
    return bin_of(n);
}

u64 kheap_used_bytes(void)
{ return __atomic_load_n(&heap_used, __ATOMIC_RELAXED); }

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
    if (freeable <= 1) return 0;

    for (u32 i = 0; i < npages && freeable > 1; i++) {
        u32 have = 0;
        for (void *p = freelist[b]; p; p = *(void **)p)
            if ((((u64)(uptr)p) & ~(u64)(PAGE_SIZE - 1)) == pages[i]) have++;
        if (have != per_page) continue; /* a live chunk shares this page */

        u8 **link = (u8 **)&freelist[b];
        while (*link) {
            u8 *c = *link;
            if ((((u64)(uptr)c) & ~(u64)(PAGE_SIZE - 1)) == pages[i])
                *link = *(u8 **)c;
            else
                link = (u8 **)c;
        }
        pmm_free(VIRT_TO_PHYS((uptr)pages[i]));
        freeable--;
        freed++;
    }
    return freed;
}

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
u64 kheap_cached_bytes(void)
{
    u64 n = 0, flags;
    spin_lock_irqsave(&kheap_lock, &flags);
    for (int b = 0; b < NBINS; b++)
        for (void *p = freelist[b]; p; p = *(void **)p) n += 1UL << (b + 4);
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
    if (n > (4UL << 20) - sizeof(struct hdr) - sizeof(u64)) return NULL;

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
            spin_unlock_irqrestore(&kheap_lock, flags);
            return NULL;
        }
        h = (struct hdr *)(PHYS_TO_VIRT(pa));
        h->bin_or_order = 0x80 | order;
        h->magic = HEAP_MAGIC;
        heap_tail_arm(h, (size_t)PAGE_SIZE << order);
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
    if (!freelist[b]) {
        spin_unlock_irqrestore(&kheap_lock, flags);
        return NULL;
    }
    void *p = freelist[b];
    freelist[b] = *(void **)p;
    h = (struct hdr *)((u8 *)p - sizeof(struct hdr));
    h->magic = HEAP_MAGIC;
    size_t chunk = 1UL << (b + 4);
    heap_tail_arm(h, chunk);
    memset(p, 0, chunk - sizeof(*h) - sizeof(u64));
    __atomic_fetch_add(&heap_used, chunk, __ATOMIC_RELAXED);

    spin_unlock_irqrestore(&kheap_lock, flags);
    return p;
}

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
