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
    /* V_CHR: the device a /dev node names (NULL for a character device with
     * no devfs record behind it).  file_alloc() keys the device fops off
     * this -- the type alone cannot say WHICH device the fd reaches. */
    struct dev *devnode;
    struct fs_ops *ops;
    void *mnt_data; /* fs-private mount data (fs_ops.mnt) */
    /* Identity for stat(2), from the same lookup that fills the rest (0 =
     * something with no on-disk record).  `dev` is the mount slot the node
     * resolved through (boot volume vs the same name below /mnt); `ro` is
     * the file's read-only bit -- stat's permission bits derive from it,
     * this filesystem has no mode bits of its own. */
    u64 ino;
    u64 dev;
    bool ro;
    /* Ownership and permissions of the node, in the stat(2) vocabulary:
     * `uid`/`gid` are 0 on a filesystem that stores no owner (FAT32, the
     * synthesised /dev nodes), and `mode` is the full LNXRM_S_IF* word so
     * the VFS permission check can tell a directory from a regular file.
     * ext2 passes i_uid/i_gid/i_mode straight through. */
    u32 uid;
    u32 gid;
    u32 mode;
    /* Links naming this inode.  ext2 reports i_links_count; FAT32 and the
     * synthesised nodes answer 1 (0 would read as deleted). */
    u32 nlink;
};

struct dirent_out {
    char name[56];
    u8 type;
    /* Stable object id (0 only if the fs cannot produce one) -> d_ino. */
    u64 ino;
};

/* Filesystem-specific operations. All paths are relative to mount root. */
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
    /* Symlink-aware path work.  `lookup_nofollow` resolves every
     * component except the last, so lstat/readlink can name a link itself;
     * a filesystem with no links (FAT32) leaves it NULL and lookup doubles
     * for it.  `readlink` copies the target (no NUL) and answers its full
     * length even when `bufsz` truncated the copy.  `symlink` takes the
     * target verbatim; `link` never dereferences either final component. */
    int (*lookup_nofollow)(void *mnt, const char *path, struct vnode *out);
    int (*readlink)(void *mnt, void *node, char *buf, size_t bufsz);
    int (*symlink)(void *mnt, const char *target, const char *path);
    int (*link)(void *mnt, const char *oldpath, const char *newpath);
    /* Ownership and mode of an existing node.  `chown` takes (u32)-1 for
     * "leave this id alone", the POSIX convention.  A filesystem that
     * cannot store the attribute (FAT32) leaves these NULL and the VFS
     * answers ENOSYS before calling anything. */
    int (*chmod)(void *mnt, void *node, u32 mode);
    int (*chown)(void *mnt, void *node, u32 uid, u32 gid);
    /* Per-open state for a synthesised filesystem (procfs/sysfs): the
     * lookup names a node, open_node() builds what ONE descriptor reads,
     * and read_ctx/write_ctx serve it at an offset.  close_ctx() releases.
     * The on-disk filesystems leave all four NULL and serve bytes
     * straight from read/write against the backing node. */
    int (*open_node)(void *mnt, void *node, void **ctx, int flags);
    long (*read_ctx)(void *mnt, void *node, void *ctx, u64 off, void *buf, size_t n);
    long (*write_ctx)(void *mnt, void *node, void *ctx, u64 off, const void *buf, size_t n);
    void (*close_ctx)(void *mnt, void *node, void *ctx);
    /* Name /proc/mounts reports ("ext2", "fat32", "devfs", "proc", "sysfs"). */
    const char *name;
};

struct file_ops {
    long (*read)(struct file *, void *buf, size_t n);
    long (*write)(struct file *, const void *buf, size_t n);
    long (*getdent)(struct file *, void *ubuf, size_t n);
    /* ioctl(fd, req, arg): a flavour with no requests leaves it NULL and
     * sys_ioctl() answers ENOTTY before anything is called. */
    long (*ioctl)(struct file *, u64 req, u64 arg);
    int (*close)(struct file *);
};

