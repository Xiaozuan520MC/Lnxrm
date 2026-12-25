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

/* Swap v1: anonymous pages go to /swap.img, one frame per preallocated file
 * block.  An entry is exclusive by construction (mapcount 1, refcount 1), so
 * there is no swap cache and a slot has at most one PTE pointing at it. */
#include <mm/swapfile.h>
#include <mm/mm.h>
#include <mm/vma.h>
#include <mm/rmap.h>
#include <fs/ext2.h>
#include <fs/disk.h>
#include <sys/vfs.h>
#include <sys/sched.h>
#include <sys/spinlock.h>
#include <sys/wait.h> /* mutex: serialize swapon/swapoff */
#include <sys/kthread.h> /* kernel_mm_ptr */
#include <console.h>

#define SWAP_PATH "/swap.img"
#define SECTOR_SIZE 512ULL

enum { SWP_FREE = 0, SWP_PENDING, SWP_VALID, SWP_READING };

static struct {
    struct blkdev *dev;
    u32 pages;
    u32 sectors; /* sectors per page */
    u32 *lba;    /* slot -> first sector */
    u8 *state;
    u32 hint;
    u32 used;
    spinlock_t lock;
    bool ready;
    bool closing; /* swapoff in progress: no new swap-outs, retryable */
} sw = { .lock = SPINLOCK_INIT };

bool swap_enabled(void) { return sw.ready; }
u64 swap_total_pages(void) { return sw.ready ? sw.pages : 0; }
u64 swap_used_pages(void) { return __atomic_load_n(&sw.used, __ATOMIC_RELAXED); }

bool swap_pte_is_entry(u64 pte)
{
    /* Only the tag bit and the slot may be set: a stale/garbage leaf that
     * happens to carry bit 8 must not be mistaken for a swap entry. */
    return (pte & 0xfff) == SWP_PTE_BIT && (pte >> 52) == 0;
}

u32 swap_pte_slot(u64 pte) { return (u32)(pte >> SWP_SLOT_SHIFT); }

static u64 swap_entry(u32 slot) { return SWP_PTE_BIT | ((u64)slot << SWP_SLOT_SHIFT); }

static u32 slot_alloc(void)
{
    u64 fl;
    spin_lock_irqsave(&sw.lock, &fl);
    u32 got = SWP_MAX_SLOTS;
    for (u32 i = 0; i < sw.pages; i++) {
        u32 s = (sw.hint + i) % sw.pages;
        if (sw.state[s] == SWP_FREE) {
            sw.state[s] = SWP_PENDING;
            sw.used++;
            sw.hint = s + 1;
            got = s;
            break;
        }
    }
    spin_unlock_irqrestore(&sw.lock, fl);
    return got;
}

/* External release (page-table teardown): only a settled slot may return to
 * the pool.  An in-flight write keeps the slot unreachable so a teardown
 * racing the swapper cannot hand it to a second page. */
void swap_slot_free(u32 slot)
{
    if (!sw.ready || slot >= sw.pages) return;
    u64 fl;
    spin_lock_irqsave(&sw.lock, &fl);
    if (sw.state[slot] == SWP_VALID) {
        sw.state[slot] = SWP_FREE;
        if (sw.used) sw.used--;
    }
    spin_unlock_irqrestore(&sw.lock, fl);
}

/* Owner release: the swapper aborting an in-flight slot, or a reader done
 * with its pinned one.  Any non-free state goes back to the pool. */
void swap_slot_abort(u32 slot)
{
    if (!sw.ready || slot >= sw.pages) return;
    u64 fl;
    spin_lock_irqsave(&sw.lock, &fl);
    if (sw.state[slot] != SWP_FREE) {
        sw.state[slot] = SWP_FREE;
        if (sw.used) sw.used--;
    }
    spin_unlock_irqrestore(&sw.lock, fl);
}

void swap_pte_release(u64 pte)
{
    if (swap_pte_is_entry(pte)) swap_slot_free(swap_pte_slot(pte));
}

