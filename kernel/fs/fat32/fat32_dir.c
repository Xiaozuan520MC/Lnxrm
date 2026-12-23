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

void fat_short_to_name(const u8 *sn, u8 ntres, char out[13])
{
    bool lower_base = (ntres & FAT_NTRES_LOWER_BASE) != 0;
    bool lower_ext = (ntres & FAT_NTRES_LOWER_EXT) != 0;
    u8 snbuf[11];
    if (sn[0] == 0x05) {
        memcpy(snbuf, sn, 11);
        snbuf[0] = 0xE5;
        sn = snbuf;
    }
    int o = 0;
    for (int i = 0; i < 8 && sn[i] != ' '; i++)
        out[o++] = lower_base ? ascii_tolower((char)sn[i]) : (char)sn[i];
    for (int i = 8; i < 11 && sn[i] != ' '; i++) {
        if (i == 8) out[o++] = '.';
        out[o++] = lower_ext ? ascii_tolower((char)sn[i]) : (char)sn[i];
    }
    out[o] = 0;
}

bool fat_name_eq_short(const char *want, const struct fat_dirent *e)
{
    u8 s[11];
    name_to_short(want, s);
    u8 a[11];
    for (int i = 0; i < 11; i++)
        a[i] = (u8)ascii_toupper((char)e->name[i]);
    return fat_alias_eq(a, s);
}

#define LFN_SEQ_MAX 20 /* FAT caps a long name at 20 * 13 = 260 chars */
struct lfn_state {
    char longname[261];
    int total;    /* seq of the marked record == number of pieces */
    int expect;   /* seq number the next unmarked record must carry */
    int name_end; /* highest byte written: the real name length */
    u8 sum;       /* alias checksum every record of the run must carry */
};

static void lfn_reset(struct lfn_state *lf)
{
    memset(lf->longname, 0, sizeof(lf->longname));
    lf->total = 0;
    lf->expect = 0;
    lf->name_end = 0;
    lf->sum = 0;
}

struct dir_scan {
    struct fat_mount *m;
    u8 *buf;
    struct lfn_state lf;
    dirent_cb cb;
    void *ctx;
    u32 eps; /* dirents per sector */
};