#define O_RDONLY  0
#define O_WRONLY  1
#define O_RDWR    2
#define O_CREAT   0100
/* shm_open(37)'s "fail if it already exists".  The value is Linux's, and
 * LNXRM_O_CREAT / LNXRM_O_EXCL in uapi/lnxrm_abi.h spell the same two
 * numbers for userland (which cannot include this header) -- kernel/
 * kernel/fs/shm.c asserts they agree. */
#define O_EXCL    0200
#define O_TRUNC   01000
#define O_APPEND  02000
#define O_CLOEXEC 010000

/* How many active mount points one directory scan can carry.  vfs.c asserts
 * this covers MAX_MOUNTS, because a directory can only have that many direct
 * children mounted. */
#define DIR_ITER_MAX_MOUNTS 8

/* What stat(2) needs from a path, gathered without leaving a descriptor (or
 * anything else) behind: one lookup, the numbers copied out, the filesystem's
 * node handed straight back via close_node.  Answers a negative LNXRM error
 * and writes *out only on success, so a caller never has to un-fill it.
 * Declared before dir_iter, which embeds one as the opened node's identity. */
struct vfs_attr {
    enum vnode_type type;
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
    /* a scan that died with an I/O error stays dead -- the cookie no
     * longer means "resume here", so the error is re-reported instead of the
     * next getdent claiming the directory simply ended. */
    int err;
/* Mount points are routing-only in this VFS: a prefix is a name in its
     * parent exactly while it is mounted, and no volume holds a directory for
     * it.  A scan therefore appends one synthetic DIR entry per child prefix
     * after the filesystem's own entries, so `ls /` shows /mnt only while
     * something is mounted there.  These fields are captured at open time
     * (before the first getdent) and never allocate. */
    u8 mnt_idx[DIR_ITER_MAX_MOUNTS]; /* indices into vfs.c's mounts[] */
    u8 mnt_count; /* how many of the above are valid */
    u8 mnt_shown; /* bit k: mnt_idx[k] already emitted */
    u8 child_off; /* child name's offset inside a prefix */
    u8 stage; /* 0 = filesystem scan, 1 = mounts */
    /* Identity of the opened directory, captured before the first getdent:
     * fstat(70) has no path to resolve again, and chmod/chown on a
     * directory descriptor need the owner the open already found. */
    struct vfs_attr attr;
};

struct file {
    struct file_ops *ops;
    u64 pos;
    void *priv; /* vnode / device private */
    /* Descriptor-private state for a flavour with NO backing vnode (the
     * `private_data` of Linux's struct file): a pipe end points at its
     * struct pipe, and the two ends of one pipe share it.  It sits apart
     * from `priv` because `priv` names a struct vnode for the regular and
     * directory flavours, and vfs_file_size()/vn_size_now()/mmap read
     * vnode fields straight out of it -- a pipe's object is not a vnode,
     * so reading it as one dereferences whatever bytes happen to sit at
     * `ops`'s offset.  NULL for every other flavour, which is also what
     * keeps the rule ("no vnode -> size 0") true at a glance: the only
     * way to get a non-NULL `drv` is to have no `priv`. */
    void *drv;
    bool is_dir;
    int flags;
    int refcnt;
    /* Normalised absolute path the descriptor was opened from (the value
     * abs_path() produced, not the caller's spelling).  /proc/<pid>/fd
     * reports it; a snapshot, so a later rename does not move it. */
    char path[128];
    /* fs_ops.open_node state for a synthesised filesystem.  NULL for the
     * on-disk filesystems, whose read/write run off the backing vnode. */
    void *fs_ctx;
};

/* Interrupt frame pushed by entry64.S (defined in sched.h). */
struct intr_frame;

void syscall_entry(struct intr_frame *f);
#ifdef CONFIG_KTEST
long syscall_probe(u64 nr, u64 a1, u64 a2, u64 a3); /* ktest only: dispatch, no user-entry */
/* Same, for a call wider than three arguments (mmap's flags/fd/offset). */
long syscall_probe6(u64 nr, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6);
#endif
long sys_open(const char *path, int flags);

void vfs_init(void);
/* Place every registered volume where puts it: "/" only to one carrying
 * /bin/init, everything else to /mnt, /mnt2 or /mnt3.  Returns 0 only when
 * "/" got a disk (see vfs_data_volume_ready()). */