int swap_init(const char *path)
{
    if (sw.ready) return 0; /* already on: swapon(2) reports EBUSY above us */
    if (sw.closing) return -LNXRM_EBUSY;

    struct vnode vn;
    extern bool diag;
    long lrc = vfs_lookup(path, 0, 0, &vn, true);
    if (lrc < 0) {
        if (diag) kprintf("[swap] no %s (%ld)\n", path, lrc);
        return -LNXRM_ENOENT;
    }

    u32 pages = 0, *lba = NULL;
    u8 *state = NULL;
    bool ok = false;

    if (vn.type != V_REG || !vn.mnt_data || !vn.fs_data || vn.ops != &ext2_ops) {
        if (diag) kprintf("[swap] bad node type=%d ops=%p\n",
                          (int)vn.type, (void *)vn.ops);
        return -LNXRM_EINVAL;
    } else {
        struct ext2_mount *fs = vn.mnt_data;
        struct ext2_node *node = vn.fs_data;
        struct ext2_inode in;
        int irc = ext2_read_inode(fs, node->ino, &in);
        if (diag) kprintf("[swap] inode %u rc=%d size=%u\n", node->ino, irc, in.i_size);
        if (irc == 0 && in.i_size >= PAGE_SIZE) {
            pages = in.i_size / PAGE_SIZE;
            if (pages > SWP_MAX_SLOTS) pages = SWP_MAX_SLOTS;
            lba = kmalloc((size_t)pages * sizeof(u32));
            state = kmalloc(pages);
            if (lba && state) {
                ok = true;
                for (u32 i = 0; i < pages; i++) {
                    u32 pblk = 0;
                    int brc = ext2_bmap(fs, &in, i, &pblk);
                    if (brc < 0 || !pblk) {
                        if (diag) kprintf("[swap] bmap %u rc=%d pblk=%u\n", i, brc, pblk);
                        ok = false;
                        break;
                    }
                    lba[i] = pblk * fs->sectors_per_block;
                }
                if (ok) {
                    memset(state, 0, pages);
                    sw.dev = fs->dev;
                    sw.pages = pages;
                    sw.sectors = PAGE_SIZE / SECTOR_SIZE;
                    sw.lba = lba;
                    sw.state = state;
                    sw.used = 0;
                    sw.hint = 0;
                    sw.closing = false;
                    sw.ready = true;
                    if (diag)
                        kprintf("[swap] %s: %u pages (%u KiB)\n", path,
                                pages, pages * (PAGE_SIZE / 1024));
                }
            }
        }
    }
    if (vn.ops && vn.ops->close_node) vn.ops->close_node(vn.mnt_data, vn.fs_data);
    if (!ok) {
        if (lba) kfree(lba);
        if (state) kfree(state);
        return -LNXRM_EIO;
    }
    return 0;
}

/* swapon(2): the only way swap comes up.  One area at a time; a concurrent
 * swapoff (closing) or an already-enabled area answers EBUSY.  Serialized by
 * swap_ctl so two swapons cannot both pass the ready check. */
static struct mutex swap_ctl = MUTEX_INIT;

long sys_swapon(const char *path)
{
    mutex_lock(&swap_ctl);
    u64 fl;
    spin_lock_irqsave(&sw.lock, &fl);
    bool busy = sw.ready || sw.closing;
    spin_unlock_irqrestore(&sw.lock, fl);
    long r = busy ? -LNXRM_EBUSY : swap_init(path);
    mutex_unlock(&swap_ctl);
    return r;
}

/* swapoff(2): stop new swap-outs, then bring every referenced slot back.
 * The slot states are the progress: a swapped-back slot is FREE, so a retry
 * continues exactly where this call stopped and never reprocesses a slot.
 * PENDING/READING slots are skipped and re-scan later: their writers finish
 * outside sw.lock, so no one waits for disk I/O under the state lock.
 * Memory exhaustion keeps the area enabled and returns -LNXRM_ENOMEM. */
long sys_swapoff(void)
{
    mutex_lock(&swap_ctl);
    u64 fl;
    spin_lock_irqsave(&sw.lock, &fl);
    if (!sw.ready || sw.closing) {
        spin_unlock_irqrestore(&sw.lock, fl);
        mutex_unlock(&swap_ctl);
        return -LNXRM_EINVAL;
    }
    sw.closing = true;
    spin_unlock_irqrestore(&sw.lock, fl);

    long ret = 0;
    u32 idle = 0;
    while (swap_used_pages() != 0) {
        u32 before = swap_used_pages();
        for (int i = 0;; i++) {
            struct task *t = task_iter(&i);
            if (!t) break;
            if (!t->mm || t->mm == kernel_mm_ptr()) continue;
            if (swap_in_all(t, false) < 0) ret = -LNXRM_ENOMEM;
        }
        if (swap_used_pages() == 0) break;
        if (swap_used_pages() == before) {
            /* Nothing moved this pass: either memory is short (install
             * failed, -LNXRM_ENOMEM above) or the last writers are mid-flight.
             * Give them a moment; a few idle passes mean stuck memory. */
            if (++idle >= 8) {
                ret = -LNXRM_ENOMEM;
                break;
            }
            sys_nanosleep(2000000ULL, NULL); /* 2 ms */
        } else {
            idle = 0;
        }
    }

    spin_lock_irqsave(&sw.lock, &fl);
    if (sw.used == 0) {
        if (sw.lba) kfree(sw.lba);
        if (sw.state) kfree(sw.state);
        sw.lba = NULL;
        sw.state = NULL;
        sw.dev = NULL;
        sw.pages = 0;
        sw.hint = 0;
        sw.closing = false;
        sw.ready = false;
        ret = 0;
    } else {
        ret = -LNXRM_ENOMEM; /* area stays enabled; the next call continues */
    }
    spin_unlock_irqrestore(&sw.lock, fl);
    mutex_unlock(&swap_ctl);
    return ret;
}

