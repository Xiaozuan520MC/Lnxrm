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

/* seq_file: the iterator-to-bytes adapter procfs/sysfs files are written
 * with.  A file is a (start, next, stop, show) set; seq_read() runs it into
 * a per-open buffer and hands the bytes out across as many read() calls as
 * the caller makes.  The iterator is index-based: start(pos) names the
 * record at `pos`, next(v, &pos) advances pos and answers the next record,
 * and re-reading from a new offset restarts at index 0. */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct seq_file;

struct seq_operations {
    void *(*start)(struct seq_file *m, u64 *pos);
    void (*stop)(struct seq_file *m, void *v);
    void *(*next)(struct seq_file *m, void *v, u64 *pos);
    int (*show)(struct seq_file *m, void *v);
};

/* Delivery cursor: the absolute file position is base + from, so a forward
 * lseek is served by generating and dropping bytes.  `index` is the
 * iterator's position and survives a refill. */
struct seq_file {
    struct seq_operations *op;
    char *buf;
    size_t size;
    size_t count;
    size_t from;
    u64 base;
    u64 index;
    bool eof;
    int err;
    void *priv; /* caller-owned record state (a pid snapshot, ...) */
};

#define SEQ_BUF_SIZE 4096
/* Headroom one show() may need.  A refill stops before the remaining space
 * drops below this, so a record is never cut in half -- it moves to the
 * next batch instead. */
#define SEQ_SHOW_RESERVE 512

struct seq_file *seq_open(struct seq_operations *op, void *priv);
void seq_close(struct seq_file *m);
void seq_putc(struct seq_file *m, char c);
void seq_puts(struct seq_file *m, const char *s);
void seq_printf(struct seq_file *m, const char *fmt, ...);
/* Bytes for read() at absolute offset `off`; 0 = end of file. */
long seq_read(struct seq_file *m, u64 off, void *buf, size_t n);

#ifdef __cplusplus
}
#endif
