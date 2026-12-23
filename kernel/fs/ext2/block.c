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
#include <sys/percpu.h> /* this_cpu_data(): the per-CPU group hint */

static u32 group_start(const struct ext2_mount *fs, u32 g)
{
    return fs->first_data_block + g * fs->blocks_per_group;
}

static u32 group_end(const struct ext2_mount *fs, u32 g)
{
    u64 end = (u64)group_start(fs, g) + fs->blocks_per_group;
    return end > fs->blocks_count ? fs->blocks_count : (u32)end;
}

static u32 group_of(const struct ext2_mount *fs, u32 blk)
{
    if (blk < fs->first_data_block) return fs->groups;
    u32 g = (blk - fs->first_data_block) / fs->blocks_per_group;
    return g < fs->groups ? g : fs->groups;
}

/* ---- physical block I/O ------------------------------------------------ */

int ext2_read_data_block(struct ext2_mount *fs, u32 blk, void *buf)
{
    if (blk < fs->first_data_block || blk >= fs->blocks_count) {
        kprintf("[ext2] block %u beyond the volume (%u blocks), read refused\n",
                blk, fs->blocks_count);
        return LNXRM_EIO;
    }
    u64 lba = (u64)blk * fs->sectors_per_block;
    if (blk_io_read(fs->dev, lba, fs->sectors_per_block, buf))
        return LNXRM_EIO;
    return 0;
}

int ext2_write_data_block(struct ext2_mount *fs, u32 blk, const void *buf)
{
    if (blk < fs->first_data_block || blk >= fs->blocks_count) {
        kprintf("[ext2] block %u beyond the volume (%u blocks), write refused\n",
                blk, fs->blocks_count);
        return LNXRM_EIO;
    }
    u64 lba = (u64)blk * fs->sectors_per_block;
    if (blk_io_write(fs->dev, lba, fs->sectors_per_block, buf))
        return LNXRM_EIO;
    return 0;
}

/* ---- block bitmap ------------------------------------------------------ */

int ext2_block_alloc(struct ext2_mount *fs, u32 *out)
{
    if (!fs->groups) return LNXRM_ENOSPC;
    u8 *bm = (u8 *)kmalloc(fs->block_size);
    if (!bm) return LNXRM_ENOMEM;

    u32 start = 0;
    struct cpu_info *ci = this_cpu_data();
    if (ci) start = ci->id % fs->groups;

    for (u32 k = 0; k < fs->groups; k++) {
        u32 g = (start + k) % fs->groups;
        if (!fs->gd[g].bg_free_blocks_count) continue;

        struct mutex *gm = ext2_group_mutex(fs, g);
        mutex_lock(gm);
        if (!fs->gd[g].bg_free_blocks_count) { mutex_unlock(gm); continue; }

        if (ext2_read_data_block(fs, fs->gd[g].bg_block_bitmap, bm)) {
            mutex_unlock(gm);
            kfree(bm);
            return LNXRM_EIO;
        }
        u32 first = group_start(fs, g);
        u32 last = group_end(fs, g);
        for (u32 blk = first; blk < last; blk++) {
            u32 bit = blk - first;
            if (bm[bit >> 3] & (u8)(1u << (bit & 7))) continue;

            bm[bit >> 3] |= (u8)(1u << (bit & 7));
            if (ext2_write_data_block(fs, fs->gd[g].bg_block_bitmap, bm)) {
                mutex_unlock(gm);
                kfree(bm);
                return LNXRM_EIO;
            }
            ext2_gd_account(fs, g, -1, 0, 0);

            memset(bm, 0, fs->block_size);
            int rc = ext2_write_data_block(fs, blk, bm);
            mutex_unlock(gm);
            kfree(bm);
            if (rc) return LNXRM_EIO;
            *out = blk;
            return 0;
        }
        mutex_unlock(gm);
    }
    kfree(bm);
    return LNXRM_ENOSPC;
}

