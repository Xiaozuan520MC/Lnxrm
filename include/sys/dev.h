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

struct dev;
struct file;
struct fs_ops;

struct dev_ops {
    long (*open)(struct dev *d, int flags);
    long (*read)(struct dev *d, void *buf, size_t n);
    long (*write)(struct dev *d, const void *buf, size_t n);
    long (*ioctl)(struct dev *d, u64 req, u64 arg);
    int (*close)(struct dev *d);
    struct file *(*backing)(struct dev *d, int flags, long *err);
    long (*mmap)(struct dev *d, u64 off, u64 len, u32 flags);
    u64 (*mmap_pa)(struct dev *d, u64 off);
};

struct dev {
    const char *name; /* the final path component under /dev */
    const struct dev_ops *ops;
    void *priv;
    u64 ino; /* stable id for readdir/stat, numbered from one */
};

struct dev *dev_register(const char *name, const struct dev_ops *ops, void *priv);

extern struct fs_ops devfs_ops;

int devfs_iter(int *idx, const char **name, u64 *ino);

#ifdef __cplusplus
}
#endif
