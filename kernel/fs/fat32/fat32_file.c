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

int fat_lookup_impl(void *mnt, const char *path, struct vnode *out)
{
    struct fat_mount *m = mnt;
    struct resolve r;
    while (*path == '/') path++;
    if (!*path) {
        out->type = V_DIR;
        out->size = 0;
        out->ino = 0; /* no directory record backs a mount root */
        out->ro = false;
        out->uid = m->m_uid;
        out->gid = m->m_gid;
        out->mode = LNXRM_S_IFDIR | 0777;
        out->ops = &fat32_ops;
        out->mnt_data = mnt; /* the mount, not a placeholder */
        out->fs_data = kmalloc(sizeof(struct resolve));
        if (!out->fs_data) return LNXRM_ENOMEM; /* NULL is real now */
        memset(out->fs_data, 0, sizeof(struct resolve));
        ((struct resolve *)out->fs_data)->dir_cluster = m->root_cluster;
        ((struct resolve *)out->fs_data)->de.attr = ATTR_DIR;
        ((struct resolve *)out->fs_data)->de.fstcluslo = m->root_cluster & 0xFFFF;
        ((struct resolve *)out->fs_data)->de.fstclushi = m->root_cluster >> 16;
        return 0;
    }
    int rc = fat_resolve_path(m, path, &r);
    if (rc < 0) return rc; /* an unreadable directory is EIO */
    if (!r.found) return LNXRM_EFAIL;
    out->fs_data = kmalloc(sizeof(struct resolve));
    if (!out->fs_data) return LNXRM_ENOMEM;
    memcpy(out->fs_data, &r, sizeof(r));
    out->ops = &fat32_ops;
    out->mnt_data = (void *)1;
    out->ino = fat_ino(r.ent_clus, r.ent_off);
    out->ro = (r.de.attr & ATTR_READONLY) != 0;
    out->uid = m->m_uid;
    out->gid = m->m_gid;
    if (r.de.attr & ATTR_DIR) {
        out->type = V_DIR;
        out->size = 0;
        out->mode = LNXRM_S_IFDIR | (out->ro ? 0555 : 0777);
    } else {
        out->type = V_REG;
        out->size = r.de.filesize;
        out->mode = LNXRM_S_IFREG | (out->ro ? 0444 : 0666);
    }
    return 0;
}

int fat_read_impl(void *mnt, void *node, u64 off, void *ubuf, size_t n)
{
    struct fat_mount *m = mnt;
    struct resolve *r = node;
    if (r->de.attr & ATTR_DIR) return LNXRM_EFAIL;

    if (!ubuf && n > 0) return LNXRM_EFAIL;

    u32 clus = ((u32)r->de.fstclushi << 16) | r->de.fstcluslo;
    u64 size = r->de.filesize;
    if (off >= size) return 0;
    if (off + n > size) n = size - off;

    if (n > 1024 * 1024) /* Max 1MB per read */
        n = 1024 * 1024;

    u8 tmp[512];
    u64 done = 0;
    u64 skip = off;
    struct fat_chain ch;
    fat_chain_start(&ch, m, clus);
    while (skip >= m->cluster_size && fat_chain_more(&ch)) {
        skip -= m->cluster_size;
        fat_chain_advance(&ch);
    }
    u32 in_clus = skip % m->cluster_size;
    while (done < n && fat_chain_more(&ch)) {
        clus = ch.clus;
        u64 sec_off = in_clus % m->bytes_per_sector;
        u64 chunk = MIN(n - done, m->bytes_per_sector - sec_off);

        u64 lba = cluster_lba(m, clus) + in_clus / m->bytes_per_sector;
        if (fat_read_sector(m, lba, tmp)) {
            fat_warn_io(m, "read data", lba);
            return done ? (int)done : LNXRM_EIO;
        }
        memcpy((u8 *)ubuf + done, tmp + sec_off, chunk);
        done += chunk;
        in_clus += chunk;
        if (in_clus >= m->cluster_size) {
            in_clus = 0;
            fat_chain_advance(&ch);
        }
    }
    return done;
}

