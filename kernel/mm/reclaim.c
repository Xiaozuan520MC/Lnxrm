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
#include <mm/filepage.h>
#include <mm/pagecache.h>
#include <mm/rmap.h>
#include <mm/swap.h>
#include <sys/spinlock.h>
#include <sys/kthread.h>
#include <sys/sched.h>
#include <sys/percpu.h>
#include <console.h>

#define LRU_FILE 0
#define LRU_ANON 1
#define NR_LRU_LISTS 2

static u32 lru_head[NR_LRU_LISTS] = { PAGE_LRU_NONE, PAGE_LRU_NONE };
static u32 lru_tail[NR_LRU_LISTS] = { PAGE_LRU_NONE, PAGE_LRU_NONE };
static u32 lru_nr[NR_LRU_LISTS];
static spinlock_t lru_lock = SPINLOCK_INIT;

static struct page *lru_meta(u32 idx)
{
    if (idx == PAGE_LRU_NONE) return NULL;
    return pmm_page((u64)idx << 12);
}

/* Caller holds lru_lock. */
static void lru_unlink_locked(struct page *p)
{
    int l = (p->flags & PG_anon) ? LRU_ANON : LRU_FILE;
    struct page *prev = lru_meta(p->lru_prev);
    struct page *next = lru_meta(p->lru_next);

    if (prev) prev->lru_next = p->lru_next;
    else lru_head[l] = p->lru_next;
    if (next) next->lru_prev = p->lru_prev;
    else lru_tail[l] = p->lru_prev;

    p->lru_prev = PAGE_LRU_NONE;
    p->lru_next = PAGE_LRU_NONE;
    p->flags &= ~(PG_lru | PG_anon);
    if (lru_nr[l]) lru_nr[l]--;
}

void lru_add(u64 pa, bool anon)
{
    struct page *p = pmm_page(pa);
    if (!p) return;
    u64 flags;
    spin_lock_irqsave(&lru_lock, &flags);
    if (!(p->flags & PG_lru)) {
        int l = anon ? LRU_ANON : LRU_FILE;
        u32 idx = (u32)(pa >> 12);
        p->flags |= PG_lru | PG_referenced | (anon ? PG_anon : 0u);
        p->lru_prev = lru_tail[l];
        p->lru_next = PAGE_LRU_NONE;
        struct page *tail = lru_meta(lru_tail[l]);
        if (tail) tail->lru_next = idx;
        else lru_head[l] = idx;
        lru_tail[l] = idx;
        lru_nr[l]++;
    }
    spin_unlock_irqrestore(&lru_lock, flags);
}

void lru_del(u64 pa)
{
    struct page *p = pmm_page(pa);
    if (!p) return;
    u64 flags;
    spin_lock_irqsave(&lru_lock, &flags);
    if (p->flags & PG_lru) lru_unlink_locked(p);
    spin_unlock_irqrestore(&lru_lock, flags);
}

u32 lru_file_pages(void)
{ return __atomic_load_n(&lru_nr[LRU_FILE], __ATOMIC_RELAXED); }

u32 lru_anon_pages(void)
{ return __atomic_load_n(&lru_nr[LRU_ANON], __ATOMIC_RELAXED); }

static void lru_rotate_locked(u32 idx, struct page *p)
{
    int l = (p->flags & PG_anon) ? LRU_ANON : LRU_FILE;
    if (lru_tail[l] == idx) return;
    lru_unlink_locked(p);
    p->flags |= PG_lru | (l == LRU_ANON ? PG_anon : 0u);
    p->lru_prev = lru_tail[l];
    p->lru_next = PAGE_LRU_NONE;
    struct page *tail = lru_meta(lru_tail[l]);
    if (tail) tail->lru_next = idx;
    else lru_head[l] = idx;
    lru_tail[l] = idx;
    lru_nr[l]++;
}

static bool reclaim_can_unmap(void)
{
    u64 fl;
    __asm__ volatile("pushfq; pop %0" : "=r"(fl));
    return (fl & 0x200) != 0;
}

/* Anonymous frames carry no cache reference: one owner plus one PTE.  The
 * pin below keeps the frame alive while the LRU lock is dropped. */
