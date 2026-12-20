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

/* ext2 names and directory entries: path resolution, dir-record editing,
 * create/mkdir/unlink/rmdir/rename/link/symlink.  Split out of ext2.c; the
 * shared helpers (now_secs, fill_vnode, finish, ...) live in ext2.c and are
 * declared in ext2_internal.h. */
#include <fs/ext2.h>
#include <sys/rtc.h>
#include <sys/sched.h>
#include <internal/ext2_internal.h>

/* Step a directory's i_links_count by `delta`.  Every subdirectory is one
 * link on its parent -- the child's ".." -- and e2fsck derives a directory's
 * expected count from the tree, so an mkdir/rmdir/rename that did not move
 * it would leave the volume disagreeing with itself. */
int ext2_dir_link(struct ext2_mount *fs, u32 dir_ino, int delta)
{
    struct ext2_inode in;
    int rc = ext2_read_inode(fs, dir_ino, &in);
    if (rc) return rc;
    if (delta > 0) {
        in.i_links_count = (u16)(in.i_links_count + delta);
    } else if (in.i_links_count) {
        in.i_links_count = (u16)(in.i_links_count + delta);
    } else {
        return 0; /* already at 0: not wrapping to 65535 */
    }
    in.i_mtime = now_secs();
    return ext2_write_inode(fs, dir_ino, &in);
}

/* Point a directory's ".." record at `parent` -- the one field that has to
 * follow a directory when rename() carries it to another parent. */
