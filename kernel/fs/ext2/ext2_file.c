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

/* ext2 file data and inode attributes: read/write/truncate-facing doors,
 * size/freespace, chmod/chown.  Split out of ext2.c. */
#include <fs/ext2.h>
#include <sys/sched.h>
#include <internal/ext2_internal.h>


/* Read `n` bytes at `off`.  Short at the end of the file, 0 past it, and a
 * hole reads as zeroes -- a sparse file has no bytes on disk to return, and
 * the alternative (stale block contents) would be a disclosure.
 *
 * read door: no ext2_fs_lock. The inode is re-read from disk the node is
 * only {ino, is_dir}), so this observes whichever version the last complete
 * inode write published; a write racing the read may be missed, never torn. */
int ext2_read(void *mnt, void *node, u64 off, void *ubuf, size_t n)
{
    struct ext2_mount *fs = mnt;
    struct ext2_node *nd = node;
    int rc;

    if (!nd || nd->is_dir) { rc = LNXRM_EFAIL; goto out; }
    if (!ubuf && n) { rc = LNXRM_EFAIL; goto out; }
    if (!n) { rc = 0; goto out; } /* a zero-length read never reaches the disk */

    struct ext2_inode in;
    rc = ext2_read_inode(fs, nd->ino, &in);
    if (rc) goto out;

    u64 size = in.i_size;
    if (off >= size) { rc = 0; goto out; }
    if (off + n > size) n = (size_t)(size - off);
    if (n > 1024 * 1024) n = 1024 * 1024; /* one call never carries more */

    u32 bs = fs->block_size;
    u8 *tmp = (u8 *)kmalloc(bs);
    if (!tmp) { rc = LNXRM_ENOMEM; goto out; }

    size_t done = 0;
    int err = 0;
    while (done < n) {
        u64 pos = off + done;
        u32 lblk = (u32)(pos / bs);
        u32 boff = (u32)(pos % bs);
        size_t chunk = bs - boff;
        if (chunk > n - done) chunk = n - done;

        u32 pblk = 0;
        rc = ext2_bmap(fs, &in, lblk, &pblk);
        if (rc) { err = rc; break; }
        if (!pblk) {
            memset((u8 *)ubuf + done, 0, chunk);
        } else {
            rc = ext2_read_data_block(fs, pblk, tmp);
            if (rc) { err = rc; break; }
            memcpy((u8 *)ubuf + done, tmp + boff, chunk);
        }
        done += chunk;
    }
    kfree(tmp);
    /* a read that died is not EOF. `done` bytes already handed over
     * stay handed over; with nothing delivered the error is the answer. */
    rc = err ? (done ? (int)done : err) : (int)done;
out:
    return rc;
}

/* Write `n` bytes at `off`, growing the file (and allocating the blocks on
 * the way) as needed.  The two special shapes vfs depends on:
 *   buf == NULL && n == 0  -> O_TRUNC: empty the file (vfs_lookup's path)
 *   ENOSPC                  -> -28, never a short count the caller would
 *                               read as "everything was written" */