static u32 lru_reclaim_anon(u32 nr)
{
    if (!swap_enabled()) return 0;
    static u32 scan, skipped, failed, taken;
    u32 freed = 0;
    for (u32 guard = 0; freed < nr && guard < nr * 4 + 16; guard++) {
        u64 flags;
        spin_lock_irqsave(&lru_lock, &flags);
        u32 idx = lru_head[LRU_ANON];
        if (idx == PAGE_LRU_NONE) {
            spin_unlock_irqrestore(&lru_lock, flags);
            break;
        }
        u64 pa = (u64)idx << 12;
        struct page *p = pmm_page(pa);
        /* v1 has no second chance on the anonymous list: under a burst the
         * referenced sweep alone can take longer than the free frames last. */
        if (p->flags & PG_deferred) {
            p->flags &= ~PG_deferred;
            skipped++;
            lru_rotate_locked(idx, p);
            spin_unlock_irqrestore(&lru_lock, flags);
            continue;
        }
        u16 rc = __atomic_load_n(&p->refcount, __ATOMIC_RELAXED);
        u16 mc = __atomic_load_n(&p->mapcount, __ATOMIC_RELAXED);
        scan++;
        if ((p->flags & PG_writeback) || rc != 1 || mc != 1) {
            skipped++;
            lru_rotate_locked(idx, p);
            spin_unlock_irqrestore(&lru_lock, flags);
            continue;
        }
        lru_unlink_locked(p);
        pmm_ref(pa);
        spin_unlock_irqrestore(&lru_lock, flags);

        if (swap_out_page(pa)) {
            taken++;
            pmm_free(pa); /* drop the pin; the swapper released the seed */
            freed++;
        } else {
            failed++;
            p->flags |= PG_deferred; /* one full scan of backoff */
            if (pmm_page(pa)->mapcount) lru_add(pa, true);
            pmm_free(pa);
        }
    }
    extern bool diag;
    if (diag && !(scan % 256))
        kprintf("[swap] scan=%u skip=%u fail=%u ok=%u head=%u/%p nr=%u\n",
                (unsigned)scan, (unsigned)skipped, (unsigned)failed,
                (unsigned)taken, (unsigned)lru_head[LRU_ANON],
                (void *)&lru_head[LRU_ANON], (unsigned)lru_nr[LRU_ANON]);
    return freed;
}

u32 lru_reclaim(u32 nr)
{
    bool can_unmap = reclaim_can_unmap();
    u32 freed = 0;
    for (u32 guard = 0; freed < nr && guard < nr * 4 + 16; guard++) {
        u64 flags;
        spin_lock_irqsave(&lru_lock, &flags);
        u32 idx = lru_head[LRU_FILE];
        if (idx == PAGE_LRU_NONE) {
            spin_unlock_irqrestore(&lru_lock, flags);
            break;
        }
        u64 pa = (u64)idx << 12;
        struct page *p = pmm_page(pa);
        if (p->flags & PG_referenced) {
            p->flags &= ~PG_referenced;
            lru_rotate_locked(idx, p);
            spin_unlock_irqrestore(&lru_lock, flags);
            continue;
        }
        /* Only the cache's own reference and one per PTE are allowed. */
        u16 rc = __atomic_load_n(&p->refcount, __ATOMIC_RELAXED);
        u16 mc = __atomic_load_n(&p->mapcount, __ATOMIC_RELAXED);
        if ((p->flags & (PG_dirty | PG_writeback)) || rc != (u16)(1 + mc) ||
            (mc && !can_unmap)) {
            lru_rotate_locked(idx, p);
            spin_unlock_irqrestore(&lru_lock, flags);
            continue;
        }
        lru_unlink_locked(p);
        spin_unlock_irqrestore(&lru_lock, flags);

        u32 freed_one = 0;
        if (!mc) {
            freed_one = pagecache_evict(pa);
        } else {
            if (rmap_unmap_page(pa) == mc) freed_one = pagecache_evict(pa);
        }
        if (!freed_one) lru_add(pa, false); /* not ours to take: keep it queued */
        freed += freed_one;
    }
    if (freed < nr && can_unmap) freed += lru_reclaim_anon(nr - freed);
    return freed;
}

/* Pages this scan could take right now: clean, unreferenced, PTE-only. */
u64 lru_file_discardable(void)
{
    u64 n = 0;
    u64 flags;
    spin_lock_irqsave(&lru_lock, &flags);
    for (u32 idx = lru_head[LRU_FILE]; idx != PAGE_LRU_NONE; ) {
        struct page *p = pmm_page((u64)idx << 12);
        if (!p) break;
        u16 rc = __atomic_load_n(&p->refcount, __ATOMIC_RELAXED);
        u16 mc = __atomic_load_n(&p->mapcount, __ATOMIC_RELAXED);
        if (!(p->flags & (PG_dirty | PG_writeback)) && rc == (u16)(1 + mc)) n++;
        idx = p->lru_next;
    }
    spin_unlock_irqrestore(&lru_lock, flags);
    return n;
}

