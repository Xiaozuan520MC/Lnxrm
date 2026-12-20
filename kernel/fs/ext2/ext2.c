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

/* ext2 namespace and file layer: path resolution, directory-entry editing,
 * the twelve fs_ops callbacks, and the mount that validates a volume.
 * Mutating callbacks take the inode stripes (and, inside allocation, the
 * group mutexes) they need and end in ext2_finish() (persists the
 * free-space counters); pure reads take no lock.  Directory entry rec_len
 * split/merge follows Linux ext2/dir.c so e2fsck accepts it. */
#include <fs/ext2.h>
#include <sys/rtc.h> /* wall_clock(): the timestamps a fresh inode gets */
#include <sys/sched.h> /* current->cred: owner of a freshly created inode */
#include <internal/ext2_internal.h>

/* The ext2 volume that owns "/", or NULL -- see ext2.h for why it exists.
 * vfs.c assigns it when an ext2 mount takes the root slot. */
void *ext2_priv;

/* ======================= locking ======================= */

static int stripe_of(const struct ext2_mount *fs, u32 ino)
{ return (int)((ino * 2654435761u) & (EXT2_INO_STRIPES - 1)); }

/* Lock one more inode stripe, skipping it when this operation already holds
 * that stripe (a non-recursive mutex would panic).  All multi-inode
 * operations run under ns_lock, and every hot path holds at most one
 * stripe, so acquiring stripes as the inode numbers become known cannot
 * form a cycle. */
void ext2_lock_inode_add(struct ext2_mount *fs, u32 ino, struct ext2_lock_set *set)
{
    struct mutex *m = &fs->ino_locks[stripe_of(fs, ino)];
    for (int i = 0; i < set->n; i++)
        if (set->m[i] == m) return;
    mutex_lock(m);
    if (set->n < EXT2_LOCK_MAX) set->m[set->n++] = m;
}

void ext2_lock_inodes(struct ext2_mount *fs, const u32 *inos, int n,
                      struct ext2_lock_set *set)
{
    for (int i = 0; i < n && i < EXT2_LOCK_MAX; i++)
        ext2_lock_inode_add(fs, inos[i], set);
}

void ext2_unlock_inodes(struct ext2_lock_set *set)
{
    for (int i = set->n - 1; i >= 0; i--) mutex_unlock(set->m[i]);
    set->n = 0;
}

/* Step a group's free counters and the volume mirror.  The caller holds the
 * group's bitmap mutex, which is what keeps the descriptor counts and the
 * bitmap in step; gd_lock makes the counter update and the writeback
 * snapshot atomic against each other. */
void ext2_gd_account(struct ext2_mount *fs, u32 g, int dblk, int dino, int ddir)
{
    if (g >= fs->groups) return;
    u64 flags;
    spin_lock_irqsave(&fs->gd_lock, &flags);
    struct ext2_group_desc *d = &fs->gd[g];
    if (dblk) d->bg_free_blocks_count = (u16)(d->bg_free_blocks_count + dblk);
    if (dino) d->bg_free_inodes_count = (u16)(d->bg_free_inodes_count + dino);
    if (ddir) d->bg_used_dirs_count = (u16)(d->bg_used_dirs_count + ddir);
    if (dblk) __atomic_fetch_add(&fs->free_blocks, (u32)dblk, __ATOMIC_RELAXED);
    if (dino) __atomic_fetch_add(&fs->free_inodes, (u32)dino, __ATOMIC_RELAXED);
    fs->space_dirty = true;
    fs->gd_gen++;
    spin_unlock_irqrestore(&fs->gd_lock, flags);
}

/* ======================= small helpers ======================= */

u32 now_secs(void)
{
    i64 sec = 0, usec = 0;
    return wall_clock(&sec, &usec) == 0 ? (u32)sec : 0;
}

/* Directory entry's file_type byte -> the DT_* number vfs hands out.  The
 * mount refuses a volume without FILETYPE, so a 0 here is a foreign write
 * and reads as a plain file rather than as "unknown". */
u8 dt_of_ft(u8 ft)
{
    if (ft == EXT2_FT_DIR) return 4;
    if (ft == EXT2_FT_CHR) return 3;
    if (ft == EXT2_FT_SYMLINK) return 10; /* DT_LNK */
    return 8;
}

u8 ft_of_mode(u16 mode)
{
    if ((mode & EXT2_S_IFMT) == EXT2_S_IFDIR) return EXT2_FT_DIR;
    if ((mode & EXT2_S_IFMT) == EXT2_S_IFCHR) return EXT2_FT_CHR;
    if ((mode & EXT2_S_IFMT) == EXT2_S_IFLNK) return EXT2_FT_SYMLINK;
    return EXT2_FT_REG;
}

/* Persist whatever is pending.  ext2 writes straight to the device (the
 * write-back cache belongs to FAT32 only), so a failing transfer has already
 * been reported by ext2_write_data_block(): the callback's own answer stands. */
int ext2_finish(struct ext2_mount *fs, int rc)
{
    if (fs->space_dirty) ext2_sync_space(fs);
    return rc;
}

