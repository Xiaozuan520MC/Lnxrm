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

/* FAT32 driver core: cached FAT table access, mount and the locked fs_ops
 * table.  Scanning: fat32_dir.c; file data: fat32_file.c; namespace:
 * fat32_meta.c; shared types: fat32.h. */
#include <fs/fat32.h>
#include <sys/sched.h> /* current->cred: the mounting task owns the volume */

void *fat_priv; /* active mount or NULL */

/* Serialises cluster allocation, directory scans and FAT updates across CPUs
 * (otherwise two CPUs cross-link the same free cluster).  Lock order: fat ->
 * cache -> driver; a sleepable mutex (see fat32.h). */
struct mutex fat_fs_lock = MUTEX_INIT;

/* Corruption reporting is rate limited: a hostile image can trip it on every
 * operation, and an unbounded console flood is its own denial of service.
 * Read callbacks do not hold fat_fs_lock, so the counter is stepped
 * atomically -- two racing reports must not both read the same value and
 * write it back as one. */
#define FAT_WARN_LIMIT 16

static bool fat_warn_allowed(struct fat_mount *m)
{
    u32 n = __sync_fetch_and_add(&m->fat_warns, 1);
    return n < FAT_WARN_LIMIT;
}

static const char *fat_warn_tail(struct fat_mount *m)
{ return m->fat_warns == FAT_WARN_LIMIT ? "; further FAT warnings suppressed" : ""; }

static void fat_warn_entry(struct fat_mount *m, u32 clus, u32 val)
{
    if (!fat_warn_allowed(m)) return;
    kprintf("[fat32] corrupt FAT entry: cluster %u -> 0x%08x%s\n", clus, val, fat_warn_tail(m));
}

static void fat_warn_loop(struct fat_mount *m, u32 clus)
{
    if (!fat_warn_allowed(m)) return;
    kprintf("[fat32] chain loop: cluster %u points at itself (cyclic FAT?)%s\n", clus,
            fat_warn_tail(m));
}

static void fat_warn_start(struct fat_mount *m, u32 first)
{
    if (!fat_warn_allowed(m)) return;
    kprintf("[fat32] chain starts at cluster %u, not a cluster of this volume%s\n", first,
            fat_warn_tail(m));
}

static void fat_warn_steps(struct fat_mount *m, u32 clus, u32 budget)
{
    if (!fat_warn_allowed(m)) return;
    kprintf("[fat32] chain walk hit its %u step budget at cluster %u "
            "(cyclic or hostile FAT?)%s\n",
            budget, clus, fat_warn_tail(m));
}

/* Rate-limited I/O failure report, so every layer can say *which* transfer
 * died. */
void fat_warn_io(struct fat_mount *m, const char *op, u64 lba)
{
    if (!fat_warn_allowed(m)) return;
    kprintf("[fat32] I/O error %s LBA %llu%s\n", op, lba, fat_warn_tail(m));
}

/* --- paged FAT access --------------------------------------------------- */
/* One frame holds 1024 entries and every FAT offset divides evenly into a
 * frame: frame lookup + in-frame offset, computed nowhere else. */
u32 fat_entry_get(struct fat_mount *m, u32 clus)
{
    u64 off = (u64)clus * 4;
    return *(u32 *)(fat_page_at(m, off) + (off & (PAGE_SIZE - 1)));
}

void fat_entry_put_raw(struct fat_mount *m, u32 clus, u32 val)
{
    u64 off = (u64)clus * 4;
    *(u32 *)(fat_page_at(m, off) + (off & (PAGE_SIZE - 1))) = val;
}

void *fat_sector_ptr(struct fat_mount *m, u64 off)
{
    /* `off` is sector-aligned and bytes_per_sector | PAGE_SIZE, so the sector
     * lies wholly inside the frame the offset starts in. */
    return fat_page_at(m, off) + (off & (PAGE_SIZE - 1));
}

