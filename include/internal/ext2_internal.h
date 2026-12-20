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

/* The seam between ext2.c, ext2_dir.c and ext2_file.c: helpers defined in
 * ext2.c that the other two use, and the fs_ops callbacks that ext2.c's
 * table names.  Not part of the public ext2 surface in include/fs/ext2.h. */
#pragma once
#include <fs/ext2.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- helpers owned by ext2.c ---- */
u32 now_secs(void);
u8 dt_of_ft(u8 ft);
u8 ft_of_mode(u16 mode);
int ext2_finish(struct ext2_mount *fs, int rc);
void ext2_inode_discard(struct ext2_mount *fs, u32 ino,
                        const struct ext2_inode *in);
int ext2_fill_vnode(struct ext2_mount *fs, u32 ino, struct vnode *out);

/* ---- path walk (ext2_walk.c) ---- */
struct ext2_split {
    char parent[128];
    const char *name; /* points into the caller's buffer */
    u32 nlen;
};
int ext2_split_path(const char *path, struct ext2_split *sp);
bool ext2_split_is_dot(const struct ext2_split *sp);
bool ext2_path_rest_is_slash(const char *p);
int ext2_walk(struct ext2_mount *fs, const char *path, bool follow_last,
              u32 *out);
int ext2_resolve_dir(struct ext2_mount *fs, const char *path, u32 *ino);
/* Directory-entry helpers the walker and the mutation callbacks share. */
bool name_is(const u8 *p, u32 nlen, const char *s, u32 slen);
bool is_dot(const u8 *p, u32 nlen);
bool is_dotdot(const u8 *p, u32 nlen);
int ext2_dir_find(struct ext2_mount *fs, u32 dir_ino, const char *name,
                  u32 nlen, u32 *out_ino, u8 *out_ft, u64 *out_off);
int ext2_symlink_target(struct ext2_mount *fs, const struct ext2_inode *in,
                        char *buf, size_t cap, u32 *out_len);

/* ---- directory entries (ext2_dir.c) ---- */
int ext2_lookup(void *mnt, const char *path, struct vnode *out);
int ext2_lookup_nofollow(void *mnt, const char *path, struct vnode *out);
/* Directory-record editing, shared with the namei half (ext2_namei.c). */
int ext2_dir_link(struct ext2_mount *fs, u32 dir_ino, int delta);
int ext2_dir_set_dotdot(struct ext2_mount *fs, u32 dir_ino, u32 parent);
int ext2_dir_add(struct ext2_mount *fs, u32 dir_ino, const char *name,
                 u32 nlen, u32 child_ino, u8 ft);
int ext2_dir_del_at(struct ext2_mount *fs, u32 dir_ino, u64 off);
int ext2_dir_set_at(struct ext2_mount *fs, u32 dir_ino, u64 off,
                    u32 child_ino, u8 ft);
int ext2_dir_is_empty(struct ext2_mount *fs, u32 dir_ino);
int ext2_dir_make_empty(struct ext2_mount *fs, u32 dir_ino,
                        u32 parent_ino, struct ext2_inode *in);
/* Owner ids of a node being created (no task current => root). */
u32 cur_uid(void);
u32 cur_gid(void);
int ext2_getdent(void *mnt, void *dirnode, u64 *cookie, struct dirent_out *d);
int ext2_readlink(void *mnt, void *node, char *buf, size_t bufsz);
int ext2_create(void *mnt, const char *path, u32 mode);
int ext2_mkdir(void *mnt, const char *path, u32 mode);
int ext2_symlink(void *mnt, const char *target, const char *path);
int ext2_link(void *mnt, const char *oldpath, const char *newpath);
int ext2_unlink(void *mnt, const char *path);
int ext2_rmdir(void *mnt, const char *path);
int ext2_rename(void *mnt, const char *oldpath, const char *newpath);

/* ---- file half (ext2_file.c) ---- */
int ext2_read(void *mnt, void *node, u64 off, void *ubuf, size_t n);
int ext2_write(void *mnt, void *node, u64 off, const void *ubuf, size_t n);
u64 ext2_size(void *mnt, void *node);
void ext2_close_node(void *mnt, void *node);
u64 ext2_freespace(void *mnt);
int ext2_chmod(void *mnt, void *node, u32 mode);
int ext2_chown(void *mnt, void *node, u32 uid, u32 gid);

#ifdef __cplusplus
}
#endif