/* The caller pins the frame (pmm_ref) before dropping the LRU lock, so a
 * concurrent munmap can drop the PTE reference without freeing it under us.
 * On success the frame is unmapped and its seed reference is released here;
 * the caller drops the pin. */
bool swap_out_page(u64 pa)
{
    if (!sw.ready || sw.closing) return false;

    struct page *p = pmm_page(pa);
    if (!p || p->mapcount != 1) return false;

    struct mm_struct *mm = NULL;
    u64 va = 0;
    if (!rmap_find_one(pa, &mm, &va) || !mm) return false;

    u32 slot = slot_alloc();
    if (slot >= SWP_MAX_SLOTS) {
        mm_put(mm); /* rmap_find_one took a reference */
        return false;
    }

    u64 fl;
    spin_lock_irqsave(&mm->pt_lock, &fl);
    u64 old = vmm_user_pte_raw(mm->pml4, va);
    if (!(old & PG_P) || (old & PTE_PA_MASK) != pa) {
        spin_unlock_irqrestore(&mm->pt_lock, fl);
        swap_slot_abort(slot);
        mm_put(mm);
        return false;
    }
    vmm_user_pte_store(mm->pml4, va, swap_entry(slot));
    spin_unlock_irqrestore(&mm->pt_lock, fl);

    if (!tlb_shootdown_mm_try(mm, va, PAGE_SIZE, 40000000ULL)) {
        /* The peer is IF=0 somewhere long enough that waiting would burn the
         * boot: put the mapping back, drop the slot, and let the LRU retry. */
        u32 held = mm->pt_lock.locked; /* sampled before we re-take it */
        u64 fl2;
        spin_lock_irqsave(&mm->pt_lock, &fl2);
        u64 now = vmm_user_pte_raw(mm->pml4, va);
        if (swap_pte_is_entry(now) && swap_pte_slot(now) == slot)
            vmm_user_pte_store(mm->pml4, va, old);
        spin_unlock_irqrestore(&mm->pt_lock, fl2);
        swap_slot_abort(slot);
        /* The restored PTE names the same frame the peer may still have
         * cached; flush once more so a stale swap entry cannot survive. */
        tlb_shootdown_mm_try(mm, va, PAGE_SIZE, 4000000ULL);
        extern bool diag;
        static u32 deferred;
        u32 dfr = __atomic_add_fetch(&deferred, 1, __ATOMIC_RELAXED);
        if (diag)
            kprintf("[swap] out deferred %u mm=%#lx pt=%#lx held=%u\n",
                    dfr, (unsigned long)mm, (unsigned long)&mm->pt_lock, held);
        mm_put(mm);
        return false;
    }

    if (blk_io_write(sw.dev, (u64)sw.lba[slot], sw.sectors,
                     (const void *)PHYS_TO_VIRT(pa))) {
        spin_lock_irqsave(&mm->pt_lock, &fl);
        u64 now = vmm_user_pte_raw(mm->pml4, va);
        if (swap_pte_is_entry(now) && swap_pte_slot(now) == slot)
            vmm_user_pte_store(mm->pml4, va, old);
        spin_unlock_irqrestore(&mm->pt_lock, fl);
        tlb_shootdown_mm_try(mm, va, PAGE_SIZE, 40000000ULL);
        swap_slot_abort(slot);
        mm_put(mm);
        return false;
    }

    __atomic_store_n(&sw.state[slot], SWP_VALID, __ATOMIC_RELEASE);
    if (mm->mem_pages) mm->mem_pages--;
    __atomic_store_n(&p->mapcount, 0, __ATOMIC_RELAXED);
    pmm_free(pa);

    extern bool diag;
    static u32 outs;
    u32 n = __atomic_add_fetch(&outs, 1, __ATOMIC_RELAXED);
    if (diag && !(n % 64))
        kprintf("[swap] out #%u used=%u/%u\n", n,
                (unsigned)swap_used_pages(), (unsigned)sw.pages);
    mm_put(mm);
    return true;
}