void fat_pages_free(struct fat_mount *m)
{
    if (!m->fat_pages) return;
    for (u32 i = 0; i < m->fat_npages; i++)
        if (m->fat_pages[i]) pmm_free(VIRT_TO_PHYS(m->fat_pages[i]));
    kfree(m->fat_pages);
    m->fat_pages = NULL;
    m->fat_npages = 0;
}

/* Follow the chain out of `clus`.  Only two kinds of entry are legal in a
 * FAT: one that names a cluster of this volume, or an end-of-chain marker.
 * A free entry (0), cluster 1, the reserved range 0x0FFFFFF0-7 and any
 * cluster number past the end of the volume are all corruption, and are
 * reported instead of followed -- returning an out-of-volume number would
 * otherwise turn a forged FAT into a read past the end of the disk. */
u32 fat_next_cluster(struct fat_mount *m, u32 clus)
{
    if (clus < 2 || clus >= m->max_cluster) return FAT_EOC;
    u32 val = fat_entry_get(m, clus) & 0x0FFFFFFF;
    if (cluster_is_eoc(val)) return val;
    if (val >= 2 && val < m->max_cluster) return val;
    fat_warn_entry(m, clus, val);
    return FAT_EOC;
}

/* Longest walk this volume can legally need, capped by FAT_CHAIN_MAX_STEPS. */
static u32 fat_chain_limit(struct fat_mount *m)
{
    return fat_chain_cap(m);
}

void fat_chain_start(struct fat_chain *ch, struct fat_mount *m, u32 first)
{
    ch->m = m;
    ch->steps = fat_chain_limit(m);
    ch->clus = FAT_EOC;
    if (!first) return; /* empty file or directory: no chain at all */
    if (first < 2 || first >= m->max_cluster) {
        fat_warn_start(m, first);
        return;
    }
    ch->clus = first;
}

bool fat_chain_more(struct fat_chain *ch)
{
    if (ch->clus < 2 || cluster_is_eoc(ch->clus)) return false;
    if (!ch->steps) {
        fat_warn_steps(ch->m, ch->clus, fat_chain_limit(ch->m));
        return false;
    }
    return true;
}

void fat_chain_advance(struct fat_chain *ch)
{
    if (ch->steps) ch->steps--;
    u32 prev = ch->clus;
    if (ch->clus >= 2 && !cluster_is_eoc(ch->clus))
        ch->clus = fat_next_cluster(ch->m, ch->clus);
    /* A cell that points back at its own cluster can never end: the walk
     * replays that cluster forever while a file's byte count keeps the
     * loop looking legitimate.  Cut the chain here and say so instead --
     * the fat_chain budget only catches longer cycles. */
    if (ch->clus == prev && !cluster_is_eoc(ch->clus)) {
        fat_warn_loop(ch->m, prev);
        ch->clus = FAT_EOC;
    }
}

int fat_free_chain(struct fat_mount *m, u32 first)
{
    struct fat_chain ch;
    for (fat_chain_start(&ch, m, first); fat_chain_more(&ch);) {
        u32 clus = ch.clus;
        fat_chain_advance(&ch); /* next cluster must be read before this one is freed */
        if (fat_set_entry(m, clus, 0))
            return LNXRM_EIO; /* already reported; clusters leak, none cross-link */
    }
    return 0;
}

