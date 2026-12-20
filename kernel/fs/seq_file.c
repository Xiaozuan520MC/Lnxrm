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

/* seq_file implementation.  See include/fs/seq_file.h for the contract. */
#include <fs/seq_file.h>
#include <console.h>        /* vsnprintf */
#include <mm/mm.h>          /* kmalloc / kfree */
#include <uapi/lnxrm_abi.h>  /* LNXRM_EINVAL */

/* Run the iterator into the empty buffer.  Leaves at least one record (or
 * eof) unless a show() failed.  `index` only moves when next() is entered,
 * so a batch that ran out of room resumes at the record it stopped on. */
static void seq_fill(struct seq_file *m)
{
    m->base += m->from;
    m->from = 0;
    m->count = 0;
    if (m->eof || !m->op) return;

    u64 pos = m->index;
    void *v = m->op->start(m, &pos);
    while (v) {
        if (m->count + SEQ_SHOW_RESERVE > m->size) {
            m->index = pos;
            return;
        }
        int err = m->op->show(m, v);
        if (err < 0) {
            m->op->stop(m, v);
            m->err = err;
            m->eof = true;
            return;
        }
        void *nv = m->op->next(m, v, &pos);
        m->op->stop(m, v);
        v = nv;
        m->index = pos;
    }
    m->eof = true;
}

long seq_read(struct seq_file *m, u64 off, void *buf, size_t n)
{
    if (!m || !buf) return LNXRM_EINVAL;
    if (!n) return 0;
    if (m->err < 0) return m->err;

    /* A backwards seek restarts the listing: the iterator kept only its
     * index, so there is nothing to replay from. */
    if (off < m->base + m->from) {
        m->index = 0;
        m->base = 0;
        m->from = 0;
        m->count = 0;
        m->eof = false;
    }
    /* Forward seek: generate and drop until the two cursors meet. */
    for (;;) {
        u64 cur = m->base + m->from;
        if (cur >= off) break;
        if (m->from < m->count) {
            size_t take = m->count - m->from;
            if ((u64)take > off - cur) take = (size_t)(off - cur);
            m->from += take;
        } else {
            if (m->eof) return 0;
            seq_fill(m);
            if (m->count == 0) return 0;
        }
    }

    size_t copied = 0;
    while (copied < n) {
        if (m->from >= m->count) {
            if (m->eof) break;
            seq_fill(m);
            if (m->count == 0) break;
        }
        size_t take = m->count - m->from;
        if (take > n - copied) take = n - copied;
        memcpy((char *)buf + copied, m->buf + m->from, take);
        m->from += take;
        copied += take;
    }
    return (long)copied;
}

struct seq_file *seq_open(struct seq_operations *op, void *priv)
{
    struct seq_file *m = kmalloc(sizeof(*m));
    if (!m) return NULL;
    memset(m, 0, sizeof(*m));
    m->buf = kmalloc(SEQ_BUF_SIZE);
    if (!m->buf) {
        kfree(m);
        return NULL;
    }
    m->size = SEQ_BUF_SIZE;
    m->op = op;
    m->priv = priv;
    return m;
}

void seq_close(struct seq_file *m)
{
    if (!m) return;
    kfree(m->buf);
    kfree(m);
}

void seq_putc(struct seq_file *m, char c)
{
    if (m->count < m->size) m->buf[m->count++] = c;
}

void seq_puts(struct seq_file *m, const char *s)
{
    while (*s) seq_putc(m, *s++);
}

void seq_printf(struct seq_file *m, const char *fmt, ...)
{
    if (m->count >= m->size) return;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    m->count += vsnprintf(m->buf + m->count, m->size - m->count, fmt, ap);
    __builtin_va_end(ap);
}
