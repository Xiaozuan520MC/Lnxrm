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

/* The seam between vfs.c and vfs_syscall.c.  The syscall half routes
 * directory operations through the same mount entries the core does, so
 * the entry type and the few core doors are shared here -- they are NOT
 * part of the public VFS interface in include/sys/vfs.h. */
#pragma once
#include <sys/vfs.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mounted_fs {
    struct fs_ops *ops;
    void *priv;
    char prefix[32];
    int prefix_len;
    bool active;
    /* A builtin mount is published by the kernel itself (/dev, /proc,
     * /sys) and has no volume behind it: unmounting it, or replacing it
     * through mount(2), would take the namespace away from every process. */
    bool builtin;
    /* Block device name the volume came from ("" for a builtin mount);
     * /proc/mounts reports it as the device column. */
    char source[32];
};

/* Capacity of the mount table (vfs.c asserts it fits one directory scan). */
#define MAX_MOUNTS 8

/* Longest-prefix routing: answers the mount owning `*path` and advances
 * `*path` past its prefix (component boundary). */
struct mounted_fs *fs_for_path(const char **path);
/* The mount table itself (mount.c); vfs.c routes through it and the
 * syscall half reads mount rows for /proc/mounts. */
extern struct mounted_fs mounts[];
extern int mount_count;
extern bool disk_ready;
/* Publish a kernel-owned mount (/dev, /proc, /sys): no volume, no mount
 * data, immune to mount(2)/umount(2). */
int register_builtin(struct fs_ops *ops, const char *prefix);
/* '/' + relative path (the cwd when needed), or NULL when it does not fit. */
const char *abs_path(const char *path, char *buf, size_t bufsz);
long vfs_lookup(const char *path, int flags, u32 mode, struct vnode *vn,
                bool follow);
long vfs_perm_vnode(const struct vnode *vn, int want);
long vfs_perm_parent(const char *abs, int want);
long vfs_perm_remove(const char *abs);
struct file *file_alloc(const struct vnode *vn, int flags, const char *path,
                        long *err);
long stat_path(const char *path, struct vfs_attr *out, bool follow);
u64 vn_size_now(struct file *f);

#ifdef __cplusplus
}
#endif
