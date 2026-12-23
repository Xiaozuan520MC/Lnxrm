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
    bool builtin;
    char source[32];
};

#define MAX_MOUNTS 8

struct mounted_fs *fs_for_path(const char **path);
extern struct mounted_fs mounts[];
extern int mount_count;
extern bool disk_ready;
int register_builtin(struct fs_ops *ops, const char *prefix);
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
