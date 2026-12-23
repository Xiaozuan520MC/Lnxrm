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

#include <fs/fat32.h>
#include <sys/sched.h> /* current->cred: the mounting task owns the volume */

void *fat_priv; /* active mount or NULL */

struct mutex fat_fs_lock = MUTEX_INIT;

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

void fat_warn_io(struct fat_mount *m, const char *op, u64 lba)
{
    if (!fat_warn_allowed(m)) return;
    kprintf("[fat32] I/O error %s LBA %llu%s\n", op, lba, fat_warn_tail(m));
}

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

u32 fat_next_cluster(struct fat_mount *m, u32 clus)
{
    if (clus < 2 || clus >= m->max_cluster) return FAT_EOC;
    u32 val = fat_entry_get(m, clus) & 0x0FFFFFFF;
    if (cluster_is_eoc(val)) return val;
    if (val >= 2 && val < m->max_cluster) return val;
    fat_warn_entry(m, clus, val);
    return FAT_EOC;
}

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
    u64 off = clus * 4;
    u64 lba = m->reserved_sectors + off / m->bytes_per_sector;
    void *sec = fat_sector_ptr(m, off & ~(u64)(m->bytes_per_sector - 1));
    int wrc = fat_journal_add(m, lba, sec);
    if (wrc) {
        fat_warn_io(m, "write FAT", lba);
        return wrc;
    }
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

/* --- read side: no FS lock */
static u64 fat_freespace_impl(void *mnt)
{
    struct fat_mount *m = mnt;
    u64 free_clusters = 0;
    for (u32 i = 2; i < m->max_cluster; i++)
        if ((fat_entry_get(m, i) & 0x0FFFFFFF) == 0) free_clusters++;
    return free_clusters * m->cluster_size;
}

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

/* --- mutation transactions */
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

/* ---- mount, in pieces */

static void *fat_reject(struct fat_mount *m)
{
    fat_pages_free(m);
    kfree(m);
    return NULL;
}

static bool fat_bpb_ok(const u8 *bpb, const struct fat_mount *m,
                       const struct blkdev *dev)
{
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

static bool fat_layout(struct fat_mount *m, struct blkdev *dev, const u8 *bpb,
                       u32 *totsec_out)
{
    u32 totsec16 = *(u16 *)&bpb[19];
    u32 totsec32 = *(u32 *)&bpb[32];
    u32 totsec = totsec16 ? totsec16 : totsec32;
    u16 rootents = *(u16 *)&bpb[17];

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

    u64 fat_entries = (u64)m->fatsz * m->bytes_per_sector / 4;
    if (fat_entries > (1u << 28)) {
        kprintf("[fat32] reject %s: FAT too large, %llu entries is not a "
                "FAT32 volume (cap 2^28)\n",
                dev->name, fat_entries);
        return false;
    }

    if ((u64)m->max_cluster > fat_entries)
        m->max_cluster = fat_entries ? (u32)fat_entries : 2;

    if (m->root_cluster >= m->max_cluster) {
        kprintf("[fat32] reject %s: root cluster %u outside volume "
                "(data clusters 2..%u)\n",
                dev->name, m->root_cluster, m->max_cluster - 1);
        return false;
    }

    *totsec_out = totsec;
    return true;
}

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

    fat_journal_mount(m);

    kprintf("[fat32] mounted %s: %u MiB, %u B/sector x %u/cluster, root=%u\n",
            dev->name, totsec * m->bytes_per_sector >> 20,
            m->bytes_per_sector, m->sectors_per_cluster, m->root_cluster);

    if (!fat_priv) fat_priv = m;
    return m;
}