int fat_set_entry(struct fat_mount *m, u32 clus, u32 val)
{
    if (clus >= m->max_cluster) return LNXRM_EINVAL;
    u32 old = fat_entry_get(m, clus);
    fat_entry_put_raw(m, clus, (old & 0xF0000000) | (val & 0x0FFFFFFF));
    /* write back the touched sector.: the result matters a silently
     * lost FAT update is how two files end up owning the same cluster after
     * the next remount, so the caller is told and the transfer is reported.
     * The in-memory entry stays updated either way: it is what stops the next
     * allocation scan from handing this cluster out again in the meantime. */
    u64 off = clus * 4;
    u64 lba = m->reserved_sectors + off / m->bytes_per_sector;
    void *sec = fat_sector_ptr(m, off & ~(u64)(m->bytes_per_sector - 1));
    /* Through the journal: with a transaction open the after-image is only
     * buffered (the commit record has to reach the log first, or a crash
     * here would leave the FAT updated with no record to finish from), and
     * with none open it is written direct -- mirroring into FAT#2, since
     * fsck.fat compares both tables and "FATs differ" alone makes it exit
     * nonzero.  The in-memory entry stays updated either way: it is what
     * stops the next allocation scan from handing this cluster out again in
     * the meantime. */
    int wrc = fat_journal_add(m, lba, sec);
    if (wrc) {
        fat_warn_io(m, "write FAT", lba);
        return wrc;
    }
    /* Track the FSInfo free-cluster summary across claim/release.  mkfs
     * seeds it and fsck.fat verifies it ("Free cluster summary wrong" is an
     * error), so never touching it turns any allocating session into a
     * failing smoke gate too.  0xFFFFFFFF means "unknown" per spec, and an
     * FSInfo sector with bad signatures is not ours to patch.  The read
     * consults the open transaction first: several fat_set_entry() calls in
     * one operation each nudge the count, and until the commit lands none of
     * their edits are on the disk this sector would otherwise be read from. */
    u32 oldv = old & 0x0FFFFFFF, newv = val & 0x0FFFFFFF;
    if ((oldv == 0) != (newv == 0) && m->reserved_sectors > 1) {
        u8 info[512];
        bool have = fat_journal_read(m, 1, info);
        if (!have) have = blk_io_read(m->dev, 1, 1, info) == 0;
        if (have && *(u32 *)info == 0x41615252 && *(u32 *)&info[484] == 0x61417272) {
            u32 *fc = (u32 *)&info[488];
            if (*fc != 0xFFFFFFFF) {
                *fc = (oldv == 0) ? (*fc ? *fc - 1 : 0) : *fc + 1;
                if (fat_journal_add(m, 1, info))
                    fat_warn_io(m, "write FSInfo", 1);
            }
        }
    }
    return 0;
}

u32 fat_find_free_cluster(struct fat_mount *m)
{
    for (u32 i = 2; i < m->max_cluster; i++)
        if ((fat_entry_get(m, i) & 0x0FFFFFFF) == 0) return i;
    return 0;
}

/* --- read side: no FS lock ----------------------------
 * The callbacks below never take fat_fs_lock.  What a read touches is
 * per-descriptor (a resolve copy), per-call (scan buffers) or immutable
 * after mount (the resident FAT image, the BPB geometry), so there is no
 * shared RAM state for the lock to protect; the one shared thing -- an open
 * journal transaction -- is consulted through fat_journal_read()'s seqlock.
 * Device I/O therefore runs with the FS lock FREE: a slow disk or a long
 * mutation stalls other mutations, never a lookup/read/stat/readdir.
 *
 * The mutations below keep FAT_ENTER across their whole read-modify-write
 * sequence -- two creates interleaved mid-sequence would cross-link
 * clusters.  The cache layer underneath already runs its own transfers with
 * cache_lock released. */
static u64 fat_freespace_impl(void *mnt)
{
    struct fat_mount *m = mnt;
    u64 free_clusters = 0;
    for (u32 i = 2; i < m->max_cluster; i++)
        if ((fat_entry_get(m, i) & 0x0FFFFFFF) == 0) free_clusters++;
    return free_clusters * m->cluster_size;
}

/* --- fs_ops wrappers --- */
static int fat_lookup(void *mnt, const char *path, struct vnode *out)
{
    return fat_lookup_impl(mnt, path, out);
}

static int fat_read(void *mnt, void *node, u64 off, void *ubuf, size_t n)
{
    return fat_read_impl(mnt, node, off, ubuf, n);
}

static int fat_getdent(void *mnt, void *dirnode, u64 *cookie, struct dirent_out *d)
{
    return fat32_getdent_impl(mnt, dirnode, cookie, d);
}