int ext2_dir_set_dotdot(struct ext2_mount *fs, u32 dir_ino, u32 parent)
{
    struct ext2_inode in;
    int rc = ext2_read_inode(fs, dir_ino, &in);
    if (rc) return rc;
    if ((in.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return LNXRM_ENOTDIR;
    if (!in.i_size) return LNXRM_EIO; /* a directory with no ".." to move */

    u32 bs = fs->block_size;
    u32 pblk = 0;
    rc = ext2_bmap(fs, &in, 0, &pblk);
    if (rc) return rc;
    if (!pblk) return LNXRM_EIO;

    u8 *buf = (u8 *)kmalloc(bs);
    if (!buf) return LNXRM_ENOMEM;
    rc = ext2_read_data_block(fs, pblk, buf);
    if (rc) { kfree(buf); return rc; }

    int answer = LNXRM_EIO;
    u32 off = 0;
    while (off + 8 <= bs) {
        u32 dino;
        u16 rec;
        u32 nl = buf[off + 6];
        memcpy(&dino, buf + off, 4);
        memcpy(&rec, buf + off + 4, 2);
        if (rec < 8 || (rec & 3) || (u32)off + rec > bs ||
            EXT2_DIR_REC_LEN(nl) > rec) {
            kprintf("[ext2] directory inode %u: rec_len %u invalid at offset %u, \"..\" not moved\n",
                    dir_ino, rec, off);
            break;
        }
        if (dino && name_is(buf + off + 8, nl, "..", 2)) {
            memcpy(buf + off, &parent, 4);
            answer = ext2_write_data_block(fs, pblk, buf);
            break;
        }
        off += rec;
    }
    kfree(buf);
    return answer;
}

/* ======================= reading a directory ======================= */

/* Find `name` inside directory `dir_ino`.
 * 0 = found (in *out_ino / *out_ft / *out_off), LNXRM_ENOENT = not there,
 * negative = the directory itself would not answer.  `out_*` may be NULL. */
int ext2_dir_find(struct ext2_mount *fs, u32 dir_ino, const char *name,
                         u32 nlen, u32 *out_ino, u8 *out_ft, u64 *out_off)
{
    struct ext2_inode in;
    int rc = ext2_read_inode(fs, dir_ino, &in);
    if (rc) return rc;
    if ((in.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return LNXRM_ENOTDIR;

    u32 bs = fs->block_size;
    u8 *buf = (u8 *)kmalloc(bs);
    if (!buf) return LNXRM_ENOMEM;

    int answer = LNXRM_ENOENT;
    u32 nblk = in.i_size / bs;
    for (u32 lblk = 0; lblk < nblk; lblk++) {
        u32 pblk = 0;
        rc = ext2_bmap(fs, &in, lblk, &pblk);
        if (rc) { answer = rc; break; }
        if (!pblk) continue; /* hole: no entries to be found there */
        rc = ext2_read_data_block(fs, pblk, buf);
        if (rc) { answer = rc; break; }

        u32 off = 0;
        while (off + 8 <= bs) {
            u32 dino;
            u16 rec;
            u32 nlen_e = buf[off + 6];
            memcpy(&dino, buf + off, 4);
            memcpy(&rec, buf + off + 4, 2);
            /* The record has to be big enough for the name it claims, or the
             * comparison below would read past the record -- and, near the
             * end of the block, past the buffer. */
            if (rec < 8 || (rec & 3) || (u32)off + rec > bs ||
                EXT2_DIR_REC_LEN(nlen_e) > rec) {
                kprintf("[ext2] directory inode %u: rec_len %u invalid at offset %u, lookup stopped\n",
                        dir_ino, rec, off);
                answer = LNXRM_EIO;
                goto done;
            }
            if (dino && nlen_e == nlen && !memcmp(buf + off + 8, name, nlen)) {
                if (out_ino) *out_ino = dino;
                if (out_ft) *out_ft = buf[off + 7];
                if (out_off) *out_off = (u64)lblk * bs + off;
                answer = 0;
                goto done;
            }
            off += rec;
        }
    }
done:
    kfree(buf);
    return answer;
}

/* One readdir step.  `*cookie` is a byte offset into the directory, so a
 * later call resumes exactly where this one stopped; "." and ".." are not
 * reported (fat32_dir.c skips them too, and ls has no use for them).
 * Returns 1 = filled, 0 = the directory ended, negative = it died. */
int ext2_getdent_impl(void *mnt, void *node, u64 *cookie,
                             struct dirent_out *d)
{
    struct ext2_mount *fs = mnt;
    struct ext2_node *n = node;
    if (!n || !n->is_dir) return LNXRM_EINVAL;

    struct ext2_inode in;
    int rc = ext2_read_inode(fs, n->ino, &in);
    if (rc) return rc;

    u32 bs = fs->block_size;
    u64 size = in.i_size;
    u64 off = *cookie;
    u32 cur = (u32)-1;
    u8 *buf = (u8 *)kmalloc(bs);
    if (!buf) return LNXRM_ENOMEM;

    while (off < size) {
        u32 lblk = (u32)(off / bs);
        u32 boff = (u32)(off % bs);

        if (lblk != cur) {
            u32 pblk = 0;
            rc = ext2_bmap(fs, &in, lblk, &pblk);
            if (rc) goto out;
            if (!pblk) {           /* hole: an empty stretch of directory */
                off = (u64)(lblk + 1) * bs;
                continue;
            }
            rc = ext2_read_data_block(fs, pblk, buf);
            if (rc) goto out;
            cur = lblk;
        }
        if (boff + 8 > bs) {
            off = (u64)(lblk + 1) * bs;
            continue;
        }

        u32 dino;
        u16 rec;
        u8 nlen_e = buf[boff + 6];
        memcpy(&dino, buf + boff, 4);
        memcpy(&rec, buf + boff + 4, 2);

        /* A record that cannot describe itself stops the scan.  Saying so
         * and returning "end of directory" is deliberate: advancing by a
         * rec_len of 0 would spin forever, and an error would make readdir
         * fail after already handing out every good entry above. */
        if (rec < 8 || (rec & 3) || (u32)boff + rec > bs ||
            rec < EXT2_DIR_REC_LEN(nlen_e)) {
            kprintf("[ext2] directory inode %u: rec_len %u invalid at offset %llu, scan stopped\n",
                    n->ino, rec, (unsigned long long)off);
            rc = 0;
            goto out;
        }

        u64 next = off + rec;
        if (dino && nlen_e && !is_dot(buf + boff + 8, nlen_e) &&
            !is_dotdot(buf + boff + 8, nlen_e)) {
            memset(d, 0, sizeof(*d));
            u32 cp = (u32)nlen_e < (u32)sizeof(d->name) - 1 ? (u32)nlen_e
                                                            : (u32)sizeof(d->name) - 1;
            memcpy(d->name, buf + boff + 8, cp);
            d->name[cp] = 0;
            d->type = dt_of_ft(buf[boff + 7]);
            d->ino = dino;
            *cookie = next;
            kfree(buf);
            return 1;
        }
        off = next;
    }
    rc = 0;
out:
    *cookie = off;
    kfree(buf);
    return rc;
}

/* ======================= editing a directory ======================= */

/* Claim room for `name` in directory `dir_ino`, creating a new directory
 * block when the ones already there are full.  Mirrors ext2_add_link():
 * a free slot is taken whole, an occupied one is split when its slack
 * covers the new record, and a fresh block starts with one record whose
 * rec_len is the whole block. */
int ext2_dir_add(struct ext2_mount *fs, u32 dir_ino, const char *name,
                        u32 nlen, u32 child_ino, u8 ft)
{
    if (!nlen || nlen > 255) return LNXRM_ENAMETOOLONG;
    u32 reclen = EXT2_DIR_REC_LEN(nlen);

    struct ext2_inode in;
    int rc = ext2_read_inode(fs, dir_ino, &in);
    if (rc) return rc;
    if ((in.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return LNXRM_ENOTDIR;

    u32 bs = fs->block_size;
    u8 *buf = (u8 *)kmalloc(bs);
    if (!buf) return LNXRM_ENOMEM;

    u32 nblk = in.i_size / bs;
    u32 blocks0 = in.i_blocks; /* what the record already claimed, for below */
    int answer = LNXRM_ENOSPC; /* cleared only by a completed claim */
    u32 lblk = 0;

    /* Bounded by nblk: a block at or past i_size is always fresh and always
     * has room, so the loop can never need a second one of those. */
    for (; lblk <= nblk; lblk++) {
        u32 pblk = 0;
        bool grown = (lblk >= nblk);
        bool fresh = false; /* the block was just taken: no entries yet */

        if (grown) {
            /* Past the end of the directory: take a block and start it with
             * one free record spanning it, which is what ext2_add_link()
             * does when it walks off i_size. */
            rc = ext2_bmap_alloc(fs, &in, lblk, &pblk);
            if (rc) { answer = rc; goto done; }
            fresh = true;
        } else {
            rc = ext2_bmap(fs, &in, lblk, &pblk);
            if (rc) { answer = rc; goto done; }
            if (!pblk) {
                /* A hole the directory's i_size already spans.  The block is
                 * not optional: pblk would otherwise stay 0, and block 0 is
                 * where the superblock lives. */
                rc = ext2_bmap_alloc(fs, &in, lblk, &pblk);
                if (rc) { answer = rc; goto done; }
                fresh = true;
            } else {
                rc = ext2_read_data_block(fs, pblk, buf);
                if (rc) { answer = rc; goto done; }
            }
        }
        if (fresh) {
            /* A brand-new block starts as one free record spanning all of it:
             * rec_len at offset 4, inode left 0. */
            memset(buf, 0, bs);
            u16 whole = (u16)bs;
            memcpy(buf + 4, &whole, 2);
        }

        u32 off = 0;
        while (off + 8 <= bs) {
            u32 dino;
            u16 rec;
            u32 old_nl = buf[off + 6];
            memcpy(&dino, buf + off, 4);
            memcpy(&rec, buf + off + 4, 2);
            /* Enough room for the header, 4-byte aligned, inside the block,
             * and at least as long as the name already in it claims: the last
             * of those is what keeps the comparison below inside the record. */
            if (rec < 8 || (rec & 3) || (u32)off + rec > bs ||
                EXT2_DIR_REC_LEN(old_nl) > rec) {
                kprintf("[ext2] directory inode %u: rec_len %u invalid at offset %u, add refused\n",
                        dir_ino, rec, off);
                answer = LNXRM_EIO;
                goto done;
            }
            if (dino && old_nl == nlen && !memcmp(buf + off + 8, name, nlen)) {
                answer = LNXRM_EEXIST;
                goto done;
            }

            u32 need = EXT2_DIR_REC_LEN(old_nl);
            if ((!dino && rec >= reclen) || (u32)rec >= need + reclen) {
                u32 pos = off;
                u16 newrec = rec;
                if (dino) {
                    /* Split: the old entry keeps exactly what it needs and
                     * the newcomer takes the rest of the record. */
                    u16 keep = (u16)need;
                    memcpy(buf + off + 4, &keep, 2);
                    pos = off + need;
                    newrec = (u16)(rec - need);
                }
                u16 rl = newrec;
                memcpy(buf + pos, &child_ino, 4);
                memcpy(buf + pos + 4, &rl, 2);
                buf[pos + 6] = (u8)nlen;
                buf[pos + 7] = ft;
                memcpy(buf + pos + 8, name, nlen);

                rc = ext2_write_data_block(fs, pblk, buf);
                if (rc) { answer = rc; goto done; }
                if (grown) {
                    /* The directory just grew by one block; i_size is a
                     * whole number of blocks and e2fsck checks it. */
                    in.i_size = (u64)(lblk + 1) * bs;
                    rc = ext2_write_inode(fs, dir_ino, &in);
                    if (rc) { answer = rc; goto done; }
                }
                answer = 0;
                goto done;
            }
            off += rec;
        }
        /* A block with no room moves on to the next one; a fresh one never
         * gets here, its first record spans the whole block and claims. */
    }

done:
    /* Whatever the loop claimed has to be named by the record before this
     * returns, even on the way out with an error: a block the bitmap owns
     * that no inode points at is exactly what e2fsck reports.  Growing i_size
     * is part of that -- a claimed block past the end of the directory is
     * still a block the directory now owns. */
    if (answer < 0 && in.i_blocks != blocks0) {
        if (in.i_size < (u64)(lblk + 1) * bs) in.i_size = (u64)(lblk + 1) * bs;
        ext2_write_inode(fs, dir_ino, &in);
    }
    kfree(buf);
    return answer;
}

/* Unlink the record at byte offset `off`: its rec_len is folded into the
 * previous record of the same block (ext2_delete_entry()'s merge), which is
 * what keeps the chain landing exactly on the block's last byte. */
int ext2_dir_del_at(struct ext2_mount *fs, u32 dir_ino, u64 off)
{
    u32 bs = fs->block_size;
    u32 lblk = (u32)(off / bs);
    u32 boff = (u32)(off % bs);

    struct ext2_inode in;
    int rc = ext2_read_inode(fs, dir_ino, &in);
    if (rc) return rc;
    u32 pblk = 0;
    rc = ext2_bmap(fs, &in, lblk, &pblk);
    if (rc) return rc;
    if (!pblk) return LNXRM_EIO;

    u8 *buf = (u8 *)kmalloc(bs);
    if (!buf) return LNXRM_ENOMEM;
    rc = ext2_read_data_block(fs, pblk, buf);
    if (rc) { kfree(buf); return rc; }

    u16 rec;
    /* Bounds first: the header bytes are only read once boff+8 is known to
     * be inside the block. */
    if (boff + 8 > bs) {
        kprintf("[ext2] directory inode %u: offset %u past the block, delete refused\n",
                dir_ino, boff);
        kfree(buf);
        return LNXRM_EIO;
    }
    memcpy(&rec, buf + boff + 4, 2);
    if (rec < 8 || (rec & 3) || (u32)boff + rec > bs ||
        EXT2_DIR_REC_LEN(buf[boff + 6]) > rec) {
        kprintf("[ext2] directory inode %u: rec_len %u invalid at offset %u, delete refused\n",
                dir_ino, rec, boff);
        kfree(buf);
        return LNXRM_EIO;
    }

    u32 prev = 0;
    bool has_prev = false;
    for (u32 o = 0; o < boff;) {
        u16 r;
        memcpy(&r, buf + o + 4, 2);
        if (r < 8 || (u32)o + r > bs) {
            kfree(buf);
            return LNXRM_EIO;
        }
        prev = o;
        has_prev = true;
        o += r;
    }
    if (has_prev) {
        u16 merged = (u16)(boff + rec - prev);
        memcpy(buf + prev + 4, &merged, 2);
    }
    u32 zero = 0;
    memcpy(buf + boff, &zero, 4); /* inode 0 = the slot is free */

    rc = ext2_write_data_block(fs, pblk, buf);
    kfree(buf);
    return rc;
}

/* Point an EXISTING record at another inode (rename's replace half). */
int ext2_dir_set_at(struct ext2_mount *fs, u32 dir_ino, u64 off,
                           u32 child_ino, u8 ft)
{
    u32 bs = fs->block_size;
    u32 lblk = (u32)(off / bs);
    u32 boff = (u32)(off % bs);

    struct ext2_inode in;
    int rc = ext2_read_inode(fs, dir_ino, &in);
    if (rc) return rc;
    u32 pblk = 0;
    rc = ext2_bmap(fs, &in, lblk, &pblk);
    if (rc) return rc;
    if (!pblk) return LNXRM_EIO;

    u8 *buf = (u8 *)kmalloc(bs);
    if (!buf) return LNXRM_ENOMEM;
    rc = ext2_read_data_block(fs, pblk, buf);
    if (!rc) {
        /* Bounds first: the record header is read only once it is known to
         * be inside the block, the same order the other walkers use. */
        if (boff + 8 > bs) {
            rc = LNXRM_EIO;
        } else {
            u16 rec;
            memcpy(&rec, buf + boff + 4, 2);
            u32 nl = buf[boff + 6];
            if (rec < 8 || (rec & 3) || (u32)boff + rec > bs ||
                EXT2_DIR_REC_LEN(nl) > rec || !buf[boff]) {
                kprintf("[ext2] directory inode %u: rec_len %u invalid at offset %u, set refused\n",
                        dir_ino, rec, boff);
                rc = LNXRM_EIO;
            } else {
                memcpy(buf + boff, &child_ino, 4);
                buf[boff + 7] = ft;
                rc = ext2_write_data_block(fs, pblk, buf);
            }
        }
    }
    kfree(buf);
    return rc;
}

/* rmdir's emptiness test: only "." and ".." may remain.  A directory that
 * will not scan counts as not empty, because freeing it would be the worse
 * mistake (ext2_empty_dir() answers the same way on a read error). */
int ext2_dir_is_empty(struct ext2_mount *fs, u32 dir_ino)
{
    struct ext2_inode in;
    int rc = ext2_read_inode(fs, dir_ino, &in);
    if (rc) return rc;

    u32 bs = fs->block_size;
    u8 *buf = (u8 *)kmalloc(bs);
    if (!buf) return LNXRM_ENOMEM;

    int answer = 1;
    u32 nblk = in.i_size / bs;
    for (u32 lblk = 0; lblk < nblk && answer == 1; lblk++) {
        u32 pblk = 0;
        rc = ext2_bmap(fs, &in, lblk, &pblk);
        if (rc) { answer = rc; break; }
        if (!pblk) continue;
        rc = ext2_read_data_block(fs, pblk, buf);
        if (rc) { answer = rc; break; }

        u32 off = 0;
        while (off + 8 <= bs) {
            u32 dino;
            u16 rec;
            u32 nlen_e = buf[off + 6];
            memcpy(&dino, buf + off, 4);
            memcpy(&rec, buf + off + 4, 2);
            if (rec < 8 || (rec & 3) || (u32)off + rec > bs ||
                EXT2_DIR_REC_LEN(nlen_e) > rec) {
                answer = LNXRM_EIO;
                break;
            }
            if (dino && !is_dot(buf + off + 8, nlen_e) &&
                !is_dotdot(buf + off + 8, nlen_e)) {
                answer = 0;
                break;
            }
            off += rec;
        }
    }
    kfree(buf);
    return answer;
}

/* Lay out a new directory's first block: "." then "..", exactly as
 * ext2_make_empty() does -- 12 bytes for the first record, the rest of the
 * block for the second.  `in` is the not-yet-written inode; bmap_alloc()
 * charges the block into its i_blocks, and i_size becomes one block. */
int ext2_dir_make_empty(struct ext2_mount *fs, u32 dir_ino,
                               u32 parent_ino, struct ext2_inode *in)
{
    u32 bs = fs->block_size;
    /* The buffer is taken first: once the block below is claimed, every
     * remaining step has to be able to run, or the bitmap owns a block no
     * record will ever mention. */
    u8 *buf = (u8 *)kmalloc(bs);
    if (!buf) return LNXRM_ENOMEM;

    u32 pblk = 0;
    int rc = ext2_bmap_alloc(fs, in, 0, &pblk);
    if (rc) { kfree(buf); return rc; }
    memset(buf, 0, bs);

    u16 rec0 = (u16)EXT2_DIR_REC_LEN(1);
    u16 rec1 = (u16)(bs - EXT2_DIR_REC_LEN(1));
    memcpy(buf, &dir_ino, 4);
    memcpy(buf + 4, &rec0, 2);
    buf[6] = 1;
    buf[7] = EXT2_FT_DIR;
    buf[8] = '.';

    memcpy(buf + 12, &parent_ino, 4);
    memcpy(buf + 16, &rec1, 2);
    buf[18] = 2;
    buf[19] = EXT2_FT_DIR;
    buf[20] = '.';
    buf[21] = '.';

    rc = ext2_write_data_block(fs, pblk, buf);
    kfree(buf);
    if (rc) {
        /* Undo the claim: this block is in no record yet, so nothing else
         * is ever going to give it back. */
        ext2_block_free(fs, pblk);
        in->i_block[0] = 0;
        in->i_blocks -= fs->sectors_per_block;
        return rc;
    }
    in->i_size = bs;
    return 0;
}

/* Copy a symlink's target into `buf`, at most `cap` bytes, and report its
 * real length in *out_len.  ext2 has two on-disk shapes: a short target
 * lives in the inode's own i_block[] (i_blocks == 0), a longer one in a
 * data block.  A "fast" record claiming more than 60 bytes is corrupt --
 * a slow link always accounts its block -- so that is EIO, not a read. */
int ext2_symlink_target(struct ext2_mount *fs, const struct ext2_inode *in,
                               char *buf, size_t cap, u32 *out_len)
{
    if ((in->i_mode & EXT2_S_IFMT) != EXT2_S_IFLNK) return LNXRM_EINVAL;
    u32 len = in->i_size;
    size_t n = len < cap ? len : cap;
    *out_len = len;

    if (in->i_blocks == 0) {
        if (len > EXT2_SYMLINK_FAST) return LNXRM_EIO;
        memcpy(buf, in->i_block, n);
        return 0;
    }

    u32 bs = fs->block_size;
    u8 *tmp = (u8 *)kmalloc(bs);
    if (!tmp) return LNXRM_ENOMEM;
    size_t done = 0;
    int rc = 0;
    while (done < n) {
        u32 lblk = (u32)(done / bs);
        u32 boff = (u32)(done % bs);
        size_t chunk = bs - boff;
        if (chunk > n - done) chunk = n - done;
        u32 pblk = 0;
        rc = ext2_bmap(fs, in, lblk, &pblk);
        if (rc) break;
        if (!pblk) {
            memset(buf + done, 0, chunk);
        } else {
            rc = ext2_read_data_block(fs, pblk, tmp);
            if (rc) break;
            memcpy(buf + done, tmp + boff, chunk);
        }
        done += chunk;
    }
    kfree(tmp);
    return rc;
}


/* ======================= fs_ops callbacks ======================= */

/* read door: no ext2_fs_lock see the header comment. A lookup is a
 * chain of block reads and one kmalloc; nothing here is state another CPU
 * owns, so holding the mutation lock across it would only make a slow disk
 * stall the whole machine. */
int ext2_lookup(void *mnt, const char *path, struct vnode *out)
{
    struct ext2_mount *fs = mnt;
    u32 ino = 0;
    int rc = ext2_walk(fs, path, true, &ino);
    if (rc) return rc;
    return ext2_fill_vnode(fs, ino, out);
}

/* lstat/readlink's door: every component but the last follows a link; the
 * last one is the object being asked about. */
int ext2_lookup_nofollow(void *mnt, const char *path, struct vnode *out)
{
    struct ext2_mount *fs = mnt;
    u32 ino = 0;
    int rc = ext2_walk(fs, path, false, &ino);
    if (rc) return rc;
    return ext2_fill_vnode(fs, ino, out);
}

/* read door: the directory walk reads blocks; the cursor is the caller's
 * own `cookie`, so no lock. */
int ext2_getdent(void *mnt, void *dirnode, u64 *cookie, struct dirent_out *d)
{
    return ext2_getdent_impl(mnt, dirnode, cookie, d);
}

/* readlink(45)'s door.  The node came from lookup_nofollow, so it names the
 * link itself; the copy is truncated to `bufsz` (readlink has no
 * terminator and no "too small" error) while the return value stays the
 * full target length, which is what lets a caller detect truncation.
 * read door: inode + blocks only, no ext2_fs_lock. */
int ext2_readlink(void *mnt, void *node, char *buf, size_t bufsz)
{
    struct ext2_mount *fs = mnt;
    struct ext2_node *nd = node;
    if (!nd || !buf || !bufsz) return LNXRM_EINVAL;

    struct ext2_inode in;
    int rc = ext2_read_inode(fs, nd->ino, &in);
    if (rc) return rc;

    u32 len = 0;
    rc = ext2_symlink_target(fs, &in, buf, bufsz, &len);
    if (rc) return rc;
    return (int)(len < bufsz ? len : bufsz);
}