int ext2_write(void *mnt, void *node, u64 off, const void *ubuf, size_t n)
{
    struct ext2_mount *fs = mnt;
    struct ext2_lock_set ls = {0};
    struct ext2_node *nd = node;
    int rc;

    if (!nd || nd->is_dir) { rc = LNXRM_EFAIL; goto out; }
    ext2_lock_inode_add(fs, nd->ino, &ls);
    if (!ubuf && n) { rc = LNXRM_EFAIL; goto out; }
    if (!ubuf) { /* n == 0: the O_TRUNC contract */
        struct ext2_inode in;
        rc = ext2_read_inode(fs, nd->ino, &in);
        if (rc) goto out;
        int r = ext2_truncate_blocks(fs, &in, 0);
        if (r < 0) { rc = r; goto out; }
        in.i_size = 0;
        rc = ext2_write_inode(fs, nd->ino, &in);
        /* truncate_blocks() moved the free counters and set space_dirty --
         * the same door every other mutating callback walks through, so the
         * reclaimed blocks are counted on disk before this returns.  Going
         * straight to `out` here left the volume reporting a full disk to the
         * next writer, which is how test_enospc's O_TRUNC refiller starved
         * the mmap test that runs after it. */
        goto out;
    }
    if (off + n > 0xFFFFFFFFull) { rc = LNXRM_EINVAL; goto out; }

    struct ext2_inode in;
    rc = ext2_read_inode(fs, nd->ino, &in);
    if (rc) goto out;
    u64 old_size = in.i_size;

    u32 bs = fs->block_size;
    u8 *tmp = (u8 *)kmalloc(bs);
    if (!tmp) { rc = LNXRM_ENOMEM; goto out; }

    size_t done = 0;
    int err = 0;
    while (done < n) {
        u64 pos = off + done;
        u32 lblk = (u32)(pos / bs);
        u32 boff = (u32)(pos % bs);
        size_t chunk = bs - boff;
        if (chunk > n - done) chunk = n - done;

        u32 pblk = 0;
        rc = ext2_bmap_alloc(fs, &in, lblk, &pblk);
        if (rc) { err = rc; break; } /* ENOSPC arrives here */

        if (chunk == bs) {
            rc = ext2_write_data_block(fs, pblk, (const u8 *)ubuf + done);
            if (rc) { err = rc; break; }
        } else {
            rc = ext2_read_data_block(fs, pblk, tmp);
            if (!rc) {
                memcpy(tmp + boff, (const u8 *)ubuf + done, chunk);
                rc = ext2_write_data_block(fs, pblk, tmp);
            }
            if (rc) { err = rc; break; }
        }
        done += chunk;
    }
    kfree(tmp);

    /* The inode carries i_blocks for every block the loop just took, so it
     * must be written on the failure path too: an allocated block nobody
     * accounts for is the leak e2fsck calls "block bitmap differs".  A write
     * that delivered nothing (n == 0, or ENOSPC on the first block) leaves
     * the length alone -- only real bytes may push EOF forward. */
    u64 final = off + done;
    if (done && final > old_size) in.i_size = (u32)final;
    int wrc = ext2_write_inode(fs, nd->ino, &in);
    if (err) { rc = err; goto out; }
    if (wrc) { rc = wrc; goto out; }
    rc = (int)done;
out:
    rc = ext2_finish(fs, rc);
    ext2_unlock_inodes(&ls);
    return rc;
}

/* read door: one inode read, no FS lock. */
u64 ext2_size(void *mnt, void *node)
{
    struct ext2_mount *fs = mnt;
    struct ext2_node *nd = node;
    u64 r = 0;
    if (nd && !nd->is_dir) {
        struct ext2_inode in;
        if (ext2_read_inode(fs, nd->ino, &in) == 0) r = in.i_size;
    }
    return r;
}

void ext2_close_node(void *mnt, void *node)
{
    (void)mnt;
    kfree(node); /* a node is {ino, is_dir}: nothing on disk to release */
}

/* read door: a snapshot of an in-memory counter, no FS lock. Racing a
 * mutation can answer the pre- or post-operation count; either is a valid
 * answer for a free-space query, which no caller may treat as atomic. */
u64 ext2_freespace(void *mnt)
{
    struct ext2_mount *fs = mnt;
    return (u64)__atomic_load_n(&fs->free_blocks, __ATOMIC_RELAXED) * fs->block_size;
}

/* chmod(64)/fchmod(65): rewrite the permission half of i_mode, keeping
 * the type bits.  `mode` is already masked to 07777 by the caller. */
int ext2_chmod(void *mnt, void *node, u32 mode)
{
    struct ext2_mount *fs = mnt;
    struct ext2_node *n = node;
    struct ext2_lock_set ls = {0};
    struct ext2_inode in;
    ext2_lock_inode_add(fs, n->ino, &ls);
    int rc = ext2_read_inode(fs, n->ino, &in);
    if (rc) goto out;
    in.i_mode = (u16)((in.i_mode & EXT2_S_IFMT) | (mode & 07777));
    in.i_ctime = now_secs();
    rc = ext2_write_inode(fs, n->ino, &in);
out:
    rc = ext2_finish(fs, rc);
    ext2_unlock_inodes(&ls);
    return rc;
}

/* chown(66)/fchown(67)/lchown(68): change owner and/or group, with
 * (u32)-1 meaning "leave it".  Changing either id clears the set-user-ID
 * and set-group-ID bits, the way Linux does for a non-root caller: a
 * handed-over file must not keep a privilege the new owner did not have. */
int ext2_chown(void *mnt, void *node, u32 uid, u32 gid)
{
    struct ext2_mount *fs = mnt;
    struct ext2_node *n = node;
    struct ext2_lock_set ls = {0};
    struct ext2_inode in;
    ext2_lock_inode_add(fs, n->ino, &ls);
    int rc = ext2_read_inode(fs, n->ino, &in);
    if (rc) goto out;
    if (uid != (u32)-1) in.i_uid = (u16)uid;
    if (gid != (u32)-1) in.i_gid = (u16)gid;
    in.i_mode &= (u16)~(04000 | 02000);
    in.i_ctime = now_secs();
    rc = ext2_write_inode(fs, n->ino, &in);
out:
    rc = ext2_finish(fs, rc);
    ext2_unlock_inodes(&ls);
    return rc;
}