/* --- mutation transactions ---------------------------------------------
 * Directory and data sectors go through the write-back cache, and *nothing*
 * flushes it outside mount time: there is no sync syscall and no
 * shutdown path, and eviction only helps if the LRU ever picks the slot -- a
 * root-dir sector is re-hit by every path lookup, so it essentially never
 * does.  Each mutating operation is therefore one journal transaction.
 * fat_journal_begin() opens it, the impl's
 * metadata writes are buffered rather than applied, and fat_journal_commit()
 * -- still under FAT_ENTER -- writes the records to the on-disk log, stamps
 * the commit, applies everything home and flushes.  The whole operation
 * lands as one unit, and if the machine dies anywhere inside that sequence
 * the next mount finishes it from the log.  Commit runs on failure paths
 * too: the impl may have claimed clusters or half-renamed a file before it
 * gave up, and leaving those changes in RAM while the disk never sees them
 * is exactly the divergence that hands the same cluster to two files. */
static int fat_write(void *mnt, void *node, u64 off, const void *buf, size_t n)
{
    FAT_ENTER();
    fat_journal_begin(mnt);
    int r = fat_write_impl(mnt, node, off, buf, n);
    int c = fat_journal_commit(mnt);
    FAT_LEAVE();
    if (r < 0) return r;
    return c < 0 ? c : r; /* a failed commit means the short count never landed */
}

static int fat_create(void *mnt, const char *path, u32 mode)
{
    (void)mode; /* FAT32 stores no permission bits */
    FAT_ENTER();
    fat_journal_begin(mnt);
    int r = fat_create_impl(mnt, path);
    int c = fat_journal_commit(mnt);
    FAT_LEAVE();
    return r ? r : c;
}

static int fat_mkdir(void *mnt, const char *path, u32 mode)
{
    (void)mode; /* FAT32 stores no permission bits */
    FAT_ENTER();
    fat_journal_begin(mnt);
    int r = fat_mkdir_impl(mnt, path);
    int c = fat_journal_commit(mnt);
    FAT_LEAVE();
    return r ? r : c;
}

static int fat_unlink(void *mnt, const char *path)
{
    FAT_ENTER();
    fat_journal_begin(mnt);
    int r = fat_unlink_impl(mnt, path);
    int c = fat_journal_commit(mnt);
    FAT_LEAVE();
    return r ? r : c;
}

static int fat_rmdir(void *mnt, const char *path)
{
    FAT_ENTER();
    fat_journal_begin(mnt);
    int r = fat_rmdir_impl(mnt, path);
    int c = fat_journal_commit(mnt);
    FAT_LEAVE();
    return r ? r : c;
}

static int fat_rename(void *mnt, const char *oldpath, const char *newpath)
{
    FAT_ENTER();
    fat_journal_begin(mnt);
    int r = fat_rename_impl(mnt, oldpath, newpath);
    int c = fat_journal_commit(mnt);
    FAT_LEAVE();
    return r ? r : c;
}

/* read doors: a FAT-entry snapshot, one dirent-sector read and a kfree
 * respectively -- none of them needs the mutation lock. */
static u64 fat_freespace(void *mnt)
{
    return fat_freespace_impl(mnt);
}

static u64 fat_size(void *mnt, void *node)
{
    return fat_size_impl(mnt, node);
}

static void fat_close_node(void *mnt, void *node)
{
    fat_close_node_impl(mnt, node);
}

struct fs_ops fat32_ops = {
    .lookup = fat_lookup,
    .getdent = fat_getdent,
    .read = fat_read,
    .write = fat_write,
    .size = fat_size,
    .close_node = fat_close_node,
    .create = fat_create,
    .mkdir = fat_mkdir,
    .unlink = fat_unlink,
    .rmdir = fat_rmdir,
    .rename = fat_rename,
    .freespace = fat_freespace,
    .name = "fat32",
};

/* ---------------- mount ---------------- */
/* ---- mount, in pieces ----
 *
 * Each stage keeps its own failures: it returns false with its reason
 * already printed, and fat_reject() does the whole teardown in one place,
 * so no rejection can hand back one of the two allocations (the mount
 * object, the FAT frames) and forget the other. */

/* Hand a half-built mount back: the FAT frames first (they exist only
 * after the page array is up, and fat_pages_free() is a no-op before
 * that), then the object.  Every rejection in fat_mount() funnels through
 * here. */