static u32 alloc_chain(struct fat_mount *m, u32 first, u64 need_bytes, int *rc, u32 *grown,
                       u32 *tail, u32 *tail_old)
{
    if (need_bytes > fat_chain_cap_bytes(m)) {
            *rc = LNXRM_ENOSPC;
        return 0;
    }
    u32 nclus = (u32)((need_bytes + m->cluster_size - 1) / m->cluster_size);
    u32 head = first, prev = 0, cnt = 0;
    *rc = 0;
    *grown = 0;
    *tail = 0;
    *tail_old = 0;

    if (first && cluster_is_eoc(first))
        ;
    else if (first) {
        struct fat_chain ch;
        fat_chain_start(&ch, m, first);
        while (fat_chain_more(&ch)) {
            prev = ch.clus;
            fat_chain_advance(&ch);
            cnt++;
        }
        if (prev) *tail_old = fat_entry_get(m, prev);
    } else
        cnt = 0; /* fresh chain */

    while (cnt < nclus) {
        u32 nc = fat_find_free_cluster(m);
        if (!nc) {
            *rc = LNXRM_ENOSPC;
            return 0; /* disk full */
        }
        if (fat_set_entry(m, nc, 0x0FFFFFFF)) {
                *rc = LNXRM_EIO;
            return 0;
        }
        if (!*grown) {
            *grown = nc;
            *tail = prev;
        }
        if (prev) {
            if (fat_set_entry(m, prev, nc)) {
                *rc = LNXRM_EIO;
                return 0;
            }
        } else
            head = nc;
        prev = nc;
        cnt++;
    }
    return head;
}

static void rollback_growth(struct fat_mount *m, u32 grown, u32 tail, u32 tail_old)
{
    if (!grown) return;
    if (tail) fat_set_entry(m, tail, tail_old);
    struct fat_chain ch;
    for (fat_chain_start(&ch, m, grown); fat_chain_more(&ch);) {
        u32 clus = ch.clus;
        fat_chain_advance(&ch); /* next hop must be read before this one is freed */
        fat_set_entry(m, clus, 0);
    }
}

static int dirent_writeback_at(struct fat_mount *m, const struct resolve *r, bool trunc)
{
    if (r->ent_clus < 2 || r->ent_off >= m->cluster_size) {
        kprintf("[fat32] open file without a dirent position: write refused\n");
        return LNXRM_EIO;
    }
    u64 lba = cluster_lba(m, r->ent_clus) + r->ent_off / m->bytes_per_sector;
    u32 doff = r->ent_off % m->bytes_per_sector;
    u8 buf[512];
    if (fat_read_sector(m, lba, buf)) {
        fat_warn_io(m, "read dir", lba);
        return LNXRM_EIO;
    }
    struct fat_dirent *e = (struct fat_dirent *)(buf + doff);
    if (!entry_used(e) || memcmp(e->name, r->de.name, 11) ||
        e->crttime != r->de.crttime || e->crtdate != r->de.crtdate ||
        e->crttenth != r->de.crttenth) {
        kprintf("[fat32] record under an open file is not the one that was "
                "resolved (renamed, unlinked or re-created), LBA %llu: write refused\n",
                lba);
        return LNXRM_EIO;
    }
    if (trunc) {
        e->filesize = 0;
        e->fstclushi = 0;
        e->fstcluslo = 0;
    } else {
        e->filesize = r->de.filesize;
        e->fstclushi = r->de.fstclushi;
        e->fstcluslo = r->de.fstcluslo;
    }
    e->attr |= ATTR_ARCHIVE;
    if (fat_write_sector(m, lba, buf)) {
        fat_warn_io(m, "write dir", lba);
        return LNXRM_EIO;
    }
    return 0;
}