int vfs_try_mount_disk(void);
/* does any volume answer *below* "/"? Separates "no disk" from "a disk
 * just not one this kernel can spawn /bin/init from". */
bool vfs_data_volume_ready(void);
/* Publish {ops, priv} under `prefix` and take it back out again.
 * These are the single implementation the boot probe, the home-volume walk
 * and mount(41)/umount(42) share.  vfs_umount() answers LNXRM_ENOENT when
 * nothing is mounted there. */
int vfs_mount_fs(struct fs_ops *ops, void *priv, const char *prefix);
int vfs_umount(const char *prefix);

/* One row of the mount table, for /proc/mounts and /sys/devices.  `index`
 * is a cursor: start at 0 and keep calling until the return is 0. */
struct vfs_mount_info {
    char prefix[32];
    char source[32]; /* block device name, "" for a builtin mount */
    const char *fstype; /* fs_ops->name, never NULL */
    bool builtin;
};
int vfs_mount_iter(int *index, struct vfs_mount_info *out);
/* mount(41) core: find `devname` in the block registry, probe ONLY ext2/FAT32
 * on that device, and publish it at `prefix`.  Refuses "/" and a prefix that
 * is already mounted; an unsupported volume answers LNXRM_EINVAL without
 * changing the mount table. */
int vfs_mount_dev(const char *devname, const char *prefix);
/* Free space of the filesystem owning `path`, in bytes, or a negative LNXRM
 * error (the one caller that makes fs_ops->freespace real). */
long vfs_free_space(const char *path);
/* Does `path` name a file that can be opened for reading?  Tells "the disk
 * mounted" apart from "the disk can boot" (no /bin/init on a data disk). */
bool vfs_file_exists(const char *path);
bool vfs_root_ready(void);    /* a filesystem answers at "/" (boot self-test) */
bool vfs_root_is_fat(void);   /* ...and it is the on-disk FAT32 volume (ENOSPC test) */
bool vfs_root_is_ext2(void);  /* ...or it is the on-disk ext2 volume */
/* Prefix a relative path with '/', returning `path` itself when it is already
 * absolute; NULL when the normalised path would not fit `buf` (the caller
 * answers LNXRM_ENAMETOOLONG). Published for the boot self-test. */
const char *vfs_abs_path(const char *path, char *buf, size_t bufsz);
long vfs_open_file(const char *path, int flags, u32 mode, struct file **out);
size_t vfs_file_size(struct file *f);
/* The size the filesystem reports RIGHT NOW, not the snapshot the lookup took:
 * a write through this very descriptor has left `vn->size` behind (a file
 * created by open(O_CREAT) starts at 0 and never updates it).  MAP_SHARED
 * write-back decides from this whether a page still fits the file. */
u64 vfs_file_size_now(struct file *f);
long vfs_read_file(struct file *f, void *buf, size_t n);
/* Positional I/O at an absolute offset, leaving the descriptor's own cursor
 * (f->pos) exactly where lseek() last put it.  Page-granular file I/O needs
 * this: the demand pager fills a page at the offset its VMA names and
 * MAP_SHARED writeback puts one back at the same offset -- neither may move
 * the seek position the process chose (two callers would race over one
 * cursor).  Regular files only: a directory has no bytes to map and a
 * character device has no file behind it, so both answer EINVAL, which is
 * also what sys_mmap refuses up front. */
long vfs_pread(struct file *f, void *buf, size_t n, u64 off);
long vfs_pwrite(struct file *f, const void *buf, size_t n, u64 off);
void vfs_close_file(struct file *f);
/* 's release door for the REGULAR flavour: hand the node back through
 * fs_ops->close_node, then free the ~48-byte vnode copy the open took.
 * vfs_close_file() calls it exactly once, from behind its refcount gate.
 *
 * Exported for kernel/fs/shm.c, whose descriptors share reg_fops' close
 * but not its read/write doors -- a shared-memory object has no byte cursor
 * for read()/write() to move (see shm_fops there).  It is a door, not an
 * implementation detail: every caller must already hold the LAST reference,
 * which is the only thing that makes "close_node runs exactly once" true. */
