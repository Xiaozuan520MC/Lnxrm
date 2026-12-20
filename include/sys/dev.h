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

/* /dev: kernel-owned device nodes, published as a builtin mount so that
 * "/dev/fb0" is an ordinary path (routed by the same longest-prefix rule as
 * every mount) instead of a fallback arm of every failed lookup. */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct dev;
struct file;
struct fs_ops;

/* One device's doors.  Every entry is optional: a device that cannot be
 * read answers EINVAL from the wrapper rather than crashing through NULL. */
struct dev_ops {
    /* open(2) hook, run before a descriptor is handed back.  A device that
     * must gate the very act of opening (the framebuffer's CAP_FB is the
     * one today) refuses here with a negative errno and no descriptor is
     * ever published.  NULL means "always open"; `flags` is the open(2)
     * access mode word, passed through untouched. */
    long (*open)(struct dev *d, int flags);
    long (*read)(struct dev *d, void *buf, size_t n);
    long (*write)(struct dev *d, const void *buf, size_t n);
    /* ioctl(fd, req, arg) with both scalars passed through untouched: the
     * dispatcher interprets neither, so a device owns its whole command
     * space.  NULL means "no requests", which read(2)'s siblings answer
     * ENOTTY for. */
    long (*ioctl)(struct dev *d, u64 req, u64 arg);
    int (*close)(struct dev *d);
    /* Optional: a device whose bytes live in a shared file (a dipc
     * channel) answers THAT file here, and vfs_open_file() uses it in
     * place of the fresh device descriptor -- so read/write/mmap/close are
     * the backing file's own doors and the device node is only a name for
     * it.  A refusal answers NULL and writes the negative errno to *err;
     * the `open` hook is not run in that case. */
    struct file *(*backing)(struct dev *d, int flags, long *err);
    /* Optional: map device memory into user space.  Called once, from
     * mmap(), with the page-aligned byte range the caller asked for and the
     * MAP_* word; the hook validates the range (and claims whatever the
     * device owns) and answers 0, or a negative errno.  From then on
     * mmap_pa() below answers every faulting page.  NULL = not mappable,
     * and mmap() on the node answers EINVAL. */
    long (*mmap)(struct dev *d, u64 off, u64 len, u32 flags);
    /* Physical address of the page holding byte `off`, or 0 when `off` is
     * outside the range mmap() accepted (that fault is fatal).  Only called
     * for pages inside an accepted range; the frames stay the device's, so
     * the mapping is never written back and never freed on unmap. */
    u64 (*mmap_pa)(struct dev *d, u64 off);
};

struct dev {
    const char *name; /* the final path component under /dev */
    const struct dev_ops *ops;
    void *priv;
    u64 ino; /* stable id for readdir/stat, numbered from one */
};

/* Publish `name` under /dev.  Answers NULL when the table is full or the
 * name is already taken; the name is not copied, so it must outlive the
 * device (they are all string literals today). */
struct dev *dev_register(const char *name, const struct dev_ops *ops, void *priv);

/* The fs_ops behind the builtin /dev mount (kernel/fs/devfs.c). */
extern struct fs_ops devfs_ops;

/* Walk the device table: *idx = 0 to start, answers 1 while a name was
 * produced and 0 at the end.  Used by /proc/devices. */
int devfs_iter(int *idx, const char **name, u64 *ino);

#ifdef __cplusplus
}
#endif
