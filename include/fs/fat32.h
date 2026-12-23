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

#ifndef LNXRM_FAT32_H
#define LNXRM_FAT32_H

#include <sys/vfs.h>
#include <console.h>
#include <mm/mm.h>
#include <fs/disk.h>
#include <sys/spinlock.h>
#include <sys/wait.h>
extern void *fat_priv;          /* the volume fat_*_impl with no mount argument
                                * acts on: the one mounted at "/", else the
                                * first mounted ( never overwritten) */
extern struct fs_ops fat32_ops; /* defined in fat32.c */

extern struct mutex fat_fs_lock;

#define FAT_ENTER() mutex_lock(&fat_fs_lock)
#define FAT_LEAVE() mutex_unlock(&fat_fs_lock)

static inline char ascii_toupper(char c)
{ return c >= 'a' && c <= 'z' ? c - 32 : c; }

static inline char ascii_tolower(char c)
{ return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* ---------------- crash-consistency journal (fat32_journal.c) */

#define JRN_RECORDS_MAX 128 /* hard ceiling on one transaction's records */

struct jrn_rec {
    u64 lba;                    /* home LBA this after-image belongs at */
    u8 data[CACHE_SECTOR_SIZE]; /* the sector contents to write there */
};

#define JRN_MAGIC   0x4A524E31u /* "JRN1" */
#define JRN_VERSION 1u

#define JRN_STATE_CLEAN 0u /* no committed-but-unapplied transaction */
#define JRN_STATE_COMMIT 1u /* records are durable; replay them on mount */

struct jrn_super {
    u32 magic;
    u32 version;
    u32 state;    /* JRN_STATE_CLEAN or JRN_STATE_COMMIT */
    u32 nrec;     /* committed record count (valid when state == COMMIT) */
    u64 head;     /* log slot the committed records start at (sector offset) */
    u32 crc;      /* CRC over every field above */
};

struct fat_mount;
void fat_journal_mount(struct fat_mount *m);
int fat_journal_begin(struct fat_mount *m);
int fat_journal_commit(struct fat_mount *m);
int fat_journal_add(struct fat_mount *m, u64 lba, const void *buf);
bool fat_journal_read(const struct fat_mount *m, u64 lba, void *buf);

struct fat_mount {
    struct blkdev *dev;
    /* Mounted-by ids: FAT32 stores no owner, so every node reports these. */
    u32 m_uid;
    u32 m_gid;
    u32 bytes_per_sector;
    u32 sectors_per_cluster;
    u32 cluster_size;
    u32 reserved_sectors;
    u32 num_fats;
    u32 fatsz; /* sectors per FAT */
    u32 root_cluster;
    u64 data_start_lba; /* cluster 2 */
    u32 max_cluster;
    u8 **fat_pages; /* fat_npages frames, each PAGE_SIZE */
    u32 fat_npages; /* == ceil(fat_bytes / PAGE_SIZE) */
    u64 fat_bytes;
    u32 fat_warns; /* corruption reports printed so far (rate limiter) */
    u8 dirent_stamp; /* advances once per created record: the creation
                      * tenth-of-second crttenth field gets this value, so
                      * two incarnations of the same name never share their
                      * identity stamp (the guard behind ) */

/* --- crash-consistency journal (fat32_journal.c) */
    u32 j_start;   /* first LBA of the journal (0 = no journal) */
    u32 j_sectors; /* total journal sectors including the superblock */
    bool j_active; /* journal present and usable on this volume */

    bool tx_open;
    u32 tx_nrec;                 /* records buffered so far */
    struct jrn_rec *tx_rec;      /* heap array of after-images, tx_cap slots */
    u32 tx_cap;                  /* allocated slots in tx_rec */
    volatile u32 tx_seq;
};

#define DIRENT_SIZE 32

struct fat_dirent {
    u8 name[11];
    u8 attr;
    u8 ntres;
    u8 crttenth;
    u16 crttime, crtdate, lstaccdate;
    u16 fstclushi;
    u16 wrttime, wrtdate;
    u16 fstcluslo;
    u32 filesize;
} __attribute__((packed));

#define ATTR_READONLY 0x01
#define ATTR_VOLUME  0x08
#define ATTR_DIR     0x10
#define ATTR_ARCHIVE 0x20
#define ATTR_LFN     0x0F
#define ENT_END      0x00 /* scanners stop here; claims may take the slot */
#define ENT_E5       0xE5 /* deleted: scanners skip it, claims may reuse  */

static inline int fat_read_sector(struct fat_mount *m, u64 lba, void *buf)
{
    if (fat_journal_read(m, lba, buf)) return 0;
    return blk_cache_read(m->dev, lba, buf) ? LNXRM_EIO : 0;
}

static inline int fat_write_sector(struct fat_mount *m, u64 lba, const void *buf)
{ return fat_journal_add(m, lba, buf); }

static inline int fat_write_sector_raw(struct fat_mount *m, u64 lba, const void *buf)
{ return blk_cache_write(m->dev, lba, buf) ? LNXRM_EIO : 0; }

static inline int fat_read_cluster(struct fat_mount *m, u64 clba, void *buf)
{
    u8 *p = buf;
    for (u32 s = 0; s < m->sectors_per_cluster; s++) {
        int rc = fat_read_sector(m, clba + s, p + (size_t)s * m->bytes_per_sector);
        if (rc) return rc; /* LNXRM_EIO: never report a failed scan as "empty" */
    }
    return 0;
}

static inline void name_to_short(const char *in, u8 out[11])
{
    memset(out, ' ', 11);
    int i = 0, o = 0;
    while (in[i] && in[i] != '.' && o < 8) out[o++] = ascii_toupper(in[i++]);
    if (in[i] == '.') {
        i++;
        o = 8;
        while (in[i] && o < 11) out[o++] = ascii_toupper(in[i++]);
    }
}

#define FAT_NTRES_LOWER_BASE 0x08u /* base is lower case */
#define FAT_NTRES_LOWER_EXT  0x10u /* extension is lower case */

static inline u8 fat_lfn_checksum(const u8 *sn)
{
    u8 sum = 0;
    for (int i = 0; i < 11; i++) sum = (u8)(((sum & 1) << 7) + (sum >> 1) + sn[i]);
    return sum;
}

void fat_short_to_name(const u8 *sn, u8 ntres, char out[13]);
static inline u8 fat_short_ntres(const char *name)
{
    u8 bits = 0;
    int i = 0, o = 0;
    bool lower = true;
    for (; name[i] && name[i] != '.' && o < 8; i++, o++)
        if (name[i] >= 'A' && name[i] <= 'Z') lower = false;
    if (lower) bits |= FAT_NTRES_LOWER_BASE;
    if (name[i] == '.') {
        lower = true;
        for (i++, o = 8; name[i] && o < 11; i++, o++)
            if (name[i] >= 'A' && name[i] <= 'Z') lower = false;
        if (lower) bits |= FAT_NTRES_LOWER_EXT;
    }
    return bits;
}

/* does `want` match the stored short name (after 8.3 truncation)? */
bool fat_name_eq_short(const char *want, const struct fat_dirent *e);

static inline int cluster_is_eoc(u32 c)
{ return c >= 0x0FFFFFF8; }

#define FAT_EOC 0x0FFFFFFFu

#define FAT_CHAIN_MAX_STEPS 0x800010u /* 8,388,624 */

static inline u32 fat_chain_cap(struct fat_mount *m)
{
    u32 data = m->max_cluster > 2 ? m->max_cluster - 2 : 0;
    return MIN(FAT_CHAIN_MAX_STEPS, data);
}

static inline u64 fat_chain_cap_bytes(struct fat_mount *m)
{
    return (u64)fat_chain_cap(m) * m->cluster_size;
}

struct fat_chain {
    struct fat_mount *m;
    u32 clus;   /* cluster the walk sits on; FAT_EOC once it is done */
    u32 steps;  /* advances still budgeted */
};

void fat_chain_start(struct fat_chain *ch, struct fat_mount *m, u32 first);
bool fat_chain_more(struct fat_chain *ch);
void fat_chain_advance(struct fat_chain *ch);
int fat_free_chain(struct fat_mount *m, u32 first);

static inline u64 cluster_lba(struct fat_mount *m, u32 clus)
{ return m->data_start_lba + (u64)(clus - 2) * m->sectors_per_cluster; }

static inline void *cluster_buf_alloc(struct fat_mount *m)
{ return kmalloc(m->cluster_size ? m->cluster_size : 4096); }

static inline bool entry_used(const struct fat_dirent *e)
{ return e->name[0] != ENT_END && e->name[0] != ENT_E5; }

static inline bool fat_alias_eq(const u8 stored[11], const u8 want[11])
{
    for (int i = 0; i < 11; i++) {
        u8 a = stored[i], b = want[i];
        if (i == 0) {
            if (a == 0x05) a = 0xE5;
            if (b == 0x05) b = 0xE5;
        }
        if (a != b) return false;
    }
    return true;
}

static inline u8 *fat_page_at(struct fat_mount *m, u64 off)
{ return m->fat_pages[off / PAGE_SIZE]; }
u32 fat_entry_get(struct fat_mount *m, u32 clus);
void fat_entry_put_raw(struct fat_mount *m, u32 clus, u32 val);
void *fat_sector_ptr(struct fat_mount *m, u64 off);
void fat_pages_free(struct fat_mount *m);

u32 fat_next_cluster(struct fat_mount *m, u32 clus);
int fat_set_entry(struct fat_mount *m, u32 clus, u32 val);
u32 fat_find_free_cluster(struct fat_mount *m);
void fat_warn_io(struct fat_mount *m, const char *op, u64 lba);

typedef int (*dirent_cb)(const char *name, const struct fat_dirent *e, u32 dirclus, u32 off,
                         void *ctx);
struct find_ctx {
    const char *want;
    struct fat_dirent found;
    u32 dirclus, off; /* where the match physically sits */
};
struct resolve {
    u32 dir_cluster; /* parent's cluster */
    u32 ent_clus, ent_off; /* where the 8.3 record physically sits:
                            * the containing cluster and the byte offset
                            * inside it.: write-back addresses this
                            * position directly -- never a name scan that
                            * two files sharing one 8.3 alias can both win */
    char name[56];
    struct fat_dirent de; /* valid if found */
    bool found;
};
static inline u64 fat_ino(u32 dirclus, u32 off)
{ return ((u64)dirclus << 32) | off; }

int fat_scan_dir(struct fat_mount *m, u32 dirclus, dirent_cb cb, void *ctx);
#define DIRIT_START 0ULL
#define DIRIT_END   ((u64)-1)
int fat_scan_dir_at(struct fat_mount *m, u32 dirclus, u64 resume, dirent_cb cb, void *ctx);
int fat_scan_find_cb(const char *name, const struct fat_dirent *e, u32 dirclus, u32 off,
                     void *ctx);
int fat_resolve_path(struct fat_mount *m, const char *path, struct resolve *r);
int fat_dir_iter(struct dir_iter *it, struct dirent_out *d);
int fat32_getdent_impl(void *mnt, void *dirnode, u64 *cookie, struct dirent_out *d);

/* Locked fs_ops implementations (fat32_file.c / fat32_meta.c). */
int fat_lookup_impl(void *mnt, const char *path, struct vnode *out);
void *fat_mount(struct blkdev *dev);
int fat_read_impl(void *mnt, void *node, u64 off, void *ubuf, size_t n);
u64 fat_size_impl(void *mnt, void *node);
void fat_close_node_impl(void *mnt, void *node);
int fat_write_impl(void *mnt, void *node, u64 off, const void *buf, size_t n);
int fat_create_impl(void *mnt, const char *path);
int fat_mkdir_impl(void *mnt, const char *path);
int fat_rmdir_impl(void *mnt, const char *path);
int fat_unlink_impl(void *mnt, const char *path);
int fat_rename_impl(void *mnt, const char *oldpath, const char *newpath);

#endif /* LNXRM_FAT32_H */