static void lfn_record(struct lfn_state *lf, const u8 *raw)
{
    int seq = raw[0] & 0x1F;
    bool marked = (raw[0] & 0x40) != 0;

    if (marked) {
        if (lf->total) lfn_reset(lf);
        if (seq >= 1 && seq <= LFN_SEQ_MAX) {
            lf->total = seq;
            lf->expect = seq - 1;
            lf->sum = raw[13];
        }
    } else {
        if (!lf->total || seq < 1 || seq != lf->expect || lf->sum != raw[13]) {
            lfn_reset(lf);
            return;
        }
        lf->expect = seq - 1;
    }
    if (!lf->total) return;

    char piece[14];
    int pi = 0;
    static const int poff[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    for (int k = 0; k < 13; k++) {
        u16 chr = (u16)(raw[poff[k]] | (raw[poff[k] + 1] << 8));
        if (chr == 0xFFFF || chr == 0) break;
        piece[pi++] = (char)chr;
    }
    piece[pi] = 0;

    size_t base = (size_t)(seq - 1) * 13;
    if (base + pi >= sizeof(lf->longname)) {
        lfn_reset(lf); /* longer than the buffer: use the alias */
        return;
    }
    memcpy(&lf->longname[base], piece, pi);
    if ((int)(base + pi) > lf->name_end) lf->name_end = (int)(base + pi);
}

static const char *fat_entry_name(const struct fat_dirent *e,
                                  const struct lfn_state *lf,
                                  char shortn[13], char assembled[261])
{
    fat_short_to_name(e->name, e->ntres, shortn);
    if (lf->total && lf->expect == 0 && lf->name_end > 0 &&
        lf->sum == fat_lfn_checksum(e->name)) {
        memcpy(assembled, lf->longname, (size_t)lf->name_end);
        assembled[lf->name_end] = 0;
        return assembled;
    }
    return shortn;
}

enum { DIR_SCAN_MORE = 0, DIR_SCAN_STOP = 1, DIR_SCAN_END = 2 };

static int dir_scan_cluster(struct dir_scan *s, u32 c, u32 from_sec,
                            u32 first_i)
{
    u64 clba = cluster_lba(s->m, c);
    for (u32 sec = from_sec; sec < s->m->sectors_per_cluster; sec++) {
        int rc = fat_read_sector(s->m, clba + sec, s->buf);
        if (rc) {
            fat_warn_io(s->m, "read dir", clba + sec);
            return rc;
        }
        for (u32 i = (sec == from_sec ? first_i : 0); i < s->eps; i++) {
            u32 off = (sec * s->eps + i) * DIRENT_SIZE;
            struct fat_dirent *e =
                (struct fat_dirent *)(s->buf + i * DIRENT_SIZE);
            if (e->name[0] == ENT_END) return DIR_SCAN_END;
            if (!entry_used(e)) {
                lfn_reset(&s->lf);
                continue;
            }
            if ((e->attr & ATTR_LFN) == ATTR_LFN) {
                lfn_record(&s->lf, (const u8 *)e);
                continue;
            }
            if (e->attr & ATTR_VOLUME) continue;

            char shortn[13];
            char assembled[261]; /* same bound as the piece buffer */
            const char *nm = fat_entry_name(e, &s->lf, shortn, assembled);
            lfn_reset(&s->lf);
            if (s->cb(nm, e, c, off, s->ctx)) return DIR_SCAN_STOP;
        }
    }
    return DIR_SCAN_MORE;
}

int fat_scan_dir_at(struct fat_mount *m, u32 dirclus, u64 resume, dirent_cb cb,
                    void *ctx)
{
    u8 *buf = cluster_buf_alloc(m);
    if (!buf) return LNXRM_ENOMEM; /* a dry heap ends the scan */

    struct dir_scan s;
    memset(&s, 0, sizeof s); /* a fresh LFN run, as lfn_reset() leaves it */
    s.m = m;
    s.buf = buf;
    s.cb = cb;
    s.ctx = ctx;
    s.eps = m->bytes_per_sector / DIRENT_SIZE;

    u32 start_clus = (u32)(resume >> 32);
    u32 start_off = (u32)resume;
    bool skipping = resume != DIRIT_START;

    int rc = 0;
    struct fat_chain ch;
    for (fat_chain_start(&ch, m, dirclus); fat_chain_more(&ch);
         fat_chain_advance(&ch)) {
        u32 from_sec = 0, first_i = 0;
        if (skipping) {
            if (ch.clus != start_clus) continue; /* O(1): no read, no scan */
            skipping = false;
            from_sec = start_off / m->bytes_per_sector; /* may be the end */
            first_i = (start_off % m->bytes_per_sector) / DIRENT_SIZE;
        }
        rc = dir_scan_cluster(&s, ch.clus, from_sec, first_i);
        if (rc == DIR_SCAN_END) {
            rc = 0; /* the terminator ended the directory, not an error */
            break;
        }
        if (rc) break; /* DIR_SCAN_STOP (1) or a negative errno */
    }

    kfree(buf);
    return rc;
}

int fat_scan_dir(struct fat_mount *m, u32 dirclus, dirent_cb cb, void *ctx)
{ return fat_scan_dir_at(m, dirclus, DIRIT_START, cb, ctx); }

int fat_scan_find_cb(const char *name, const struct fat_dirent *e, u32 dirclus, u32 off,
                     void *ctx)
{
    struct find_ctx *f = ctx;
    if (!strcasecmp(name, f->want) || fat_name_eq_short(f->want, e)) {
        f->found = *e;
        f->dirclus = dirclus;
        f->off = off;
        return 1;
    }
    return 0;
}

int fat_resolve_path(struct fat_mount *m, const char *path, struct resolve *r)
{
    memset(r, 0, sizeof(*r));
    r->dir_cluster = m->root_cluster;
    while (*path == '/') path++;
    if (!*path) return 1; /* root itself: no record, dir_cluster says home */

    char comp[56];
    const char *p = path;
    u32 cur = m->root_cluster;
    for (;;) {
        const char *sl = strchr(p, '/');
        size_t len = sl ? (size_t)(sl - p) : strlen(p);
        if (len >= sizeof(comp)) return 0;
        memcpy(comp, p, len);
        comp[len] = 0;
        bool last = !sl;

        struct find_ctx fc = {.want = comp};
        int rc = fat_scan_dir(m, cur, fat_scan_find_cb, &fc);
        if (rc < 0) return rc; /* I/O error: not "missing" */
        if (!rc) return 0;
        if (last) {
            r->de = fc.found;
            r->dir_cluster = cur;
            r->ent_clus = fc.dirclus;
            r->ent_off = fc.off;
            memcpy(r->name, comp, len + 1);
            r->found = true;
            return 1;
        }
        if (!(fc.found.attr & ATTR_DIR)) return 0;
        cur = ((u32)fc.found.fstclushi << 16) | fc.found.fstcluslo;
        p = sl + 1;
        while (*p == '/') p++;
        if (!*p) { /* trailing slash: it's this dir */
            r->de = fc.found;
            r->dir_cluster = cur;
            r->ent_clus = fc.dirclus;
            r->ent_off = fc.off;
            r->found = true;
            memcpy(r->name, comp, len + 1); /* terminator included */
            return 1;
        }
    }
}

struct iter_ctx {
    char name[56];
    u8 type;
    u64 ino;
    u32 dirclus, off; /* where the delivered record physically sits */
    bool hit;
};


static int scan_iter_cb(const char *name, const struct fat_dirent *e, u32 dirclus, u32 off,
                        void *v)
{
    struct iter_ctx *c = v;
    if (name[0] == '.') return 0;
    strncpy(c->name, name, sizeof(c->name) - 1);
    c->name[sizeof(c->name) - 1] = 0;
    c->type = (e->attr & ATTR_DIR) ? 4 : 8;
    c->ino = fat_ino(dirclus, off);
    c->dirclus = dirclus;
    c->off = off;
    c->hit = true;
    return 1;
}

int fat_dir_iter(struct dir_iter *it, struct dirent_out *d)
{
    struct fat_mount *m = it->mnt_data;
    struct resolve *r = it->node;
    u32 dc = ((u32)r->de.fstclushi << 16) | r->de.fstcluslo;
    u64 resume = it->cookie;

    if (resume == DIRIT_END) return 0;
    if (resume != DIRIT_START &&
        ((u32)resume % DIRENT_SIZE || (u32)resume > m->cluster_size)) {
        it->cookie = DIRIT_END;
        return 0;
    }

    struct iter_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    int rc = fat_scan_dir_at(m, dc, resume, scan_iter_cb, &ctx);
    if (rc < 0) return rc; /* I/O error, not "end of directory" */
    if (!ctx.hit) {
        it->cookie = DIRIT_END; /* walked the remainder: sticky end */
        return 0;
    }
    it->cookie = ((u64)ctx.dirclus << 32) | (ctx.off + DIRENT_SIZE);
    strncpy(d->name, ctx.name, sizeof(d->name) - 1);
    d->type = ctx.type;
    d->ino = ctx.ino;
    d->name[sizeof(d->name) - 1] = 0;
    return 1;
}

int fat32_getdent_impl(void *mnt, void *dirnode, u64 *cookie, struct dirent_out *d)
{
    struct dir_iter it = {.node = dirnode, .cookie = *cookie, .mnt_data = mnt};
    int r = fat_dir_iter(&it, d);
    *cookie = it.cookie;
    return r;
}