/* ---- watermarks */
static u64 wm[3];
static bool wm_ready;

void mm_watermarks_init(void)
{
    if (__atomic_load_n(&wm_ready, __ATOMIC_ACQUIRE)) return;
    u64 managed = pmm_total_bytes() / PAGE_SIZE;
    u64 min = managed / 64;
    if (min < 64) min = 64;
    wm[0] = min;
    wm[1] = min + min / 4;
    wm[2] = wm[1] + wm[1] / 2;
    __atomic_store_n(&wm_ready, true, __ATOMIC_RELEASE);
}

u64 mm_watermark(int which)
{
    mm_watermarks_init();
    if (which < 0) which = 0;
    if (which > 2) which = 2;
    return wm[which];
}

u64 mm_free_pages(void)
{ return pmm_free_bytes() / PAGE_SIZE; }

u64 mm_available_pages(void)
{ return mm_free_pages() + lru_file_discardable(); }

bool mm_pressure_low(void)
{ return mm_free_pages() < mm_watermark(1); }

/* ---- the fault path's reclaim */
u32 mm_reclaim(void)
{
    u32 n = kheap_trim();
    n += pmm_drain_stash();
    n += filepage_reclaim();
    return n;
}

/* ---- direct reclaim */
static bool in_reclaim[MAX_CPUS];

u32 reclaim_pages(u32 nr)
{
    struct cpu_info *ci = this_cpu_data();
    u32 id = ci ? ci->id : 0;
    if (id >= MAX_CPUS || in_reclaim[id]) return 0;
    in_reclaim[id] = true;

    u32 got = kheap_trim();
    got += pmm_drain_stash();
    if (got < nr) got += lru_reclaim(nr - got);

    in_reclaim[id] = false;
    return got;
}

static bool reclaim_ready;

bool mm_reclaim_active(void)
{ return reclaim_ready; }

/* ---- kswapd */
static struct kthread *kswapd_thread;

static void kswapd_fn(void *arg)
{
    (void)arg;
    swap_init(); /* task context: ext2 I/O may park on a mutex */
    for (;;) {
        if (kthread_should_stop()) break;
        /* Start well above the high watermark: a burst of faults can eat
         * several MiB before this thread next runs, and only then is there
         * time to move pages out. */
        u64 start = mm_watermark(2) * 8;
        if (mm_free_pages() >= start) {
            sys_nanosleep(10000000ULL, NULL); /* 10 ms */
            continue;
        }
        u32 rounds = 128;
        while (rounds-- && mm_free_pages() < start) {
            /* Give the anonymous list its own budget: the file cache alone
             * can satisfy a whole scan and the swapper would never run.
             * A large batch matters: the first pass only clears the
             * referenced bits and a burst of faults can overtake a slow
             * walk. */
            u32 got = lru_reclaim_anon(2048);
            got += lru_reclaim(384);
            if (!got) got = reclaim_pages(64);
            if (!got) break; /* nothing left: let the OOM path speak */
        }
    }
}

/* ---- flusher */
static struct kthread *flusher_thread;

static void flusher_fn(void *arg)
{
    (void)arg;
    for (;;) {
        if (kthread_should_stop()) break;
        sys_nanosleep(1000000000ULL, NULL); /* 1 s */
        if (mm_free_pages() < mm_watermark(2)) reclaim_pages(64);
    }
}

/* Started from the BSP idle loop (needs a real task): idempotent, BSP only. */
void reclaim_threads_start(void)
{
    static bool started;
    if (started) return;
    struct cpu_info *ci = this_cpu_data();
    if (!ci || ci->id != 0 || !ci->bsp) return;
    started = true;
    mm_watermarks_init();
    reclaim_ready = true;
    kswapd_thread = kthread_run(kswapd_fn, NULL, "kswapd");
    flusher_thread = kthread_run(flusher_fn, NULL, "flush");
    if (!kswapd_thread || !flusher_thread)
        kprintf("[mm] reclaim threads failed (kswapd=%p flush=%p)\n",
                (void *)kswapd_thread, (void *)flusher_thread);
}
