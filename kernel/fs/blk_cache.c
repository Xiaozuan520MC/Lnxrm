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

#include <fs/disk.h>
#include <console.h>
#include <mm/mm.h>
#include <sys/spinlock.h>
#include <cpu.h>   /* jiffies, HZ (tick door) */
#include <sys/sched.h> /* current                 */

#define CACHE_SHARDS 16
#define CACHE_PER_SHARD (CACHE_ENTRIES / CACHE_SHARDS)
LNXRM_STATIC_ASSERT(CACHE_ENTRIES % CACHE_SHARDS == 0,
                    "cache entries must divide evenly into shards");

struct cache_shard {
    spinlock_t lock;
    u64 lru_seq; /* bumped on every hit, fill and stage in this shard */
};

static struct cache_entry cache[CACHE_ENTRIES];
static struct cache_shard shards[CACHE_SHARDS];

static inline u32 shard_of(struct blkdev *dev, u64 lba)
{
    u64 d = (u64)(uptr)dev >> 4;
    return (u32)((lba ^ (lba >> 16) ^ d) & (CACHE_SHARDS - 1));
}

static inline int shard_base(u32 s)
{ return (int)s * CACHE_PER_SHARD; }

static struct blk_cache_stats stats;

static void bump(u64 *counter)
{ __sync_fetch_and_add(counter, 1); }

void blk_cache_stats_get(struct blk_cache_stats *out)
{
    if (out) *out = stats;
}

void blk_cache_stats_reset(void)
{ memset(&stats, 0, sizeof(stats)); }

static struct {
    struct blkdev *dev;
    u64 lba;
    int ops;
} io_fault;

void blk_inject_io(struct blkdev *dev, u64 lba, int ops)
{
    io_fault.dev = dev;
    io_fault.lba = lba;
    io_fault.ops = ops;
}

void blk_inject_io_off(void)
{
    io_fault.dev = NULL;
    io_fault.ops = 0;
}

static int io_fault_hit(struct blkdev *dev, u64 lba, u32 count, int op)
{
    if (!(io_fault.ops & op) || io_fault.dev != dev) return 0;
    if (!count) return 0;
    /* the armed LBA must fall inside [lba, lba + count) */
    return lba <= io_fault.lba && io_fault.lba - lba < count;
}

static void blk_enqueue_locked(struct blkdev *dev, struct blk_req *r)
{
    r->next = NULL;
    if (dev->req_tail) dev->req_tail->next = r;
    else dev->req_head = r;
    dev->req_tail = r;
}

static void blk_drain_locked(struct blkdev *dev)
{
    while (dev->req_head) {
        struct blk_req *r = dev->req_head;
        dev->req_head = r->next;
        if (!dev->req_head) dev->req_tail = NULL;
        int rc = r->is_write ? dev->write(dev, r->lba, r->count, r->buf)
                             : dev->read(dev, r->lba, r->count, r->buf);
        r->status = rc;
        r->state = BLK_REQ_DONE;
    }
}

int blk_io_read(struct blkdev *dev, u64 lba, u32 count, void *buf)
{
    if (!dev || !dev->read || !buf) return LNXRM_EFAIL;
    if (io_fault_hit(dev, lba, count, BLK_IO_READ)) return LNXRM_EIO;
    bump(&stats.dev_reads); /* only transfers that really reach a driver */
    __atomic_fetch_add(&dev->io_reads, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&dev->io_sectors, count, __ATOMIC_RELAXED);
    struct cpu_info *ci = this_cpu_data();
    if (ci) __atomic_fetch_add(&ci->blk_reads, 1, __ATOMIC_RELAXED);

    struct blk_req r = {.lba = lba,
                        .count = count,
                        .buf = buf,
                        .is_write = false,
                        .state = BLK_REQ_QUEUED,
                        .status = 0};
    u64 flags;
    spin_lock_irqsave(&dev->io_lock, &flags); /* phase 1: park on the queue */
    blk_enqueue_locked(dev, &r);
    spin_unlock_irqrestore(&dev->io_lock, flags);

    spin_lock_irqsave(&dev->io_lock, &flags); /* phase 2: drain it in order */
    blk_drain_locked(dev);
    spin_unlock_irqrestore(&dev->io_lock, flags);

    return r.status; /* queue empty under the lock => r.state == DONE */
}

