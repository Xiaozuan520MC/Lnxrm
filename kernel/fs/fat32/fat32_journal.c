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

static inline void tx_write_begin(struct fat_mount *m)
{
    __sync_fetch_and_add(&m->tx_seq, 1); /* even -> odd */
    __sync_synchronize();
}

static inline void tx_write_end(struct fat_mount *m)
{
    __sync_synchronize();
    __sync_fetch_and_add(&m->tx_seq, 1); /* odd -> even */
}

#define JRN_REC_MAGIC 0x4C524E31u /* "LRN1" */

struct jrn_disk_rec {
    u32 magic;
    u32 seq; /* position within the transaction, 0-based */
    u64 lba; /* home LBA to write the following data sector at */
    u32 crc; /* CRC-32 of the data sector that follows */
    u32 pad;
};

static u32 jrn_crc(const void *buf, size_t len)
{
    const u8 *p = buf;
    u32 crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

static u32 jrn_super_crc(const struct jrn_super *s)
{ return jrn_crc(s, __builtin_offsetof(struct jrn_super, crc)); }

static bool jrn_direct(struct fat_mount *m, u64 lba)
{ return lba < m->data_start_lba; }

static int jrn_write_home(struct fat_mount *m, u64 lba, const void *data)
{
    if (!jrn_direct(m, lba)) {
        if (blk_cache_write(m->dev, lba, data)) {
            fat_warn_io(m, "journal apply", lba);
            return LNXRM_EIO;
        }
        return 0;
    }
    if (blk_io_write(m->dev, lba, 1, data)) {
        fat_warn_io(m, "journal apply", lba);
        return LNXRM_EIO;
    }
    if (lba >= m->reserved_sectors && lba < m->reserved_sectors + (u64)m->fatsz &&
        m->num_fats > 1) {
        if (blk_io_write(m->dev, lba + m->fatsz, 1, data)) {
            fat_warn_io(m, "journal apply FAT#2", lba + m->fatsz);
            return LNXRM_EIO;
        }
    }
    return 0;
}

static int jrn_apply(struct fat_mount *m, u32 from, u32 to)
{
    for (u32 i = from; i < to; i++) {
        int rc = jrn_write_home(m, m->tx_rec[i].lba, m->tx_rec[i].data);
        if (rc) return rc;
    }
    return 0;
}

/* --- on-disk superblock ------------------------------------------------- */

static int jrn_read_super(struct fat_mount *m, struct jrn_super *out)
{
    u8 sec[CACHE_SECTOR_SIZE];
    if (blk_io_read(m->dev, m->j_start, 1, sec)) return LNXRM_EIO;
    memcpy(out, sec, sizeof(*out));
    if (out->magic != JRN_MAGIC || out->version != JRN_VERSION) return LNXRM_EINVAL;
    if (out->crc != jrn_super_crc(out)) return LNXRM_EINVAL;
    if (out->nrec > JRN_RECORDS_MAX) return LNXRM_EINVAL;
    if (out->head < 1 || out->head + (u64)out->nrec * 2 > m->j_sectors) return LNXRM_EINVAL;
    return 0;
}

static int jrn_write_super(struct fat_mount *m, u32 state, u32 nrec, u64 head)
{
    u8 sec[CACHE_SECTOR_SIZE];
    struct jrn_super s;
    memset(&s, 0, sizeof(s));
    s.magic = JRN_MAGIC;
    s.version = JRN_VERSION;
    s.state = state;
    s.nrec = nrec;
    s.head = head;
    s.crc = jrn_super_crc(&s);
    memset(sec, 0, sizeof(sec));
    memcpy(sec, &s, sizeof(s));
    if (blk_io_write(m->dev, m->j_start, 1, sec)) {
        fat_warn_io(m, "write journal super", m->j_start);
        return LNXRM_EIO;
    }
    return 0;
}


void fat_journal_mount(struct fat_mount *m)
{
    m->j_active = false;
    m->j_start = 0;
    m->j_sectors = 0;
    m->tx_open = false;
    m->tx_nrec = 0;

    if (m->bytes_per_sector != CACHE_SECTOR_SIZE) return;
    if (m->reserved_sectors <= 8) return;

    m->j_start = 8;
    m->j_sectors = m->reserved_sectors - 8;
    if (m->j_sectors < 7) {
        m->j_start = 0;
        m->j_sectors = 0;
        return;
    }

    struct jrn_super s;
    int rc = jrn_read_super(m, &s);
    if (rc) {
        if (jrn_write_super(m, JRN_STATE_CLEAN, 0, 1)) {
            m->j_start = 0;
            m->j_sectors = 0;
            return;
        }
        m->j_active = true;
        kprintf("[fat32] journal: %u-sector log at LBA %u (formatted)\n", m->j_sectors,
                m->j_start);
        return;
    }

    m->j_active = true;
    if (s.state != JRN_STATE_COMMIT) { /* clean: nothing owed */
        kprintf("[fat32] journal: %u-sector log at LBA %u (clean)\n", m->j_sectors,
                m->j_start);
        return;
    }
    kprintf("[fat32] journal: %u-sector log at LBA %u (recovering)\n", m->j_sectors,
            m->j_start);

    u8 sec[CACHE_SECTOR_SIZE];
    u32 done = 0;
    for (u32 i = 0; i < s.nrec; i++) {
        struct jrn_disk_rec rec;
        u64 meta = m->j_start + s.head + (u64)i * 2;
        if (blk_io_read(m->dev, meta, 1, sec)) break;
        memcpy(&rec, sec, sizeof(rec));
        if (rec.magic != JRN_REC_MAGIC || rec.seq != i) break;
        if (blk_io_read(m->dev, meta + 1, 1, sec)) break;
        if (jrn_crc(sec, sizeof(sec)) != rec.crc) break;

        if (rec.lba >= m->reserved_sectors &&
            rec.lba < m->reserved_sectors + (u64)m->fatsz) {
            u64 off = (rec.lba - m->reserved_sectors) * m->bytes_per_sector;
            if (off + m->bytes_per_sector <= m->fat_bytes)
                memcpy(fat_sector_ptr(m, off), sec, m->bytes_per_sector);
        }
        if (jrn_write_home(m, rec.lba, sec)) break;
        done++;
    }
    blk_cache_flush(m->dev);

    kprintf("[fat32] journal: replayed %u/%u records from interrupted "
            "transaction%s\n",
            done, s.nrec, done == s.nrec ? "" : " (partial -- log damaged)");
    jrn_write_super(m, JRN_STATE_CLEAN, 0, 1);
}


int fat_journal_begin(struct fat_mount *m)
{
    tx_write_begin(m);
    m->tx_open = false;
    m->tx_nrec = 0;
    if (!m->j_active) { /* no log: the op runs unjournaled */
        tx_write_end(m);
        return 0;
    }

    if (!m->tx_rec) {
        /* Lazy: a read-only session never pays for the buffer. */
        u32 cap = (m->j_sectors - 1) / 2; /* each record owns meta + data */
        if (cap > JRN_RECORDS_MAX) cap = JRN_RECORDS_MAX;
        m->tx_rec = kmalloc((size_t)cap * sizeof(struct jrn_rec));
        if (!m->tx_rec) {
            kprintf("[fat32] journal: no memory for %u records, running "
                    "unjournaled\n",
                    cap);
            m->j_active = false;
            tx_write_end(m);
            return 0;
        }
        m->tx_cap = cap;
    }
    m->tx_open = true;
    tx_write_end(m);
    return 0;
}

static int jrn_checkpoint(struct fat_mount *m)
{
    blk_cache_flush(m->dev);
    if (!m->tx_nrec) return 0;

    const u64 head = 1;              /* first sector after the superblock */
    u64 base = m->j_start + head;    /* absolute LBA of record 0's meta */
    u8 meta[CACHE_SECTOR_SIZE];
    u8 data[CACHE_SECTOR_SIZE];
    for (u32 i = 0; i < m->tx_nrec; i++) {
        struct jrn_disk_rec rec;
        memset(&rec, 0, sizeof(rec));
        rec.magic = JRN_REC_MAGIC;
        rec.seq = i;
        rec.lba = m->tx_rec[i].lba;
        memcpy(data, m->tx_rec[i].data, sizeof(data));
        rec.crc = jrn_crc(data, sizeof(data));
        memset(meta, 0, sizeof(meta));
        memcpy(meta, &rec, sizeof(rec));
        if (blk_io_write(m->dev, base + (u64)i * 2, 1, meta) ||
            blk_io_write(m->dev, base + (u64)i * 2 + 1, 1, data)) {
            fat_warn_io(m, "write journal record", base + (u64)i * 2);
            return LNXRM_EIO;
        }
    }

    if (jrn_write_super(m, JRN_STATE_COMMIT, m->tx_nrec, head)) return LNXRM_EIO;

    int rc = jrn_apply(m, 0, m->tx_nrec);
    if (rc) return rc;
    blk_cache_flush(m->dev);
    return jrn_write_super(m, JRN_STATE_CLEAN, 0, 1);
}

int fat_journal_commit(struct fat_mount *m)
{
    if (!m->tx_open) {
        blk_cache_flush(m->dev);
        return 0;
    }
    int rc = jrn_checkpoint(m);
    tx_write_begin(m);
    m->tx_open = false;
    m->tx_nrec = 0;
    tx_write_end(m);
    return rc;
}

int fat_journal_add(struct fat_mount *m, u64 lba, const void *buf)
{
    if (!m->tx_open) return jrn_write_home(m, lba, buf);

    int ret = 0;
    tx_write_begin(m);

    bool hit = false;
    for (u32 i = 0; i < m->tx_nrec; i++) {
        if (m->tx_rec[i].lba == lba) {
            memcpy(m->tx_rec[i].data, buf, CACHE_SECTOR_SIZE);
            hit = true;
            break;
        }
    }
    if (hit) goto out;

    if (m->tx_nrec >= m->tx_cap) {
        ret = jrn_checkpoint(m);
        m->tx_nrec = 0;
        if (ret) goto out;
        if (m->tx_cap == 0) {
            ret = LNXRM_ENOSPC;
            goto out;
        }
    }
    m->tx_rec[m->tx_nrec].lba = lba;
    memcpy(m->tx_rec[m->tx_nrec].data, buf, CACHE_SECTOR_SIZE);
    m->tx_nrec++;
out:
    tx_write_end(m);
    return ret;
}

bool fat_journal_read(const struct fat_mount *m, u64 lba, void *buf)
{
    u32 s1 = m->tx_seq;
    if (s1 & 1) return false;
    __sync_synchronize();
    if (!m->tx_open) return false;
    for (u32 i = 0; i < m->tx_nrec; i++) {
        if (m->tx_rec[i].lba == lba) {
            memcpy(buf, m->tx_rec[i].data, CACHE_SECTOR_SIZE);
            __sync_synchronize();
            return m->tx_seq == s1; /* false when a writer moved meanwhile */
        }
    }
    __sync_synchronize();
    return false;
}
