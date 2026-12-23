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
#define SEQ_SHOW_RESERVE 512

struct seq_file *seq_open(struct seq_operations *op, void *priv);
void seq_close(struct seq_file *m);
void seq_putc(struct seq_file *m, char c);
void seq_puts(struct seq_file *m, const char *s);
void seq_printf(struct seq_file *m, const char *fmt, ...);
long seq_read(struct seq_file *m, u64 off, void *buf, size_t n);

#ifdef __cplusplus
}
#endif