int blk_io_write(struct blkdev *dev, u64 lba, u32 count, const void *buf)
{
    if (!dev || !dev->write || !buf) return LNXRM_EFAIL;
    if (io_fault_hit(dev, lba, count, BLK_IO_WRITE)) return LNXRM_EIO;
    bump(&stats.dev_writes);
    __atomic_fetch_add(&dev->io_writes, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&dev->io_sectors, count, __ATOMIC_RELAXED);
    struct cpu_info *ci = this_cpu_data();
    if (ci) __atomic_fetch_add(&ci->blk_writes, 1, __ATOMIC_RELAXED);

    struct blk_req r = {.lba = lba,
                        .count = count,
                        .buf = (void *)buf,
                        .is_write = true,
                        .state = BLK_REQ_QUEUED,
                        .status = 0};
    u64 flags;
    spin_lock_irqsave(&dev->io_lock, &flags);
    blk_enqueue_locked(dev, &r);
    spin_unlock_irqrestore(&dev->io_lock, flags);

    spin_lock_irqsave(&dev->io_lock, &flags);
    blk_drain_locked(dev);
    spin_unlock_irqrestore(&dev->io_lock, flags);

    return r.status;
}

#ifdef CONFIG_KTEST
static struct blk_req ktest_req;

struct blk_req *blk_queue_push_test(struct blkdev *dev, bool is_write, u64 lba, u32 count,
                                    void *buf)
{
    if (!dev || !buf) return NULL;
    if (is_write ? !dev->write : !dev->read) return NULL;
    for (struct blk_req *q = dev->req_head; q; q = q->next)
        if (q == &ktest_req) return NULL; /* still parked: not reusable yet */

    ktest_req.lba = lba;
    ktest_req.count = count;
    ktest_req.buf = buf;
    ktest_req.is_write = is_write;
    ktest_req.state = BLK_REQ_QUEUED;
    ktest_req.status = 0;
    u64 flags;
    spin_lock_irqsave(&dev->io_lock, &flags);
    blk_enqueue_locked(dev, &ktest_req);
    spin_unlock_irqrestore(&dev->io_lock, flags);
    return &ktest_req;
}
#endif

void blk_cache_init(void)
{
    for (int i = 0; i < CACHE_ENTRIES; i++) {
        cache[i].valid = false;
        cache[i].dirty = false;
        cache[i].busy = false;
        cache[i].dev = NULL;
        cache[i].lba = 0;
        cache[i].stamp = 0;
    }
    for (int s = 0; s < CACHE_SHARDS; s++) {
        shards[s].lock.locked = 0;
        shards[s].lock.pad = 0;
        shards[s].lru_seq = 0;
    }
    kprintf("[blk_cache] initialized %d entries in %d shards\n",
            CACHE_ENTRIES, CACHE_SHARDS);
}

static int cache_find_locked(struct cache_shard *sh, struct blkdev *dev, u64 lba)
{
    int base = shard_base((u32)(sh - shards));
    for (int i = base; i < base + CACHE_PER_SHARD; i++) {
        if (cache[i].valid && cache[i].dev == dev && cache[i].lba == lba) {
            cache[i].stamp = ++sh->lru_seq;
            return i;
        }
    }
    return LNXRM_EFAIL;
}

static int cache_find_victim_locked(struct cache_shard *sh)
{
    int base = shard_base((u32)(sh - shards));
    for (int i = base; i < base + CACHE_PER_SHARD; i++)
        if (!cache[i].valid && !cache[i].busy) return i;

    int victim = -1;
    for (int i = base; i < base + CACHE_PER_SHARD; i++) {
        if (cache[i].busy) continue;
        if (victim < 0 || cache[i].stamp < cache[victim].stamp) victim = i;
    }
    return victim;
}

static void cache_note_eviction(int idx)
{
    if (cache[idx].valid) bump(&stats.evictions);
}

#ifdef CONFIG_KTEST
static void (*io_probe)(void);
void blk_cache_set_io_probe(void (*fn)(void)) { io_probe = fn; }
bool blk_cache_lock_is_free(void)
{
    for (int s = 0; s < CACHE_SHARDS; s++)
        if (shards[s].lock.locked) return false;
    return true;
}
static inline void ktest_io_probe(void) { if (io_probe) io_probe(); }
#else
static inline void ktest_io_probe(void) {}
#endif

/* ---- the writeback job: one dirty sector moved with the lock released */
struct wb_job {
    int idx;
    struct blkdev *dev;
    u64 lba;
    u8 bounce[CACHE_SECTOR_SIZE];
};

static void wb_take_idx_locked(struct wb_job *j, int idx)
{
    j->idx = idx;
    j->dev = cache[idx].dev;
    j->lba = cache[idx].lba;
    memcpy(j->bounce, cache[idx].data, CACHE_SECTOR_SIZE);
    cache[idx].dirty = false; /* this job owns those bytes now */
    cache[idx].busy = true;   /* and the slot stays put until they land */
}

static bool wb_take_locked(struct cache_shard *sh, struct wb_job *j,
                           struct blkdev *dev, u64 tried)
{
    int base = shard_base((u32)(sh - shards));
    for (int i = base; i < base + CACHE_PER_SHARD; i++) {
        if (!cache[i].valid || !cache[i].dirty || cache[i].busy) continue;
        if (dev && cache[i].dev != dev) continue;
        if (tried & (1ULL << i)) continue;
        wb_take_idx_locked(j, i);
        return true;
    }
    return false;
}