/* Give an inode back with no blocks left behind it.  ext2_inode_free()
 * clears the bitmap but does not know about the file's data, so anything
 * that unwinds a half-built object calls this first.  `in` is the caller's
 * latest copy of the record, which may be AHEAD of what is on disk (a mkdir
 * that failed before its second write) -- those are exactly the blocks whose
 * ownership would be lost if the disk's own copy were the only one read. */
void ext2_inode_discard(struct ext2_mount *fs, u32 ino,
                               const struct ext2_inode *in)
{
    struct ext2_inode scratch;
    if (!in) {
        if (ext2_read_inode(fs, ino, &scratch)) {
            ext2_inode_free(fs, ino); /* the bitmap half still has to land */
            return;
        }
        in = &scratch;
    }
    if (in->i_blocks) {
        struct ext2_inode work = *in;
        if (ext2_truncate_blocks(fs, &work, 0) >= 0)
            ext2_write_inode(fs, ino, &work);
    }
    ext2_inode_free(fs, ino);
}

/* ======================= vnode plumbing ======================= */

int ext2_fill_vnode(struct ext2_mount *fs, u32 ino, struct vnode *out)
{
    struct ext2_inode in;
    int rc = ext2_read_inode(fs, ino, &in);
    if (rc) return rc;

    struct ext2_node *n = (struct ext2_node *)kmalloc(sizeof(*n));
    if (!n) return LNXRM_ENOMEM;
    n->ino = ino;
    u16 fmt = in.i_mode & EXT2_S_IFMT;
    n->is_dir = fmt == EXT2_S_IFDIR;

    out->type = n->is_dir ? V_DIR : (fmt == EXT2_S_IFLNK ? V_LNK : V_REG);
    out->size = n->is_dir ? 0 : in.i_size;
    out->ino = ino;
    out->nlink = in.i_links_count;
    /* st_mode's permission bits come from the file's own mode: a 0444 file
     * on an ext2 volume really is read-only. */
    out->ro = (in.i_mode & 0222) == 0;
    /* Ownership and mode pass through unchanged: ext2 is the one
     * filesystem here that stores them, and the VFS permission check
     * reads exactly these fields. */
    out->uid = in.i_uid;
    out->gid = in.i_gid;
    out->mode = in.i_mode;
    out->ops = &ext2_ops;
    out->mnt_data = fs;
    out->fs_data = n;
    return 0;
}

/* ======================= mount ======================= */