static void *fat_reject(struct fat_mount *m)
{
    fat_pages_free(m);
    kfree(m);
    return NULL;
}

/* a volume is FAT32 only when the BPB itself says so -- the boot
 * signature, the filesystem type and a power-of-two cluster factor (the
 * allocation and merge logic divides and masks by it).
 *
 * every sector-sized buffer in the driver and the block cache moves
 * exactly CACHE_SECTOR_SIZE bytes, so anything else is mounted only after
 * it overflows -- reject here, at the only layer that sees both numbers.
 * Not a valid FAT32 filesystem either way, and rejecting it here is what
 * turns "no disk" into a named reason. */
static bool fat_bpb_ok(const u8 *bpb, const struct fat_mount *m,
                       const struct blkdev *dev)
{
    /* Name a few nearby formats explicitly: "not FAT32" without saying
     * which one it is leaves the operator guessing.  Only log when the
     * sector identifies itself, so probing an ext2 volume (empty boot
     * block) stays silent. */
    if (memcmp(&bpb[3], "EXFAT   ", 8) == 0) {
        kprintf("[fat32] %s: exFAT is not FAT32\n", dev->name);
        return false;
    }
    if (memcmp(&bpb[3], "NTFS    ", 8) == 0) {
        kprintf("[fat32] %s: NTFS is not FAT32\n", dev->name);
        return false;
    }
    if (bpb[510] != 0x55 || bpb[511] != 0xAA) return false;
    if (memcmp(&bpb[82], "FAT32", 5) != 0) {
        if (memcmp(&bpb[82], "FAT", 3) == 0)
            kprintf("[fat32] %s: FAT12/16 is not FAT32\n", dev->name);
        return false;
    }
    if (!bpb[13] || (bpb[13] & (bpb[13] - 1))) {
        kprintf("[fat32] %s: cluster factor %u is not a power of two\n", dev->name,
                bpb[13]);
        return false;
    }
    if (m->bytes_per_sector != dev->sector_size ||
        m->bytes_per_sector != CACHE_SECTOR_SIZE) {
        kprintf("[fat32] %s: BPB sector %u, device %u, driver %u -- refused\n", dev->name,
                m->bytes_per_sector, dev->sector_size, CACHE_SECTOR_SIZE);
        return false;
    }
    if (!m->sectors_per_cluster || !m->fatsz || !m->reserved_sectors ||
        (m->num_fats != 1 && m->num_fats != 2) || m->root_cluster < 2) {
        kprintf("[fat32] %s: bad BPB geometry\n", dev->name);
        return false;
    }
    if (*(u16 *)&bpb[22] && bpb[13]) {
        kprintf("[fat32] %s: FAT16-style layout, not FAT32\n", dev->name);
        return false;
    }

    return true;
}

/* Volume geometry from the BPB: totsec clamped to the real device, the
 * data-region start, the cluster range -- with every "this BPB is a lie"
 * rejection attached to the number that exposed it.  Returns false with
 * the reason printed where there is one to print.  *totsec_out carries the
 * clamped size back for the mount banner, which reports the VOLUME's size
 * (a BPB that lies about it is already refused by the checks above). */