/* Re-open the slot after the transfer.  Caller re-holds the shard lock. */
static void wb_finish_locked(struct wb_job *j, int rc)
{
    cache[j->idx].busy = false;
    if (rc != 0) cache[j->idx].dirty = true;
}

/* all helpers below assume one shard's lock is held */

static int cache_slot_take(struct cache_shard *sh, u64 flags, int *idx_out)
{
    int idx = cache_find_victim_locked(sh);
    if (idx < 0) {
        spin_unlock_irqrestore(&sh->lock, flags);
        return LNXRM_EFAIL;
    }

    if (cache[idx].valid && cache[idx].dirty) {
        struct wb_job j;
        wb_take_idx_locked(&j, idx); /* dirty was checked above: it hits */
        spin_unlock_irqrestore(&sh->lock, flags);
        ktest_io_probe(); /* this transfer runs lock-free too */
        bump(&stats.writebacks);
        int rc = blk_io_write(j.dev, j.lba, 1, j.bounce);
        spin_lock_irqsave(&sh->lock, &flags);
        wb_finish_locked(&j, rc);
        if (rc != 0) {
            spin_unlock_irqrestore(&sh->lock, flags);
            return rc;
        }
        idx = cache_find_victim_locked(sh);
        if (idx < 0) {
            spin_unlock_irqrestore(&sh->lock, flags);
            return LNXRM_EFAIL;
        }
    }

    cache_note_eviction(idx);
    *idx_out = idx;
    return 0;
}