int fat_write_impl(void *mnt, void *node, u64 off, const void *buf, size_t n)
{
    struct fat_mount *m = mnt;
    struct resolve *r = node;
    if (r->de.attr & ATTR_DIR) return LNXRM_EFAIL;
    if (!buf && !n) {
        u32 first = ((u32)r->de.fstclushi << 16) | r->de.fstcluslo;
        int rc = dirent_writeback_at(m, r, true);
        if (rc) return rc;
        rc = fat_free_chain(m, first); /* record already emptied: clusters leak */
        if (rc) return rc;
        r->de.filesize = 0;
        r->de.fstclushi = 0;
        r->de.fstcluslo = 0;
        return 0;
    }

    if (!buf && n > 0) return LNXRM_EFAIL;

    if (n == 0) return 0;

    if (n > 1024 * 1024) /* Max 1MB per write */
        n = 1024 * 1024;

    u32 clus = ((u32)r->de.fstclushi << 16) | r->de.fstcluslo;
    u64 end = off + n; /* unsigned wrap is defined; caught next */
    if (end < off) return LNXRM_ENOSPC;
    u64 need = MAX(end, r->de.filesize);
    u32 old_hi = r->de.fstclushi, old_lo = r->de.fstcluslo;
    u64 old_size = r->de.filesize;
    u32 grown = 0, tail = 0, tail_old = 0;
    int rc = 0;
    clus = alloc_chain(m, clus, need, &rc, &grown, &tail, &tail_old);
    if (!clus) return rc ? rc : LNXRM_EIO;
    r->de.fstclushi = clus >> 16;
    r->de.fstcluslo = clus & 0xFFFF;

    u64 done = 0;
    u64 skip = off;
    u32 c = clus;
    struct fat_chain ch;
    fat_chain_start(&ch, m, c);
    while (skip >= m->cluster_size && fat_chain_more(&ch)) {
        skip -= m->cluster_size;
        fat_chain_advance(&ch);
    }
    u32 in_clus = skip % m->cluster_size;
    u8 tmp[512];
    while (done < n && fat_chain_more(&ch)) {
        c = ch.clus;
        u64 lba = cluster_lba(m, c) + in_clus / m->bytes_per_sector;
        u64 sec_off = in_clus % m->bytes_per_sector;
        u64 chunk = MIN(n - done, m->bytes_per_sector - sec_off);

        if (fat_read_sector(m, lba, tmp)) {
            fat_warn_io(m, "read data", lba);
            rc = LNXRM_EIO;
            break;
        }
        memcpy(tmp + sec_off, (const u8 *)buf + done, chunk);
        if (fat_write_sector_raw(m, lba, tmp)) {
            fat_warn_io(m, "write data", lba);
            rc = LNXRM_EIO;
            break;
        }

        done += chunk;
        in_clus += chunk;
        if (in_clus >= m->cluster_size) {
            in_clus = 0;
            fat_chain_advance(&ch);
        }
    }

    if (rc) {
        rollback_growth(m, grown, tail, tail_old);
        r->de.fstclushi = old_hi;
        r->de.fstcluslo = old_lo;
        return rc;
    }

    if (off + done > r->de.filesize) r->de.filesize = off + done;

    int prc = dirent_writeback_at(m, r, false);
    if (prc) {
        rollback_growth(m, grown, tail, tail_old);
        r->de.fstclushi = old_hi;
        r->de.fstcluslo = old_lo;
        r->de.filesize = old_size;
        return prc;
    }
    return (int)done;
}

u64 fat_size_impl(void *mnt, void *node)
{
    struct fat_mount *m = mnt;
    struct resolve *r = node;
    u8 buf[512];
    u64 lba = cluster_lba(m, r->ent_clus) + r->ent_off / m->bytes_per_sector;
    if (fat_read_sector(m, lba, buf)) return r->de.filesize;
    struct fat_dirent *e = (struct fat_dirent *)(buf + r->ent_off % m->bytes_per_sector);
    return e->filesize;
}

void fat_close_node_impl(void *mnt, void *node)
{
    (void)mnt;
    kfree(node);
}