void ext2_block_free(struct ext2_mount *fs, u32 blk)
{
    u32 g = group_of(fs, blk);
    if (g >= fs->groups) return;
    if (blk < group_start(fs, g) || blk >= group_end(fs, g)) return;

    u8 *bm = (u8 *)kmalloc(fs->block_size);
    if (!bm) {
        kprintf("[ext2] block %u free skipped: out of memory\n", blk);
        return;
    }
    struct mutex *gm = ext2_group_mutex(fs, g);
    mutex_lock(gm);
    if (ext2_read_data_block(fs, fs->gd[g].bg_block_bitmap, bm)) {
        kprintf("[ext2] block %u free skipped: bitmap unreadable\n", blk);
        mutex_unlock(gm);
        kfree(bm);
        return;
    }
    u32 bit = blk - group_start(fs, g);
    if (!(bm[bit >> 3] & (u8)(1u << (bit & 7)))) {
        mutex_unlock(gm);
        kfree(bm); /* already free: nothing to move */
        return;
    }
    bm[bit >> 3] &= (u8)~(1u << (bit & 7));
    if (ext2_write_data_block(fs, fs->gd[g].bg_block_bitmap, bm)) {
        kprintf("[ext2] block %u free skipped: bitmap unwritable\n", blk);
        mutex_unlock(gm);
        kfree(bm);
        return;
    }
    ext2_gd_account(fs, g, +1, 0, 0);
    mutex_unlock(gm);
    kfree(bm);
}


int ext2_bmap(struct ext2_mount *fs, const struct ext2_inode *in, u32 lblk, u32 *pblk)
{
    u32 per = fs->block_size / 4; /* u32 entries per indirect block */
    *pblk = 0;

    if (lblk < 12) {
        *pblk = in->i_block[lblk];
        return 0;
    }
    lblk -= 12;

    if (lblk < per) {
        if (!in->i_block[12]) return 0; /* hole */
        u32 *tab = (u32 *)kmalloc(fs->block_size);
        if (!tab) return LNXRM_ENOMEM;
        int rc = ext2_read_data_block(fs, in->i_block[12], tab);
        if (!rc) *pblk = tab[lblk];
        kfree(tab);
        return rc;
    }
    lblk -= per;

    if ((u64)lblk >= (u64)per * per) return LNXRM_EIO;
    if (!in->i_block[13]) return 0; /* hole */

    u32 *tab = (u32 *)kmalloc(fs->block_size);
    if (!tab) return LNXRM_ENOMEM;
    int rc = ext2_read_data_block(fs, in->i_block[13], tab);
    if (!rc) {
        u32 l2 = tab[lblk / per];
        if (!l2) { /* hole at the second level */
            kfree(tab);
            return 0;
        }
        rc = ext2_read_data_block(fs, l2, tab);
        if (!rc) *pblk = tab[lblk % per];
    }
    kfree(tab);
    return rc;
}

int ext2_bmap_alloc(struct ext2_mount *fs, struct ext2_inode *in, u32 lblk, u32 *pblk)
{
    u32 per = fs->block_size / 4;
    u32 spb = fs->sectors_per_block; /* one block, in the i_blocks unit */

    if (lblk < 12) {
        if (!in->i_block[lblk]) {
            int rc = ext2_block_alloc(fs, &in->i_block[lblk]);
            if (rc) return rc;
            in->i_blocks += spb;
        }
        *pblk = in->i_block[lblk];
        return 0;
    }
    lblk -= 12;

    if (lblk < per) {
        if (!in->i_block[12]) {
            int rc = ext2_block_alloc(fs, &in->i_block[12]);
            if (rc) return rc;
            in->i_blocks += spb;
        }
        u32 *tab = (u32 *)kmalloc(fs->block_size);
        if (!tab) return LNXRM_ENOMEM;
        int rc = ext2_read_data_block(fs, in->i_block[12], tab);
        if (!rc && !tab[lblk]) {
            u32 nb = 0;
            rc = ext2_block_alloc(fs, &nb);
            if (!rc) {
                tab[lblk] = nb;
                in->i_blocks += spb;
                rc = ext2_write_data_block(fs, in->i_block[12], tab);
            }
        }
        if (!rc) *pblk = tab[lblk];
        kfree(tab);
        return rc;
    }
    lblk -= per;

    if ((u64)lblk >= (u64)per * per) return LNXRM_EIO;
    u32 i1 = lblk / per, i2 = lblk % per;

    if (!in->i_block[13]) {
        int rc = ext2_block_alloc(fs, &in->i_block[13]);
        if (rc) return rc;
        in->i_blocks += spb;
    }
    u32 *tab = (u32 *)kmalloc(fs->block_size);
    if (!tab) return LNXRM_ENOMEM;

    int rc = ext2_read_data_block(fs, in->i_block[13], tab);
    if (!rc && !tab[i1]) {
        u32 nb = 0;
        rc = ext2_block_alloc(fs, &nb);
        if (!rc) {
            tab[i1] = nb;
            in->i_blocks += spb;
            rc = ext2_write_data_block(fs, in->i_block[13], tab);
        }
    }
    u32 l2 = rc ? 0 : tab[i1];
    if (!rc) {
        rc = ext2_read_data_block(fs, l2, tab);
        if (!rc && !tab[i2]) {
            u32 nb = 0;
            rc = ext2_block_alloc(fs, &nb);
            if (!rc) {
                tab[i2] = nb;
                in->i_blocks += spb;
                rc = ext2_write_data_block(fs, l2, tab);
            }
        }
        if (!rc) *pblk = tab[i2];
    }
    kfree(tab);
    return rc;
}