static int cache_flush_locked(struct cache_shard *sh, u64 flags, struct blkdev *dev)
{
    int ret = 0;
    u64 tried = 0;
    for (;;) {
        struct wb_job j;
        if (!wb_take_locked(sh, &j, dev, tried)) break;
        int idx = j.idx;
        spin_unlock_irqrestore(&sh->lock, flags);
        ktest_io_probe(); /* prove the lock is really gone here */
        bump(&stats.writebacks);
        int rc = blk_io_write(j.dev, j.lba, 1, j.bounce);
        spin_lock_irqsave(&sh->lock, &flags);
        wb_finish_locked(&j, rc);
        if (rc != 0) {
            ret = rc;
            tried |= 1ULL << idx; /* dirty again: not ours to retry this pass */
        }
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    return ret;
}

int blk_cache_read(struct blkdev *dev, u64 lba, void *buf)
{
    if (!buf) return LNXRM_EFAIL;
    if (io_fault_hit(dev, lba, 1, BLK_IO_READ)) return LNXRM_EIO;

    struct cache_shard *sh = &shards[shard_of(dev, lba)];
    u64 flags;
    spin_lock_irqsave(&sh->lock, &flags);

    int idx = cache_find_locked(sh, dev, lba);

    if (idx >= 0) {
        /* Cache hit: cache_find_locked() has already stamped it as MRU */
        bump(&stats.hits);
        memcpy(buf, cache[idx].data, CACHE_SECTOR_SIZE);
        spin_unlock_irqrestore(&sh->lock, flags);
        return 0;
    }

    bump(&stats.misses);
    int slot;
    int rc = cache_slot_take(sh, flags, &slot);
    if (rc < 0) return rc; /* failure already dropped the lock */

    cache[slot].valid = false;
    cache[slot].dirty = false;
    cache[slot].busy = true;
    spin_unlock_irqrestore(&sh->lock, flags);

    /* the device runs with the shard lock NOT held */
    ktest_io_probe();
    int ret = blk_io_read(dev, lba, 1, cache[slot].data);

    spin_lock_irqsave(&sh->lock, &flags);
    if (ret != 0) {
        cache[slot].valid = false;
        cache[slot].dirty = false;
        cache[slot].dev = NULL;
        cache[slot].lba = 0;
        cache[slot].stamp = 0;
        cache[slot].busy = false;
        spin_unlock_irqrestore(&sh->lock, flags);
        return ret;
    }

    cache[slot].lba = lba;
    cache[slot].dev = dev;
    cache[slot].valid = true;
    cache[slot].dirty = false;
    cache[slot].stamp = ++sh->lru_seq; /* freshly filled == most recently used */
    cache[slot].busy = false;

    memcpy(buf, cache[slot].data, CACHE_SECTOR_SIZE);
    spin_unlock_irqrestore(&sh->lock, flags);
    return 0;
}

int blk_cache_write(struct blkdev *dev, u64 lba, const void *buf)
{
    if (!buf) return LNXRM_EFAIL;
    if (io_fault_hit(dev, lba, 1, BLK_IO_WRITE)) return LNXRM_EIO;

    struct cache_shard *sh = &shards[shard_of(dev, lba)];
    u64 flags;
    spin_lock_irqsave(&sh->lock, &flags);

    int idx = cache_find_locked(sh, dev, lba);

    if (idx < 0) {
        bump(&stats.misses);
        int slot;
        int rc = cache_slot_take(sh, flags, &slot);
        if (rc < 0) return rc;

        idx = slot;
        cache[idx].lba = lba;
        cache[idx].dev = dev;
        cache[idx].valid = true;
        cache[idx].stamp = ++sh->lru_seq;
    } else {
        bump(&stats.hits); /* staging over a resident sector: no device I/O */
    }

    memcpy(cache[idx].data, buf, CACHE_SECTOR_SIZE);
    cache[idx].dirty = true;
    spin_unlock_irqrestore(&sh->lock, flags);
    return 0;
}

int blk_cache_flush(struct blkdev *dev)
{
    int ret = 0;
    for (int s = 0; s < CACHE_SHARDS; s++) {
        u64 flags;
        spin_lock_irqsave(&shards[s].lock, &flags);
        int rc = cache_flush_locked(&shards[s], flags, dev);
        if (rc != 0) ret = rc;
    }
    return ret;
}

int blk_cache_sync_all(void)
{
    int ret = 0;
    for (int s = 0; s < CACHE_SHARDS; s++) {
        u64 flags;
        spin_lock_irqsave(&shards[s].lock, &flags);
        int rc = cache_flush_locked(&shards[s], flags, NULL);
        if (rc != 0) ret = rc;
    }
    return ret;
}

int blk_cache_sync_all_try(void)
{
    int ret = 0;
    for (int s = 0; s < CACHE_SHARDS; s++) {
        u64 flags;
        if (!spin_trylock_irqsave(&shards[s].lock, &flags)) {
            ret = LNXRM_EFAIL;
            continue;
        }
        int rc = cache_flush_locked(&shards[s], flags, NULL);
        if (rc != 0) ret = rc;
    }
    return ret;
}

#define BLK_SYNC_TICKS (HZ) /* one second */

static volatile u32 sync_armed;

void blk_cache_tick(void)
{
    static u64 last_sync;
    if (in_panic() || !current) return;
    if ((u64)(jiffies - last_sync) < BLK_SYNC_TICKS) return;
    last_sync = jiffies;
    __sync_lock_test_and_set(&sync_armed, 1); /* IRQ side: arm only, no I/O */
}

void blk_cache_kick(void)
{
    if (!__sync_lock_test_and_set(&sync_armed, 0)) return;
    if (in_panic()) return; /* panic has its own trylock door */
    blk_cache_sync_all_try();
}

int blk_cache_lookup(struct blkdev *dev, u64 lba)
{
    struct cache_shard *sh = &shards[shard_of(dev, lba)];
    int base = shard_base((u32)(sh - shards));
    u64 flags;
    int idx = -1;
    spin_lock_irqsave(&sh->lock, &flags);
    for (int i = base; i < base + CACHE_PER_SHARD; i++) {
        if (cache[i].valid && cache[i].dev == dev && cache[i].lba == lba) {
            idx = i;
            break;
        }
    }
    spin_unlock_irqrestore(&sh->lock, flags);
    return idx;
}

int blk_cache_purge(struct blkdev *dev)
{
    int ret = 0;
    for (int s = 0; s < CACHE_SHARDS; s++) {
        struct cache_shard *sh = &shards[s];
        u64 flags;
        u64 tried = 0; /* writebacks refused by this pass: same rule as flush */
        spin_lock_irqsave(&sh->lock, &flags);
        for (;;) {
            int idx = -1;
            for (int i = shard_base((u32)s); i < shard_base((u32)s) + CACHE_PER_SHARD; i++) {
                if (!cache[i].valid || (dev && cache[i].dev != dev)) continue;
                if (cache[i].busy) continue; /* an in-flight transfer owns it */
                if (tried & (1ULL << i)) continue;
                idx = i;
                break;
            }
            if (idx < 0) break;

            if (cache[idx].dirty) {
                struct wb_job j;
                wb_take_idx_locked(&j, idx);
                spin_unlock_irqrestore(&sh->lock, flags);
                ktest_io_probe(); /* the lock is gone for the transfer */
                bump(&stats.writebacks);
                int rc = blk_io_write(j.dev, j.lba, 1, j.bounce);
                spin_lock_irqsave(&sh->lock, &flags);
                wb_finish_locked(&j, rc);
                if (rc != 0) {
                    ret = rc;
                    tried |= 1ULL << idx;
                    continue;
                }
            }
            cache[idx].valid = false;
            cache[idx].dirty = false;
            cache[idx].dev = NULL;
            cache[idx].stamp = 0;
        }
        spin_unlock_irqrestore(&sh->lock, flags);
    }
    return ret;
}