int reg_close(struct file *f);

/* What stat(2) needs from a path -- defined above, before dir_iter, so the
 * opened-directory record can embed one. */
long vfs_stat_path(const char *path, struct vfs_attr *out);
/* stat without following a symlink in the FINAL component (lstat).  A
 * filesystem without links answers through its ordinary lookup. */
long vfs_stat_path_nofollow(const char *path, struct vfs_attr *out);

long sys_read(int fd, void *buf, size_t n);
long sys_write(int fd, const void *buf, size_t n);
/* ioctl(47): hand `req`/`arg` to the opened file's own request door.  A fd
 * naming no character device, and a device with no ioctl op, both answer
 * LNXRM_ENOTTY -- the kernel reads neither scalar. */
long sys_ioctl(int fd, u64 req, u64 arg);
long sys_close(int fd);
/* Close every descriptor in `files` (the last reference to a descriptor
 * table going away: a thread group's last exit, or a reaped task's table).
 * Same durability rule as sys_close -- one sync for the whole sweep when any
 * of them was a data file. */
struct files_struct;
void files_close_all(struct files_struct *files);
long sys_lseek(int fd, long off, int whence);
long sys_getdent(int fd, void *ubuf, size_t len);
long sys_dup2(int oldfd, int newfd);
long sys_mkdir(const char *upath);
long sys_unlink(const char *upath);
long sys_rmdir(const char *upath);
/* stat(31): metadata for `path` into a caller-provided lnxrm_stat.  The path
 * is a KERNEL string (the dispatcher copied it out of user space), the same
 * convention sys_unlink/sys_rename follow. */
long sys_stat(const char *path, struct lnxrm_stat *buf);
/* lstat(46): stat with the final component not followed. */
long sys_lstat(const char *path, struct lnxrm_stat *buf);
/* symlink(43)/link(44)/readlink(45).  Paths are KERNEL strings (the
 * dispatcher copied them); symlink's `target` is the link's content and is
 * never normalised.  readlink copies into a user buffer and answers the
 * number of bytes written (never a terminator). */
long sys_symlink(const char *target, const char *path);
long sys_link(const char *oldpath, const char *newpath);
long sys_readlink(const char *path, char *ubuf, size_t len);
/* make every cached dirty sector durable before returning. */
long sys_sync(void);
long sys_rename(const char *uold, const char *unew);
/* chdir(35): move the caller's cwd (kernel path, like sys_mkdir).  The
 * target must exist and be a directory; "." and ".." are resolved
 * lexically before the filesystem is asked anything. */
long sys_chdir(const char *path);
/* getcwd(36): the caller's cwd into ubuf, NUL-terminated.  0 on success,
 * LNXRM_ERANGE when len cannot hold the whole answer. */
long sys_getcwd(char *ubuf, size_t len);

/* openat(71): the same open path as open(2) plus an explicit creation
 * mode (only used with O_CREAT).  Only AT_FDCWD is honoured; any other
 * descriptor answers ENOSYS after the fd itself is validated. */
long sys_openat(int dirfd, const char *path, int flags, u32 mode);
/* chmod(64)/fchmod(65): rewrite the permission bits.  The owner or root
 * only; a filesystem with no chmod hook answers ENOSYS. */
long sys_chmod(const char *path, u32 mode);
long sys_fchmod(int fd, u32 mode);
/* chown(66)/fchown(67)/lchown(68): change owner/group, (u32)-1 = leave.
 * Root may name any ids; an owner may change the group to one of its own
 * but cannot give the file away. */
long sys_chown(const char *path, u32 uid, u32 gid);
long sys_fchown(int fd, u32 uid, u32 gid);
long sys_lchown(const char *path, u32 uid, u32 gid);
/* access(69): the open-time permission rule without opening. */
long sys_access(const char *path, int mode);
/* fstat(70): stat(2)'s record for an open descriptor. */
long sys_fstat(int fd, struct lnxrm_stat *buf);