/* 1 = pinned for reading, 0 = slot already free, -1 = gave up waiting. */
static int slot_pin(u32 slot)
{
    for (u32 i = 0; i < 4000000; i++) {
        u64 fl;
        spin_lock_irqsave(&sw.lock, &fl);
        u8 st = sw.state[slot];
        if (st == SWP_VALID) {
            sw.state[slot] = SWP_READING;
            spin_unlock_irqrestore(&sw.lock, fl);
            return 1;
        }
        spin_unlock_irqrestore(&sw.lock, fl);
        if (st == SWP_FREE) return 0;
        __asm__ volatile("pause"); /* PENDING (write in flight) or READER */
    }
    return -1;
}

/* 1 = page installed or already present, 0 = nothing to do here,
 * -LNXRM_ENOMEM = the frame allocation failed (caller decides whether that is
 * worth an OOM kill: swapoff passes may_oom=false and retries instead). */
int swap_in_page(struct task *t, u64 va, bool may_oom)
{
    if (!sw.ready || !t || !t->mm) return 0;

    u64 pte;
    u64 fl;
    spin_lock_irqsave(&t->mm->pt_lock, &fl);
    pte = vmm_user_pte_raw(t->mm->pml4, va);
    spin_unlock_irqrestore(&t->mm->pt_lock, fl);
    if (!swap_pte_is_entry(pte)) return 0;
    u32 slot = swap_pte_slot(pte);
    if (slot >= sw.pages) return 0;

    int pin = slot_pin(slot);
    if (pin <= 0) {
        u64 rl;
        spin_lock_irqsave(&t->mm->pt_lock, &rl);
        bool back = (vmm_user_pte_raw(t->mm->pml4, va) & PG_P) != 0;
        spin_unlock_irqrestore(&t->mm->pt_lock, rl);
        return back ? 1 : 0;
    }

    u64 pa = pmm_alloc();
    if (!pa && mm_reclaim()) pa = pmm_alloc();
    if (!pa) {
        if (may_oom) oom_kill_largest();
        return -LNXRM_ENOMEM;
    }

    if (blk_io_read(sw.dev, (u64)sw.lba[slot], sw.sectors,
                    (void *)PHYS_TO_VIRT(pa))) {
        swap_slot_abort(slot);
        pmm_free(pa);
        return 0;
    }

    struct vma snap;
    if (!vma_snapshot(t, va, &snap)) {
        swap_slot_abort(slot);
        pmm_free(pa);
        u64 cl;
        spin_lock_irqsave(&t->mm->pt_lock, &cl);
        vmm_user_pte_store(t->mm->pml4, va, 0);
        spin_unlock_irqrestore(&t->mm->pt_lock, cl);
        return 0;
    }

    bool w = (snap.prot & LNXRM_PROT_WRITE) != 0;
    bool x = (snap.prot & LNXRM_PROT_EXEC) != 0;
    u64 fresh = pa | PG_P | PG_U | (w ? PG_W : 0) | (x ? 0 : PG_NX);

    u64 fl2;
    bool installed = false;
    spin_lock_irqsave(&t->mm->pt_lock, &fl2);
    if (vmm_user_pte_raw(t->mm->pml4, va) == pte) {
        installed = vmm_user_pte_store(t->mm->pml4, va, fresh) == 0;
    }
    spin_unlock_irqrestore(&t->mm->pt_lock, fl2);

    swap_slot_abort(slot);
    if (!installed) {
        pmm_free(pa);
        u64 rl2;
        spin_lock_irqsave(&t->mm->pt_lock, &rl2);
        bool back = (vmm_user_pte_raw(t->mm->pml4, va) & PG_P) != 0;
        spin_unlock_irqrestore(&t->mm->pt_lock, rl2);
        return back ? 1 : 0;
    }

    t->mm->mem_pages++;
    if (t->mm->mem_pages > t->mm->mem_peak) t->mm->mem_peak = t->mm->mem_pages;
    t->mm->maj_flt++;
    struct page *mp = pmm_page(pa);
    if (mp) {
        mp->mapping = &t->mm->anon_vma;
        mp->index = (va - snap.start) >> 12;
    }
    lru_add(pa, true);
    vma_rmap_add(t->mm, va, pa);
    if (snap.file) vfs_close_file(snap.file);
    return 1;
}

