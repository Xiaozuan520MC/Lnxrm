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
#include <sys/rtc.h>
#include <sys/sched.h>
#include <internal/ext2_internal.h>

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

    for (; lblk <= nblk; lblk++) {
        u32 pblk = 0;
        bool grown = (lblk >= nblk);
        bool fresh = false; /* the block was just taken: no entries yet */

        if (grown) {
            rc = ext2_bmap_alloc(fs, &in, lblk, &pblk);
            if (rc) { answer = rc; goto done; }
            fresh = true;
        } else {
            rc = ext2_bmap(fs, &in, lblk, &pblk);
            if (rc) { answer = rc; goto done; }
            if (!pblk) {
                rc = ext2_bmap_alloc(fs, &in, lblk, &pblk);
                if (rc) { answer = rc; goto done; }
                fresh = true;
            } else {
                rc = ext2_read_data_block(fs, pblk, buf);
                if (rc) { answer = rc; goto done; }
            }
        }
        if (fresh) {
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
                    in.i_size = (u64)(lblk + 1) * bs;
                    rc = ext2_write_inode(fs, dir_ino, &in);
                    if (rc) { answer = rc; goto done; }
                }
                answer = 0;
                goto done;
            }
            off += rec;
        }
    }

done:
    if (answer < 0 && in.i_blocks != blocks0) {
        if (in.i_size < (u64)(lblk + 1) * bs) in.i_size = (u64)(lblk + 1) * bs;
        ext2_write_inode(fs, dir_ino, &in);
    }
    kfree(buf);
    return answer;
}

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

int ext2_dir_make_empty(struct ext2_mount *fs, u32 dir_ino,
                               u32 parent_ino, struct ext2_inode *in)
{
    u32 bs = fs->block_size;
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
        ext2_block_free(fs, pblk);
        in->i_block[0] = 0;
        in->i_blocks -= fs->sectors_per_block;
        return rc;
    }
    in->i_size = bs;
    return 0;
}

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



int ext2_lookup(void *mnt, const char *path, struct vnode *out)
{
    struct ext2_mount *fs = mnt;
    u32 ino = 0;
    int rc = ext2_walk(fs, path, true, &ino);
    if (rc) return rc;
    return ext2_fill_vnode(fs, ino, out);
}

int ext2_lookup_nofollow(void *mnt, const char *path, struct vnode *out)
{
    struct ext2_mount *fs = mnt;
    u32 ino = 0;
    int rc = ext2_walk(fs, path, false, &ino);
    if (rc) return rc;
    return ext2_fill_vnode(fs, ino, out);
}

int ext2_getdent(void *mnt, void *dirnode, u64 *cookie, struct dirent_out *d)
{
    return ext2_getdent_impl(mnt, dirnode, cookie, d);
}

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