static int free_from(struct ext2_mount *fs, u32 *slot, u32 keep, int depth, u32 base)
{
    u32 tab = *slot;
    u32 per = fs->block_size / 4;
    u32 span = 1; /* logical blocks covered by one entry at this level */
    for (int i = 0; i < depth; i++) span *= per;

    u32 first = 0;
    bool straddle = false;
    if (keep > base) {
        u32 off = keep - base;
        first = off / span;
        straddle = (off % span) != 0;
        if (first >= per) return 0; /* the whole table maps below `keep` */
    }

    u32 *buf = (u32 *)kmalloc(fs->block_size);
    if (!buf) return LNXRM_ENOMEM;
    int rc = ext2_read_data_block(fs, tab, buf);
    if (rc) {
        kfree(buf);
        return rc;
    }

    int freed = 0;
    for (u32 i = first; i < per; i++) {
        if (!buf[i]) continue;
        if (!depth) {
            ext2_block_free(fs, buf[i]);
            buf[i] = 0;
            freed++;
            continue;
        }
        bool keep_table = straddle && i == first;
        int r = free_from(fs, &buf[i], keep_table ? keep : 0, depth - 1,
                          base + i * span);
        if (r < 0) {
            kfree(buf);
            return r;
        }
        freed += r; /* a released sub-table already counted itself */
    }

    /* The table survives only if it still names something. */
    bool alive = false;
    for (u32 i = 0; i < per; i++) {
        if (buf[i]) { alive = true; break; }
    }
    if (alive) {
        rc = ext2_write_data_block(fs, tab, buf);
    } else {
        ext2_block_free(fs, tab);
        *slot = 0;
        freed++;
    }
    kfree(buf);
    return rc < 0 ? rc : freed;
}

int ext2_truncate_blocks(struct ext2_mount *fs, struct ext2_inode *in, u32 keep_lblk)
{
    u32 per = fs->block_size / 4;
    u32 spb = fs->sectors_per_block;
    int freed = 0;
    int r;

    /* Direct blocks: logical 0..11, no table in between. */
    u32 dstart = keep_lblk < 12 ? keep_lblk : 12;
    for (u32 i = dstart; i < 12; i++) {
        if (!in->i_block[i]) continue;
        ext2_block_free(fs, in->i_block[i]);
        in->i_block[i] = 0;
        in->i_blocks -= spb;
        freed++;
    }

    if (in->i_block[12]) {
        r = free_from(fs, &in->i_block[12], keep_lblk, 0, 12);
        if (r < 0) return r;
        freed += r;
        in->i_blocks -= (u32)r * spb;
    }
    if (in->i_block[13]) {
        r = free_from(fs, &in->i_block[13], keep_lblk, 1, 12 + per);
        if (r < 0) return r;
        freed += r;
        in->i_blocks -= (u32)r * spb;
    }
    if (in->i_block[14]) {
        r = free_from(fs, &in->i_block[14], keep_lblk, 2, 12 + per + per * per);
        if (r < 0) return r;
        freed += r;
        in->i_blocks -= (u32)r * spb;
    }

    return freed;
}