void *ext2_mount(struct blkdev *dev)
{
    u8 raw[1024];
    /* The primary superblock starts at byte 1024, i.e. sectors 2 and 3. */
    if (blk_io_read(dev, 2, 1, raw) || blk_io_read(dev, 3, 1, raw + 512))
        return NULL;

    struct ext2_super_block *sb = (struct ext2_super_block *)raw;
    if (sb->s_magic != EXT2_SUPER_MAGIC) return NULL; /* not ext2: say nothing */

    if (sb->s_feature_compat & EXT2_COMPAT_HAS_JOURNAL) {
        kprintf("[ext2] refusing volume: it has a journal (ext3/4), which this driver does not replay\n");
        return NULL;
    }
    if (sb->s_feature_incompat & ~EXT2_INCOMPAT_SUPP) {
        kprintf("[ext2] refusing volume: unsupported incompat features 0x%x\n",
                sb->s_feature_incompat & ~EXT2_INCOMPAT_SUPP);
        return NULL;
    }
    if (sb->s_log_block_size > 2) {
        kprintf("[ext2] refusing volume: %u-byte blocks (driver serves 1024/2048/4096)\n",
                1024u << sb->s_log_block_size);
        return NULL;
    }
    if (!sb->s_blocks_count || !sb->s_inodes_count ||
        !sb->s_blocks_per_group || !sb->s_inodes_per_group) {
        kprintf("[ext2] refusing volume: zero geometry\n");
        return NULL;
    }

    struct ext2_mount *fs = (struct ext2_mount *)kmalloc(sizeof(*fs));
    if (!fs) return NULL;
    memset(fs, 0, sizeof(*fs));
    fs->dev = dev;
    fs->block_size = 1024u << sb->s_log_block_size;
    fs->sectors_per_block = fs->block_size / CACHE_SECTOR_SIZE;
    fs->blocks_count = sb->s_blocks_count;
    fs->inodes_count = sb->s_inodes_count;
    fs->first_data_block = sb->s_first_data_block;
    fs->blocks_per_group = sb->s_blocks_per_group;
    fs->inodes_per_group = sb->s_inodes_per_group;
    fs->inode_size = sb->s_rev_level ? sb->s_inode_size : 128;
    fs->first_ino = sb->s_rev_level ? sb->s_first_ino : 11;
    fs->free_blocks = sb->s_free_blocks_count;
    fs->free_inodes = sb->s_free_inodes_count;

    if (fs->inode_size < 128 || fs->block_size % fs->inode_size) {
        kprintf("[ext2] refusing volume: inode size %u does not fit %u-byte blocks\n",
                fs->inode_size, fs->block_size);
        kfree(fs);
        return NULL;
    }
    if (!fs->first_ino) fs->first_ino = 11;

    /* Never read past the device: a lying superblock would otherwise send
     * every lookup at sectors the disk does not have. */
    u64 dev_bytes = (u64)dev->num_sectors * dev->sector_size;
    if ((u64)fs->blocks_count * fs->block_size > dev_bytes) {
        kprintf("[ext2] refusing volume: %u blocks of %u B exceed the device\n",
                fs->blocks_count, fs->block_size);
        kfree(fs);
        return NULL;
    }

    u64 span = (u64)fs->blocks_count - fs->first_data_block;
    fs->groups = (u32)((span + fs->blocks_per_group - 1) / fs->blocks_per_group);
    if (!fs->groups) {
        kprintf("[ext2] refusing volume: no block groups\n");
        kfree(fs);
        return NULL;
    }

    /* The descriptor table sits in the block right after the superblock:
     * block 1 on a 4 KiB volume, block 2 on a 1 KiB one (super at block 1). */
    u32 gd_bytes = fs->groups * sizeof(struct ext2_group_desc);
    u32 gd_blocks = (gd_bytes + fs->block_size - 1) / fs->block_size;
    fs->gd = (struct ext2_group_desc *)kmalloc(gd_blocks * fs->block_size);
    if (!fs->gd) { kfree(fs); return NULL; }
    memset(fs->gd, 0, gd_blocks * fs->block_size);

    /* The concurrency furniture: one stripe mutex per inode-hash bucket,
     * one bitmap mutex per group, one counter/flush mutex.  A mount that
     * cannot afford them is refused rather than silently falling back to a
     * serialized filesystem. */
    fs->ino_locks = (struct mutex *)kmalloc(sizeof(struct mutex) * EXT2_INO_STRIPES);
    fs->itable_locks = (struct mutex *)kmalloc(sizeof(struct mutex) * EXT2_ITABLE_STRIPES);
    fs->grp_locks = (struct mutex *)kmalloc(sizeof(struct mutex) * fs->groups);
    if (!fs->ino_locks || !fs->itable_locks || !fs->grp_locks) {
        kfree(fs->ino_locks);
        kfree(fs->itable_locks);
        kfree(fs->grp_locks);
        kfree(fs->gd);
        kfree(fs);
        return NULL;
    }
    for (u32 i = 0; i < EXT2_INO_STRIPES; i++) mutex_init(&fs->ino_locks[i]);
    for (u32 i = 0; i < EXT2_ITABLE_STRIPES; i++) mutex_init(&fs->itable_locks[i]);
    for (u32 g = 0; g < fs->groups; g++) mutex_init(&fs->grp_locks[g]);
    mutex_init(&fs->ns_lock);
    fs->gd_gen = 0;

    u32 gd_start = fs->first_data_block + 1;
    for (u32 b = 0; b < gd_blocks; b++) {
        if (ext2_read_data_block(fs, gd_start + b,
                                 (u8 *)fs->gd + (size_t)b * fs->block_size)) {
            kprintf("[ext2] refusing volume: group descriptor block %u unreadable\n",
                    gd_start + b);
            kfree(fs->ino_locks);
            kfree(fs->itable_locks);
            kfree(fs->grp_locks);
            kfree(fs->gd);
            kfree(fs);
            return NULL;
        }
    }
    for (u32 g = 0; g < fs->groups; g++) {
        struct ext2_group_desc *d = &fs->gd[g];
        if (d->bg_block_bitmap >= fs->blocks_count ||
            d->bg_inode_bitmap >= fs->blocks_count ||
            d->bg_inode_table >= fs->blocks_count) {
            kprintf("[ext2] refusing volume: group %u descriptor points outside it\n", g);
            kfree(fs->ino_locks);
            kfree(fs->itable_locks);
            kfree(fs->grp_locks);
            kfree(fs->gd);
            kfree(fs);
            return NULL;
        }
    }

    kprintf("[ext2] volume: %u blocks x %u B, %u inodes (%u B), %u group(s), %u free blocks\n",
            fs->blocks_count, fs->block_size, fs->inodes_count, fs->inode_size,
            fs->groups, fs->free_blocks);
    return fs;
}
struct fs_ops ext2_ops = {
    .lookup = ext2_lookup,
    .getdent = ext2_getdent,
    .read = ext2_read,
    .write = ext2_write,
    .size = ext2_size,
    .close_node = ext2_close_node,
    .create = ext2_create,
    .mkdir = ext2_mkdir,
    .unlink = ext2_unlink,
    .rmdir = ext2_rmdir,
    .rename = ext2_rename,
    .freespace = ext2_freespace,
    .lookup_nofollow = ext2_lookup_nofollow,
    .readlink = ext2_readlink,
    .symlink = ext2_symlink,
    .link = ext2_link,
    .chmod = ext2_chmod,
    .chown = ext2_chown,
    .name = "ext2",
};