/* Capacity from an ATA IDENTIFY DEVICE data block, in 512-byte sectors.
 *
 * words 60-61 are the 28-bit field; ATA-6/7 gives FFFFFFFFh there a second
 * meaning ("48-bit is supported, read words 100-103 instead") and it is also
 * what that field saturates to on a disk >= 2 TiB -- taking it verbatim makes
 * num_sectors = 0xFFFFFFFF, which `num_sectors / 2048` prints as 2097151: 32
 * ones truncated by integer division.  words 100-103 are 0 when a device does
 * not implement them, so a non-zero value there is authoritative (how Linux's
 * ata_id_n_sectors() reads it).  When neither field yields a size the answer
 * is 0 == "unknown": the caller must decline to register the device rather
 * than publish a fabricated capacity. */
static inline u64 ata_total_sectors(const u16 *id)
{
    u32 l28 = (u32)id[60] | ((u32)id[61] << 16);
    u64 l48 = (u64)id[100] | ((u64)id[101] << 16) | ((u64)id[102] << 32) |
              ((u64)id[103] << 48);
    if (l48) return l48;
    if (l28 == 0xFFFFFFFFu) return 0; /* sentinel: unknown, never 2 TiB */
    return l28;
}

/* ATA IDENTIFY words 27-46: 20 words byte-swapped into 40 characters and
 * NUL-terminated in `out[41]`.  The AHCI and IDE probes share this decode. */
static inline void ata_model_string(const u16 *id, char out[41])
{
    for (int i = 0; i < 20; i++) {
        out[i * 2] = (char)(id[27 + i] >> 8);
        out[i * 2 + 1] = (char)(id[27 + i] & 0xFF);
    }
    out[40] = 0;
}

/* One queued block request. Owned by whoever produced it -- the stack
 * of blk_io_read()/blk_io_write(), or a file-static ktest hook -- and it
 * travels the device's FIFO until a drain executes it and stamps `status`. */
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
    /* per-device I/O lock + FIFO request queue, the only user of which
     * is blk_cache.c's blk_io_* (phase 1 pushes under it, phase 2 drains).
     * The drivers keep NO lock of their own, so two disks do not serialize
     * through one global, and a partition nests part io_lock -> parent
     * io_lock through the same choke point.  Initialized at construction
     * only, never in blk_register(), which could reset a lock in use. */
    spinlock_t io_lock;
    struct blk_req *req_head;
    struct blk_req *req_tail;
    /* Transfer counters for /proc/diskstats: requests completed and sectors
     * moved, read and write sides apart.  Updated by blk_io_* with relaxed
     * atomics, so a reader never needs a lock. */
    u64 io_reads;
    u64 io_writes;
    u64 io_sectors;
};
/* Capacity of the block registry below: a fixed array rather than a growable
 * list because nothing ever grows it at runtime -- drivers register at init,
 * partitions at probe, and the count is what diskinfo reports.  One disk can
 * publish up to MBR_MAX_PARTITIONS (36) partition devices, so 8 slots could
 * not cover even a single fully partitioned disk. */
#define BLK_MAX 64

/* Publish `b` in the block registry that diskinfo enumerates. Returns
 * 0, or LNXRM_EFAIL when a full table refuses the newcomer out loud. */
int blk_register(struct blkdev *b);

/* Registry snapshot for /proc/partitions and /sys/block: `i` runs 0..n-1. */
int blkdev_count(void);
struct blkdev *blkdev_at(int i);

#ifdef CONFIG_KTEST
/* test support only: move the registry out of the way of a case that
 * drives blk_register() to capacity, then put it back. */
int blk_registry_take(void);
void blk_registry_put(void);
int blk_registry_count(void);
struct blkdev *blk_registry_at(int i);
#endif

#ifdef CONFIG_KTEST
/* test support only (ktest/t_vfs.c). vfs_root_mount() hands out the root
 * mount's {ops, priv} so a case can take "/" down and put the very same volume
 * back.  vfs_probe_home() drives the placement rules against `bd`: 0 = it
 * became the root, 1 = it took a data prefix, <0 = nothing mountable, and
 * `mounted` receives the mount object so the case can release it. */
int vfs_root_mount(struct fs_ops **ops, void **priv);
int vfs_probe_home(struct blkdev *bd, void **mounted);
#endif

#ifdef __cplusplus
}
#endif