static bool fat_layout(struct fat_mount *m, struct blkdev *dev, const u8 *bpb,
                       u32 *totsec_out)
{
    u32 totsec16 = *(u16 *)&bpb[19];
    u32 totsec32 = *(u32 *)&bpb[32];
    u32 totsec = totsec16 ? totsec16 : totsec32;
    u16 rootents = *(u16 *)&bpb[17];

    /* totsec must not exceed the real device; a forged BPB could make
     * cluster->LBA math run off the end of the disk. */
    if (totsec && dev->num_sectors && totsec > dev->num_sectors)
        totsec = (u32)dev->num_sectors;

    u64 data_start = m->reserved_sectors +
                     (u64)m->num_fats * m->fatsz +
                     (rootents * 32 + m->bytes_per_sector - 1) /
                         m->bytes_per_sector;
    if (data_start >= totsec) return false;
    m->data_start_lba = data_start;
    m->max_cluster = totsec > data_start
                         ? (totsec - data_start) / m->sectors_per_cluster + 2
                         : 2;
    m->cluster_size = m->bytes_per_sector * m->sectors_per_cluster;

    /* FAT entry arithmetic in 64 bits: fatsz * bytes_per_sector overflows a
     * 32-bit product long before either field does, so a u32 entry count
     * would clamp every volume whose FAT crosses 4 GiB to half its true
     * size.  FAT32's own cluster count stops at 2^28-11, so anything leaning
     * on a bigger table is not a FAT32 volume even if the BPB says so --
     * refuse it here, with a reason, instead of dying later on a kmalloc the
     * log cannot explain. */
    u64 fat_entries = (u64)m->fatsz * m->bytes_per_sector / 4;
    if (fat_entries > (1u << 28)) {
        kprintf("[fat32] reject %s: FAT too large, %llu entries is not a "
                "FAT32 volume (cap 2^28)\n",
                dev->name, fat_entries);
        return false;
    }

    /* CRITICAL: clamp the cluster range to what the FAT table can hold.
     * Without this, chain walks / allocation scans read & WRITE past the end
     * of the cached FAT heap buffer, corrupting neighbouring objects.
     * The bound is exclusive: cluster N lives in FAT cell N, so cells
     * 0..fat_entries-1 make every cluster < fat_entries addressable,
     * including the very last cell. */
    if ((u64)m->max_cluster > fat_entries)
        m->max_cluster = fat_entries ? (u32)fat_entries : 2;

    /* The root directory cluster is turned into an LBA before any chain
     * walk could object to it, so a BPB that names a cluster past the end
     * of the volume must kill the mount here. */
    if (m->root_cluster >= m->max_cluster) {
        kprintf("[fat32] reject %s: root cluster %u outside volume "
                "(data clusters 2..%u)\n",
                dev->name, m->root_cluster, m->max_cluster - 1);
        return false;
    }

    *totsec_out = totsec;
    return true;
}

/* The whole FAT is loaded into RAM up front, frame by frame (see the
 * paged allocation below).  On the 64 MiB test image that is a couple of
 * hundred kilobytes and invisible; on a real volume it is proportional to
 * the partition size.  Say how much before starting, otherwise the log
 * stops at "trying FAT32" and a machine that is merely busy looks wedged.
 *
 * Paged FAT: one order-0 frame per PAGE_SIZE of table, so no single
 * allocation has to be contiguous across the whole FAT (a contiguous 8 MiB
 * table fails every kmalloc above the buddy's biggest block).  The page array
 * itself is tiny -- fat_npages pointers -- and each frame is one
 * pmm_alloc()ed block.  A partial fill is left for fat_reject() to unwind:
 * fat_pages_free() skips the slots that are still NULL. */
