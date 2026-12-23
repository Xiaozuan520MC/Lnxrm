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

#include <fs/ext2.h>
#include <sys/sched.h>
#include <internal/ext2_internal.h>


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
    rc = err ? (done ? (int)done : err) : (int)done;
out:
    return rc;
}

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

u64 ext2_freespace(void *mnt)
{
    struct ext2_mount *fs = mnt;
    return (u64)__atomic_load_n(&fs->free_blocks, __ATOMIC_RELAXED) * fs->block_size;
}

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