/* fork shares the address space copy-on-write: a swap entry has no frame to
 * share, so bring it back before the copy walk starts.  Implemented in
 * vmm.c, which owns the page-table walk. */

#ifdef CONFIG_KTEST
/* KTEST root is the seeded FAT volume: there is no /swap.img, so the tests
 * bind a RAM device instead and exercise encoding and slot bookkeeping. */
static struct blkdev sw_ram_dev;
static u64 sw_ram_frames[64];
static u32 sw_ram_pages;

static int sw_ram_read(struct blkdev *d, u64 lba, u32 count, void *buf)
{
    (void)d;
    u32 slot = (u32)(lba / (PAGE_SIZE / SECTOR_SIZE));
    if (count != PAGE_SIZE / SECTOR_SIZE || slot >= sw_ram_pages) return LNXRM_EIO;
    memcpy(buf, (void *)PHYS_TO_VIRT(sw_ram_frames[slot]), PAGE_SIZE);
    return 0;
}

static int sw_ram_write(struct blkdev *d, u64 lba, u32 count, const void *buf)
{
    (void)d;
    u32 slot = (u32)(lba / (PAGE_SIZE / SECTOR_SIZE));
    if (count != PAGE_SIZE / SECTOR_SIZE || slot >= sw_ram_pages) return LNXRM_EIO;
    memcpy((void *)PHYS_TO_VIRT(sw_ram_frames[slot]), buf, PAGE_SIZE);
    return 0;
}

bool swap_test_bind(u32 pages)
{
    if (!pages || pages > 64 || sw.ready) return false;
    u32 *lba = kmalloc((size_t)pages * sizeof(u32));
    u8 *state = kmalloc(pages);
    if (!lba || !state) {
        if (lba) kfree(lba);
        if (state) kfree(state);
        return false;
    }
    u32 got = 0;
    for (; got < pages; got++) {
        u64 pa = pmm_alloc();
        if (!pa) break;
        memset((void *)PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
        sw_ram_frames[got] = pa;
        lba[got] = got * (PAGE_SIZE / SECTOR_SIZE);
    }
    if (got != pages) {
        for (u32 i = 0; i < got; i++) pmm_free(sw_ram_frames[i]);
        kfree(lba);
        kfree(state);
        return false;
    }

    memset(&sw_ram_dev, 0, sizeof(sw_ram_dev));
    sw_ram_dev.name = "swapram";
    sw_ram_dev.sector_size = SECTOR_SIZE;
    sw_ram_dev.num_sectors = (u64)pages * (PAGE_SIZE / SECTOR_SIZE);
    sw_ram_dev.read = sw_ram_read;
    sw_ram_dev.write = sw_ram_write;

    memset(state, 0, pages);
    sw_ram_pages = pages;
    sw.dev = &sw_ram_dev;
    sw.pages = pages;
    sw.sectors = PAGE_SIZE / SECTOR_SIZE;
    sw.lba = lba;
    sw.state = state;
    sw.used = 0;
    sw.hint = 0;
    sw.closing = false;
    sw.ready = true;
    return true;
}

void swap_test_unbind(void)
{
    if (!sw.ready || sw.dev != &sw_ram_dev) return;
    for (u32 i = 0; i < sw_ram_pages; i++) pmm_free(sw_ram_frames[i]);
    if (sw.lba) kfree(sw.lba);
    if (sw.state) kfree(sw.state);
    sw.lba = NULL;
    sw.state = NULL;
    sw.dev = NULL;
    sw.pages = 0;
    sw.used = 0;
    sw.ready = false;
}

u32 swap_test_slot_alloc(void) { return slot_alloc(); }

void swap_test_slot_mark_valid(u32 slot)
{
    if (slot < sw.pages)
        __atomic_store_n(&sw.state[slot], SWP_VALID, __ATOMIC_RELEASE);
}

void swap_test_reset(void)
{
    if (sw.dev == &sw_ram_dev) {
        swap_test_unbind();
        return;
    }
    if (sw.lba) kfree(sw.lba);
    if (sw.state) kfree(sw.state);
    sw.lba = NULL;
    sw.state = NULL;
    sw.dev = NULL;
    sw.pages = 0;
    sw.used = 0;
    sw.ready = false;
}
#endif