static bool fat_fat_alloc(struct fat_mount *m)
{
    m->fat_bytes = (u64)m->fatsz * m->bytes_per_sector;
    kprintf("[fat32] %s: loading FAT, %llu sectors (%llu MiB)\n", m->dev->name,
            (u64)m->fatsz, m->fat_bytes >> 20);

    m->fat_npages = (u32)((m->fat_bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    m->fat_pages = kmalloc((size_t)m->fat_npages * sizeof(u8 *));
    if (!m->fat_pages) {
        kprintf("[fat32] reject %s: no memory for %u FAT frames\n",
                m->dev->name, m->fat_npages);
        return false;
    }
    memset(m->fat_pages, 0, (size_t)m->fat_npages * sizeof(u8 *));

    for (u32 i = 0; i < m->fat_npages; i++) {
        u64 pa = pmm_alloc();
        if (!pa) {
            kprintf("[fat32] reject %s: out of memory at FAT frame %u/%u\n",
                    m->dev->name, i, m->fat_npages);
            return false;
        }
        m->fat_pages[i] = (u8 *)PHYS_TO_VIRT(pa);
    }
    return true;
}

/* Fill the frames through one contiguous bounce buffer per read, sized to
 * the block driver's max transfer (256 sectors = 128 KiB), so the command
 * count stays that of a whole-FAT read -- going frame by frame would cost
 * one non-NCQ round trip (200 us-1 ms) per 4 KiB on real hardware, i.e.
 * minutes for a large table.  Every sector divides PAGE_SIZE, so each lands
 * wholly inside one frame and the scatter is a plain per-sector copy. */
static bool fat_fat_read(struct fat_mount *m)
{
    u32 chunk = 256; /* sectors per bounce read */
    u8 *bounce = kmalloc((size_t)chunk * m->bytes_per_sector);
    if (!bounce) {
        kprintf("[fat32] reject %s: no memory for FAT read bounce\n",
                m->dev->name);
        return false;
    }

    u32 done = 0;
    int rc = 0;
    while (done < m->fatsz && !rc) {
        u32 n = m->fatsz - done;
        if (n > chunk) n = chunk;
        rc = blk_io_read(m->dev, m->reserved_sectors + done, n, bounce);
        if (rc) break;
        for (u32 s = 0; s < n; s++) {
            u64 off = (u64)(done + s) * m->bytes_per_sector;
            memcpy(fat_sector_ptr(m, off),
                   bounce + (size_t)s * m->bytes_per_sector,
                   m->bytes_per_sector);
        }
        done += n;
    }
    kfree(bounce);

    if (rc) {
        kprintf("[fat32] reject %s: FAT read failed at sector %u/%u\n",
                m->dev->name, done, m->fatsz);
        return false;
    }
    return true;
}

void *fat_mount(struct blkdev *dev)
{
    u8 bpb[512];
    u32 totsec = 0;
    if (blk_io_read(dev, 0, 1, bpb)) return NULL;

    struct fat_mount *m = kmalloc(sizeof(*m));
    if (!m) return NULL; /* mount reports failure, it does not die */
    memset(m, 0, sizeof(*m));
    m->dev = dev;
    m->m_uid = current ? current->cred.uid : CRED_UID_PRIV;
    m->m_gid = current ? current->cred.gid : CRED_UID_PRIV;

    /* BPB fields, straight off sector 0.  fatsz and totsec each come in a
     * 16-bit and a 32-bit flavour; the 32-bit one only counts when the
     * 16-bit one says 0, which is FAT's own rule. */
    m->bytes_per_sector = *(u16 *)&bpb[11];
    m->sectors_per_cluster = bpb[13];
    m->reserved_sectors = *(u16 *)&bpb[14];
    m->num_fats = bpb[16];
    u32 fatsz16 = *(u16 *)&bpb[22];
    m->fatsz = fatsz16 ? fatsz16 : *(u32 *)&bpb[36];
    m->root_cluster = *(u32 *)&bpb[44];

    if (!fat_bpb_ok(bpb, m, dev)) return fat_reject(m);
    if (!fat_layout(m, dev, bpb, &totsec)) return fat_reject(m);
    if (!fat_fat_alloc(m)) return fat_reject(m);
    if (!fat_fat_read(m)) return fat_reject(m);

    /* Lay out the journal in the unused reserved sectors and roll forward
     * any transaction the last session committed but did not get to apply.
     * It runs after the FAT load on purpose: replay rewrites FAT sectors,
     * and m->fat_pages is the image every chain walk and allocation scan
     * below reads, so the two have to be brought to the same state here,
     * before anything can look at either. */
    fat_journal_mount(m);

    kprintf("[fat32] mounted %s: %u MiB, %u B/sector x %u/cluster, root=%u\n",
            dev->name, totsec * m->bytes_per_sector >> 20,
            m->bytes_per_sector, m->sectors_per_cluster, m->root_cluster);

    /* only the first mount claims fat_priv. The VFS can now place a
     * second volume (a data disk at /mnt...), and letting each one take this
     * over would repoint every caller that works through fat_priv -- the boot
     * self-tests above all -- at a volume that is not the root.  The volume
     * that takes "/" sets it explicitly instead (vfs.c), so probe order
     * alone never decides which volume "the active one" means. */
    if (!fat_priv) fat_priv = m;
    return m;
}
