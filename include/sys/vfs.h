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
#include <sys/spinlock.h> /* struct blkdev's per-device io_lock */

#ifdef __cplusplus
extern "C" {
#endif

enum vnode_type { V_REG, V_DIR, V_CHR, V_LNK };

struct file;
struct dev;

struct vnode {
    enum vnode_type type;
    u64 size;
    void *fs_data; /* fs-private node */
    struct dev *devnode;
    struct fs_ops *ops;
    void *mnt_data; /* fs-private mount data (fs_ops.mnt) */
    u64 ino;
    u64 dev;
    bool ro;
    u32 uid;
    u32 gid;
    u32 mode;
    u32 nlink;
    void *pc_as;
};

struct dirent_out {
    char name[56];
    u8 type;
    /* Stable object id (0 only if the fs cannot produce one) -> d_ino. */
    u64 ino;
};

struct fs_ops {
    int (*lookup)(void *mnt, const char *path, struct vnode *out);
    int (*getdent)(void *mnt, void *dirnode, u64 *cookie, struct dirent_out *d);
    int (*read)(void *mnt, void *node, u64 off, void *buf, size_t n);
    int (*write)(void *mnt, void *node, u64 off, const void *buf, size_t n);
    u64 (*size)(void *mnt, void *node); /* size as the fs has it right now */
    void (*close_node)(void *mnt, void *node); /* release a lookup's node */
    int (*create)(void *mnt, const char *path, u32 mode);
    int (*mkdir)(void *mnt, const char *path, u32 mode);
    int (*unlink)(void *mnt, const char *path);
    int (*rmdir)(void *mnt, const char *path);
    int (*rename)(void *mnt, const char *oldpath, const char *newpath);
    u64 (*freespace)(void *mnt);
    int (*lookup_nofollow)(void *mnt, const char *path, struct vnode *out);
    int (*readlink)(void *mnt, void *node, char *buf, size_t bufsz);
    int (*symlink)(void *mnt, const char *target, const char *path);
    int (*link)(void *mnt, const char *oldpath, const char *newpath);
    int (*chmod)(void *mnt, void *node, u32 mode);
    int (*chown)(void *mnt, void *node, u32 uid, u32 gid);
    int (*open_node)(void *mnt, void *node, void **ctx, int flags);
    long (*read_ctx)(void *mnt, void *node, void *ctx, u64 off, void *buf, size_t n);
    long (*write_ctx)(void *mnt, void *node, void *ctx, u64 off, const void *buf, size_t n);
    void (*close_ctx)(void *mnt, void *node, void *ctx);
    const char *name;
};

struct file_ops {
    long (*read)(struct file *, void *buf, size_t n);
    long (*write)(struct file *, const void *buf, size_t n);
    long (*getdent)(struct file *, void *ubuf, size_t n);
    long (*ioctl)(struct file *, u64 req, u64 arg);
    int (*close)(struct file *);
};

#define O_RDONLY  0
#define O_WRONLY  1
#define O_RDWR    2
#define O_CREAT   0100
#define O_EXCL    0200
#define O_TRUNC   01000
#define O_APPEND  02000
#define O_CLOEXEC 010000

#define DIR_ITER_MAX_MOUNTS 8

struct vfs_attr {    enum vnode_type type;
    bool ro;
    u64 ino;
    u64 dev;
    u64 size;
    u32 nlink;
    u32 uid;
    u32 gid;
    u32 mode; /* LNXRM_S_IF* | permission bits */
};

struct dir_iter {
    void *node;
    struct fs_ops *ops;
    u64 cookie;
    void *mnt_data;
    int err;
    u8 mnt_idx[DIR_ITER_MAX_MOUNTS]; /* indices into vfs.c's mounts[] */
    u8 mnt_count; /* how many of the above are valid */
    u8 mnt_shown; /* bit k: mnt_idx[k] already emitted */
    u8 child_off; /* child name's offset inside a prefix */
    u8 stage; /* 0 = filesystem scan, 1 = mounts */
    struct vfs_attr attr;
};

struct file {
    struct file_ops *ops;
    u64 pos;
    void *priv; /* vnode / device private */
    void *drv;
    bool is_dir;
    int flags;
    int refcnt;
    char path[128];
    void *fs_ctx;
};

struct intr_frame;

void syscall_entry(struct intr_frame *f);
#ifdef CONFIG_KTEST
long syscall_probe(u64 nr, u64 a1, u64 a2, u64 a3); /* ktest only: dispatch, no user-entry */
long syscall_probe6(u64 nr, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6);
#endif
long sys_open(const char *path, int flags);

void vfs_init(void);
int vfs_try_mount_disk(void);
bool vfs_data_volume_ready(void);
int vfs_mount_fs(struct fs_ops *ops, void *priv, const char *prefix);
int vfs_umount(const char *prefix);

struct vfs_mount_info {
    char prefix[32];
    char source[32]; /* block device name, "" for a builtin mount */
    const char *fstype; /* fs_ops->name, never NULL */
    bool builtin;
};
int vfs_mount_iter(int *index, struct vfs_mount_info *out);
int vfs_mount_dev(const char *devname, const char *prefix);
long vfs_free_space(const char *path);
bool vfs_file_exists(const char *path);
bool vfs_root_ready(void);    /* a filesystem answers at "/" (boot self-test) */
bool vfs_root_is_fat(void);   /* ...and it is the on-disk FAT32 volume (ENOSPC test) */
bool vfs_root_is_ext2(void);  /* ...or it is the on-disk ext2 volume */
const char *vfs_abs_path(const char *path, char *buf, size_t bufsz);
long vfs_open_file(const char *path, int flags, u32 mode, struct file **out);
long vfs_lookup(const char *path, int flags, u32 mode, struct vnode *vn, bool follow);
size_t vfs_file_size(struct file *f);
u64 vfs_file_size_now(struct file *f);
long vfs_read_file(struct file *f, void *buf, size_t n);
long vfs_pread(struct file *f, void *buf, size_t n, u64 off);

bool vfs_file_is_regular(const struct file *f);
long vfs_pwrite(struct file *f, const void *buf, size_t n, u64 off);
void vfs_close_file(struct file *f);
int reg_close(struct file *f);

long vfs_stat_path(const char *path, struct vfs_attr *out);
long vfs_stat_path_nofollow(const char *path, struct vfs_attr *out);

long sys_read(int fd, void *buf, size_t n);
long sys_write(int fd, const void *buf, size_t n);
long sys_ioctl(int fd, u64 req, u64 arg);
long sys_close(int fd);
struct files_struct;
void files_close_all(struct files_struct *files);
long sys_lseek(int fd, long off, int whence);
long sys_getdent(int fd, void *ubuf, size_t len);
long sys_dup2(int oldfd, int newfd);
long sys_mkdir(const char *upath);
long sys_unlink(const char *upath);
long sys_rmdir(const char *upath);
long sys_stat(const char *path, struct lnxrm_stat *buf);
long sys_lstat(const char *path, struct lnxrm_stat *buf);
long sys_symlink(const char *target, const char *path);
long sys_link(const char *oldpath, const char *newpath);
long sys_readlink(const char *path, char *ubuf, size_t len);
/* make every cached dirty sector durable before returning. */
long sys_sync(void);
long sys_rename(const char *uold, const char *unew);
long sys_chdir(const char *path);
long sys_getcwd(char *ubuf, size_t len);

long sys_openat(int dirfd, const char *path, int flags, u32 mode);
long sys_chmod(const char *path, u32 mode);
long sys_fchmod(int fd, u32 mode);
long sys_chown(const char *path, u32 uid, u32 gid);
long sys_fchown(int fd, u32 uid, u32 gid);
long sys_lchown(const char *path, u32 uid, u32 gid);
long sys_access(const char *path, int mode);
long sys_fstat(int fd, struct lnxrm_stat *buf);

static inline u64 ata_total_sectors(const u16 *id)
{
    u32 l28 = (u32)id[60] | ((u32)id[61] << 16);
    u64 l48 = (u64)id[100] | ((u64)id[101] << 16) | ((u64)id[102] << 32) |
              ((u64)id[103] << 48);
    if (l48) return l48;
    if (l28 == 0xFFFFFFFFu) return 0; /* sentinel: unknown, never 2 TiB */
    return l28;
}

static inline void ata_model_string(const u16 *id, char out[41])
{
    for (int i = 0; i < 20; i++) {
        out[i * 2] = (char)(id[27 + i] >> 8);
        out[i * 2 + 1] = (char)(id[27 + i] & 0xFF);
    }
    out[40] = 0;
}

struct blk_req {
    struct blk_req *next;
    u64 lba;
    u32 count;
    void *buf;
    bool is_write;
    int state;  /* BLK_REQ_QUEUED -> BLK_REQ_DONE */
    int status; /* what the driver answered: 0 or LNXRM_* */
};
#define BLK_REQ_QUEUED 0
#define BLK_REQ_DONE   1

/* block devices (kernel/drivers/ahci/ registers; kernel/fs/fat32.c consumes) */
struct blkdev {
    const char *name;
    u32 sector_size; /* bytes */
    u64 num_sectors;
    int (*read)(struct blkdev *, u64 lba, u32 count, void *buf);
    int (*write)(struct blkdev *, u64 lba, u32 count, const void *buf);
    void *drv;
    spinlock_t io_lock;
    struct blk_req *req_head;
    struct blk_req *req_tail;
    u64 io_reads;
    u64 io_writes;
    u64 io_sectors;
};
#define BLK_MAX 64

int blk_register(struct blkdev *b);

/* Registry snapshot for /proc/partitions and /sys/block: `i` runs 0..n-1. */
int blkdev_count(void);
struct blkdev *blkdev_at(int i);

#ifdef CONFIG_KTEST
int blk_registry_take(void);
void blk_registry_put(void);
int blk_registry_count(void);
struct blkdev *blk_registry_at(int i);
#endif

#ifdef CONFIG_KTEST
int vfs_root_mount(struct fs_ops **ops, void **priv);
int vfs_probe_home(struct blkdev *bd, void **mounted);
#endif

#ifdef __cplusplus
}
#endif
