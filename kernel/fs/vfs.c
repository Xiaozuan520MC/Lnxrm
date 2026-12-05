// SPDX-License-Identifier: Apache-2.0

/* Virtual filesystem: path routing to a root mounted at / (ext2 first, then
 * FAT32), plus synthesised device nodes under /dev and the fd table & surface. */
#include <sys/vfs.h>
#include <console.h>
#include <mm/mm.h>
#include <mm/filepage.h> /* MAP_SHARED frames die with their struct file */
#include <sys/sched.h>
#include <sys/cpu.h>
#include <disk.h>

/* ---- fat32 backend (fs/fat32.c) ---- */
#include <fat32.h> /* C51: fat_priv, set here when a volume takes "/" */
/* ---- ext2 backend (fs/ext2/) ---- */
#include <ext2.h>  /* ext2_priv, the same role for the S2 root volume */

/* Mounted filesystem info */
struct mounted_fs {
    struct fs_ops *ops;
    void *priv;
    char prefix[32];
    int prefix_len;
    bool active;
};

#define MAX_MOUNTS 4
static struct mounted_fs mounts[MAX_MOUNTS];
static int mount_count;
static bool disk_ready;

long console_read(struct file *f, void *buf, size_t n);
long console_write(struct file *f, const void *buf, size_t n);

int copy_from_user(void *, const void *, size_t);
int copy_to_user(void *, const void *, size_t);
bool user_ptr_ok(u64 p, u64 n);
bool user_ptr_writable(u64 p, u64 n);

      /* ---------------- routing ----------------
       *
       * C39/C47: a path is answered by ONE mount entry, and the entry -- not
       * the ops table -- is what the caller keeps.  ops+priv are a pair: looking
       * them up separately is what let two mounts of the same filesystem hand
       * back the wrong volume, which is why vnode.mnt_data names the mount the
       * path was actually resolved through.
       *
       * Longest matching prefix wins.  This is not cosmetic: the root mount "/"
       * is a prefix of *every* absolute path, so a first-match scan would never
       * reach "/alt" -- the second mount point could be registered and then be
       * permanently unreachable, which is the state C47 is about.  A prefix only
       * matches on a component boundary, so "/alt" cannot claim "/alphabet". */
static struct mounted_fs *fs_for_path(const char **path)
{
    struct mounted_fs *best = NULL;
    const char *best_rest = NULL;

    for (int i = 0; i < mount_count; i++) {
        struct mounted_fs *m = &mounts[i];
        if (!m->active) continue;
        if (strncmp(*path, m->prefix, m->prefix_len)) continue;
        const char *rest = *path + m->prefix_len;
        /* root "/" is a prefix of everything and means exactly that */
        if (m->prefix_len > 1 && *rest != '/' && *rest != '\0') continue;
        if (best && best->prefix_len >= m->prefix_len) continue;
        best = m;
        best_rest = rest;
    }
    if (!best) return NULL; /* no mount owns this path */
    while (*best_rest == '/') best_rest++;
    *path = best_rest;
    return best;
}

/* "a filesystem answers at /" is a property of the table, not a flag each
 * caller remembers to set (C51): every mount and every umount rederives it
 * from the active entries.  That is what stops a deactivated root from
 * leaving vfs_root_ready() claiming otherwise, and it is why no caller
 * writes disk_ready directly any more. */
static void refresh_root(void)
{
    disk_ready = false;
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && mounts[i].prefix_len == 1 && mounts[i].prefix[0] == '/')
            disk_ready = true;
}

/* Register a filesystem mount */
static int register_mount(struct fs_ops *ops, void *priv, const char *prefix)
{
    if (!ops || !priv || !prefix || prefix[0] != '/') return LNXRM_EINVAL;
    /* Two active entries under one prefix would make routing depend on
     * registration order, and umount() could not say which one it removed. */
    int slot = -1;
    for (int i = 0; i < mount_count; i++) {
        if (mounts[i].active && !strcmp(mounts[i].prefix, prefix)) return LNXRM_EFAIL;
        if (slot < 0 && !mounts[i].active) slot = i;
    }
      /* A deactivated slot is free again (C51): appending unconditionally spent
       * a slot of a fixed array per mount/umount pair, so the fourth pair would
       * lock mounting out of a table standing three quarters empty.  Order
       * carries no meaning -- routing takes the longest matching prefix, and two
       * mounts may not share a prefix at all (checked above). */
    if (slot < 0) {
        if (mount_count >= MAX_MOUNTS) return LNXRM_EFAIL;
        slot = mount_count++;
    }

    mounts[slot].ops = ops;
    mounts[slot].priv = priv;
    strncpy(mounts[slot].prefix, prefix, sizeof(mounts[slot].prefix) - 1);
    mounts[slot].prefix[sizeof(mounts[slot].prefix) - 1] = 0;
    mounts[slot].prefix_len = strlen(mounts[slot].prefix);
    mounts[slot].active = true;
    refresh_root();

    return 0;
}

/* Publish {ops, priv} under `prefix`.  The boot probe, the home-volume walk
 * and mount(58) share this one entry point so that a second mount point
 * cannot be wired up in a way umount() then cannot undo (C47). */
int vfs_mount_fs(struct fs_ops *ops, void *priv, const char *prefix)
{ return register_mount(ops, priv, prefix); }

/* Deactivate every mount at `prefix` (C47).
 *
 * Routing is all it does, and that is deliberate: the mount data is *shared*
 * with any other mount of the same volume (the root mount of a disk still
 * holds it), so releasing it here would free memory out from under a mount
 * that stays.  There is no fs-level release hook to call -- unmounting a
 * volume out of the table is a change of namespace, not of ownership.
 *
 * Sync first: after this returns the path is gone, so everything written
 * through it has to be durable before the last reference to the route is. */
static int umount_prefix(const char *prefix, const char *why)
{
    if (!prefix || prefix[0] != '/') return LNXRM_EINVAL;
    int n = 0;
    for (int i = 0; i < mount_count; i++) {
        if (!mounts[i].active || strcmp(mounts[i].prefix, prefix)) continue;
        mounts[i].active = false;
        n++;
        kprintf("[vfs] unmounted %s (%s)\n", prefix, why);
    }
    if (!n) return LNXRM_ENOENT;
    blk_cache_sync_all();

    /* "a filesystem answers at /" must be recomputed, not assumed: dropping
     * the root mount must not leave vfs_root_ready() claiming there is one,
     * or the boot self-test would assert on a root that no longer resolves. */
    refresh_root();
    return 0;
}

int vfs_umount(const char *prefix)
{ return umount_prefix(prefix, "umount"); }

/* Normalise a path: absolute paths pass through untouched (same pointer),
 * relative ones are prefixed with the task's cwd into `buf` -- cwd + '/'
 * + path, which is just '/' + path when the cwd is the root (the value
 * every task starts at, and the only value possible before a task exists,
 * so that is the shape the boot self-test pins).  A path that does not fit
 * is refused (NULL) rather than cut short -- a truncated path is a
 * *different* path, so the kernel would look up a file the caller never
 * named (C46).
 * NULL means "no room": every caller turns it into LNXRM_ENAMETOOLONG.
 * `bufsz < 2` cannot hold "/" plus its terminator, which is the same
 * refusal; nothing is written in that case (every real caller passes
 * 128 bytes).  The boot self-test (ktest/t_fs.c) pins both ends:
 * a path that fits is byte-exact and never touches the byte after the
 * terminator, an overlong one is refused without being partially written. */
static const char *abs_path(const char *path, char *buf, size_t bufsz)
{
    if (path[0] == '/') return path;
    const char *cwd = (current && current->cwd[0]) ? current->cwd : "/";
    if (cwd[0] == '/' && cwd[1] == 0) {
        /* cwd is "/": '/' + path, byte-for-byte what ktest/t_fs.c and
         * t_prop.c pin (they run before any chdir could move a cwd). */
        if (bufsz < 2) return NULL;
        buf[0] = '/';
        size_t i;
        for (i = 1; i < bufsz - 2 && path[i - 1]; i++) buf[i] = path[i - 1];
        buf[i] = 0;
        /* the loop stopped at the buffer, not at the end of the path -> no room */
        if (i >= bufsz - 2 && path[i - 1]) return NULL;
        return buf;
    }
    /* cwd elsewhere: cwd + '/' + path under the same refusal rule (the
     * fit test before any write, so a refusal leaves buf alone). */
    size_t cl = strlen(cwd), plen = strlen(path);
    if (cl + plen + 2 >= bufsz) return NULL;
    memcpy(buf, cwd, cl);
    buf[cl] = '/';
    memcpy(buf + cl + 1, path, plen + 1);
    return buf;
}

/* published for the boot self-test (ktest/t_fs.c): NULL when the
 * normalised path would not fit `buf` (C46 / LNXRM_ENAMETOOLONG) */
const char *vfs_abs_path(const char *path, char *buf, size_t bufsz)
{
    return abs_path(path, buf, bufsz);
}

/* ---- synthesised device nodes ----
 * FAT32 has no device files, so the nodes under /dev are built here instead
 * of living in a whole in-memory filesystem.  Elsewhere returns ENOENT. */
static int dev_getdent(void *mnt, void *dirnode, u64 *cookie, struct dirent_out *d)
{
    (void)mnt;
    (void)dirnode;
    if (*cookie) return LNXRM_EFAIL; /* exhausted */
    *cookie = 1;
    memset(d, 0, sizeof(*d));
    strncpy(d->name, "console", sizeof(d->name) - 1);
    d->name[sizeof(d->name) - 1] = 0;
    d->type = 3; /* DT_CHR */
    /* Synthesised node: there is no on-disk record, so give it a small
     * id from the reserved low range instead of leaving d_ino at 0. */
    d->ino = 1;
    return 0;
}

static struct fs_ops dev_ops = {
    .getdent = dev_getdent,
};

static int dev_lookup(const char *path, struct vnode *vn)
{
    char p[32];
    strncpy(p, path, sizeof(p) - 1);
    p[sizeof(p) - 1] = 0;
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') p[--n] = 0;

    if (!strcmp(p, "/dev")) {
        vn->type = V_DIR;
        vn->fs_data = NULL;
        vn->ops = &dev_ops;
        vn->mnt_data = NULL; /* not a real filesystem: there is no mount */
        vn->ino = 0;
        vn->ro = false;
        vn->nlink = 1;
        return 0;
    }
    if (!strcmp(p, "/dev/console")) {
        vn->type = V_CHR;
        vn->fs_data = NULL;
        vn->mnt_data = NULL;
        /* The id dev_getdent() reports for this very node: stat and
         * readdir must not disagree about who /dev/console is. */
        vn->ino = 1;
        vn->ro = false;
        vn->nlink = 1;
        return 0;
    }
    return LNXRM_ENOENT;
}

/* Resolve a path to a vnode, honouring O_CREAT and O_TRUNC.
 *
 * `follow` is false only for the final component (lstat/readlink): a
 * filesystem with symlinks then reports the link itself, while every
 * intermediate component still follows.  A filesystem without symlinks
 * leaves lookup_nofollow NULL and the ordinary lookup answers -- there is
 * nothing for it to stop at. */
static long vfs_lookup(const char *path, int flags, struct vnode *vn, bool follow)
{
    const char *p = path;
    memset(vn, 0, sizeof(*vn));
    if (!strcmp(path, "/")) {
        /* disk root when mounted at "/", otherwise nothing to serve */
        if (disk_ready) {
            struct mounted_fs *m = fs_for_path(&p);
            if (m && m->ops->lookup(m->priv, p, vn) == 0) {
                vn->mnt_data = m->priv; /* C39: the mount this node came from */
                vn->dev = (u64)(m - mounts) + 1; /* st_dev: slot 1.., 0 = no volume */
                return 0;
            }
        }
        return LNXRM_ENOENT;
    }

    struct mounted_fs *m = fs_for_path(&p);
    if (!m) return dev_lookup(path, vn); /* unmounted: virtual nodes only */
    struct fs_ops *ops = m->ops;
    void *mnt = m->priv;
    /* defensive: a corrupted ops table must not kill the system */
    extern bool kern_text_ptr(u64 p);
    if (!kern_text_ptr((u64)ops->lookup)) return LNXRM_ENOENT;
    int (*lookfn)(void *, const char *, struct vnode *) = ops->lookup;
    if (!follow && ops->lookup_nofollow) lookfn = ops->lookup_nofollow;
    int lrc = lookfn(mnt, p, vn);
    if (lrc < 0) {
        if (dev_lookup(path, vn) == 0) return 0; /* e.g. /dev/console */
        /* T-005: "the disk would not answer" is not "there is no such file"
         * and not "you may not create it" -- an unreadable directory has to
         * reach the caller as EIO, or open() hides a dead disk behind ENOENT.
         * M3 adds the path-shape answers a caller can act on: a component
         * that is not a directory, a symlink cycle, and a link expansion
         * that outgrows the walker.  Collapsing those to ENOENT would make
         * "loop" and "not a directory" indistinguishable from "missing". */
        if (lrc == LNXRM_EIO || lrc == LNXRM_ENOTDIR ||
            lrc == LNXRM_ELOOP || lrc == LNXRM_ENAMETOOLONG)
            return lrc;
        if (!(flags & O_CREAT)) return LNXRM_ENOENT;      /* ENOENT */
        int crc = ops->create(mnt, p);
        if (crc < 0)
            return crc == LNXRM_EIO ? LNXRM_EIO : LNXRM_EACCES; /* EACCES-ish */
        int rrc = lookfn(mnt, p, vn);
        if (rrc < 0) return rrc == LNXRM_EIO ? LNXRM_EIO : LNXRM_ENOENT;
        vn->size = 0;
    } else if ((flags & O_TRUNC) && vn->type == V_REG) {
        /* T-005: a truncation that did not happen must fail the open --
         * returning the file would hand the caller something it believes
         * is empty (and O_TRUNC on a file that cannot be written is an
         * I/O error, not a silent success). */
        if (ops->write(mnt, vn->fs_data, 0, NULL, 0) < 0) return LNXRM_EIO;
        vn->size = 0;
    }
    /* C39: every node that leaves here -- resolved, created or truncated --
     * carries the mount it was resolved through, so read/write/size/close
     * below never have to ask "which volume was that?" by matching ops.
     * The slot index rides along for stat's st_dev, numbered FROM ONE so
     * that 0 stays unambiguous: 0 means "this node has no volume behind
     * it" (a synthesised /dev node, an unmounted fallback), which slot 0
     * at "/". would otherwise also read as. */
    vn->mnt_data = m->priv;
    vn->dev = (u64)(m - mounts) + 1;
    return 0;
}

/* Wrap a resolved vnode in a struct file of the right flavour. */
static struct file *file_alloc(const struct vnode *vn, int flags)
{
    struct file *f = kmalloc(sizeof(*f));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    f->flags = flags;
    f->refcnt = 1;

    if (vn->type == V_CHR) {
        extern struct file_ops console_fops;
        f->ops = &console_fops;
        f->is_dir = false;
    } else if (vn->type == V_DIR) {
        extern struct file_ops dir_fops;
        f->ops = &dir_fops;
        f->is_dir = true;
        struct dir_iter *it = kmalloc(sizeof(*it));
        if (!it) { /* T-004: NULL is a real answer now, memset(NULL) is not */
            kfree(f);
            return NULL;
        }
        memset(it, 0, sizeof(*it));
        it->node = vn->fs_data;
        it->ops = vn->ops;
        it->mnt_data = vn->mnt_data; /* C39: same mount the node came from */
        f->priv = it;
    } else {
        extern struct file_ops reg_fops;
        f->ops = &reg_fops;
        f->priv = kmalloc(sizeof(*vn));
        if (!f->priv) {
            kfree(f);
            return NULL;
        }
        memcpy(f->priv, vn, sizeof(*vn));
    }
    return f;
}

long vfs_open_file(const char *path, int flags, struct file **out)
{
    char abuf[128];
    struct vnode vn;
    const char *p = abs_path(path, abuf, sizeof(abuf));
    if (!p) return LNXRM_ENAMETOOLONG;
    long err = vfs_lookup(p, flags, &vn, true);
    if (err < 0) return err;
    /* open(2) follows a final symlink, so a V_LNK here would mean the
     * filesystem ignored that; refuse rather than hand it a regular file's
     * byte doors with no data behind them. */
    if (vn.type == V_LNK) return LNXRM_ELOOP;

    struct file *f = file_alloc(&vn, flags);
    if (!f) return LNXRM_ENOMEM;
    *out = f;
    return 0;
}

/* stat's door: one lookup, the four numbers copied out, the node handed
 * straight back.  Deliberately NOT open-then-close -- that would cost a
 * struct file, an fd slot and (on O_CREAT paths) the side effect of
 * creating what was asked about -- and deliberately NOT a size snapshot
 * either: the size comes from the filesystem's own size op, the same
 * source vfs_file_size_now() uses, so a file this process has just
 * written reports the length it has NOW rather than the one the lookup
 * that opened it took (see the header comment on vfs_attr).
 *
 * flags is 0: a stat never creates and never truncates, so the O_CREAT
 * arm of vfs_lookup() is unreachable from here and asking for a missing
 * path is ENOENT, not an empty file nobody wanted. */
static long stat_path(const char *path, struct vfs_attr *out, bool follow)
{
    char abuf[128];
    struct vnode vn;

    if (!path || !out) return LNXRM_EINVAL;
    const char *p = abs_path(path, abuf, sizeof(abuf));
    if (!p) return LNXRM_ENAMETOOLONG;
    long err = vfs_lookup(p, 0, &vn, follow);
    if (err < 0) return err;

    out->type = vn.type;
    out->ino = vn.ino;
    out->dev = vn.dev;
    out->ro = vn.ro;
    out->nlink = vn.nlink ? vn.nlink : 1;
    /* Directories have no byte length in this kernel (getdent is their
     * door), and a synthesised /dev node carries no ops at all -- the
     * lookup's own zeroed size is the honest answer for both.  A symlink
     * reports its target's length, the number readlink returns. */
    out->size = vn.type != V_DIR && vn.ops && vn.ops->size
                    ? vn.ops->size(vn.mnt_data, vn.fs_data)
                    : vn.size;

    /* C40: the node belongs to the filesystem -- release it exactly the
     * way sys_close does, and only if it has a release op (a /dev node
     * has none, its fs_data is NULL). */
    if (vn.ops && vn.ops->close_node) vn.ops->close_node(vn.mnt_data, vn.fs_data);
    return 0;
}

long vfs_stat_path(const char *path, struct vfs_attr *out)
{ return stat_path(path, out, true); }

long vfs_stat_path_nofollow(const char *path, struct vfs_attr *out)
{ return stat_path(path, out, false); }

size_t vfs_file_size(struct file *f)
{
    /* C42: a character device carries no backing vnode -- file_alloc()
     * leaves priv NULL for V_CHR -- so there is no size to report. */
    if (!f || f->is_dir) return 0;
    struct vnode *vn = f->priv;
    if (!vn) return 0;
    return vn->size;
}

long vfs_read_file(struct file *f, void *buf, size_t n)
{ return f->ops->read(f, buf, n); }

/* Positional read/write on a REGULAR file: straight to the filesystem's
 * node op at `off`, with no cursor involved.  Both check the descriptor's
 * access mode themselves -- this is the same door reg_read/reg_write
 * guard, just without the f->pos half, so an O_WRONLY descriptor still
 * cannot be used to fill a page and an O_RDONLY one still cannot be used
 * to write one back. */
long vfs_pread(struct file *f, void *buf, size_t n, u64 off)
{
    if (!f || f->is_dir || !f->priv || !buf) return LNXRM_EINVAL;
    int mode = f->flags & (O_RDONLY | O_WRONLY | O_RDWR);
    if (mode != O_RDONLY && mode != O_RDWR) return LNXRM_EBADF;
    struct vnode *vn = f->priv;
    if (!vn->ops || !vn->ops->read) return LNXRM_EINVAL;
    return vn->ops->read(vn->mnt_data, vn->fs_data, off, buf, n);
}

long vfs_pwrite(struct file *f, const void *buf, size_t n, u64 off)
{
    /* `!buf` is refused even for n == 0 on purpose: fat_write() reads a
     * NULL buffer with a zero length as O_TRUNC and EMPTIES the file, so a
     * zero-byte positional write with no buffer would be a truncation
     * nobody asked for. */
    if (!f || f->is_dir || !f->priv || !buf) return LNXRM_EINVAL;
    int mode = f->flags & (O_RDONLY | O_WRONLY | O_RDWR);
    if (mode != O_WRONLY && mode != O_RDWR) return LNXRM_EBADF;
    struct vnode *vn = f->priv;
    if (!vn->ops || !vn->ops->write) return LNXRM_EINVAL;
    return vn->ops->write(vn->mnt_data, vn->fs_data, off, buf, n);
}

/* C43: dropping a reference must never take the count below zero.
 *
 * The plain `fetch_and_sub(...) > 1` form answers "you were the last holder"
 * for *every* value <= 1, so a close that arrived after the count was already
 * 0 -- a double close, or a caller that forgot to pair its dup -- ran the
 * count to -1 and freed a struct file someone might still hold.  Nothing in
 * the fd layer ever produces that state, which is exactly why it went
 * unnoticed: the invariant lived in "sys_close clears the slot first", not
 * here.
 *
 * The compare-and-swap loop only commits a drop the caller actually owns.
 * A count of 0 or less means there is nothing left to drop: the file is
 * left exactly as it was and the extra close is reported, so the bug shows
 * up as a log line rather than as a use-after-free.  The count can still be
 * *written* negative by a test driving it directly -- it just can never be
 * driven further down from here. */
void vfs_close_file(struct file *f)
{
    if (!f) return;
    int prev;
    do {
        prev = f->refcnt;
        if (prev <= 0) {
            kprintf("[vfs] close: refcnt=%d, nothing left to drop -- ignoring "
                    "the extra close (%p)\n",
                    prev, f);
            return;
        }
    } while (!__sync_bool_compare_and_swap(&f->refcnt, prev, prev - 1));
    if (prev > 1) return;
    if (f->ops && f->ops->close) f->ops->close(f);
    /* Every MAP_SHARED frame cached for this file goes with it.  A VMA
     * holds a reference on its file for as long as the range is mapped, so
     * reaching this line means no mapping of this file survives anywhere;
     * mappings that were already unmapped dropped their own frame reference
     * then, so dropping the cache's reference here can never free a frame
     * some PTE still names. */
    filepage_drop_file(f);
    kfree(f);
}

/* ---------------- fd-level operations ---------------- */
static struct file *fd_get(int fd)
{
    if (fd < 0 || fd >= NR_FDS || !current->fds[fd]) return NULL;
    return current->fds[fd];
}

long sys_open(const char *path, int flags)
{
    struct file *f = NULL;
    long err = vfs_open_file(path, flags, &f);
    if (err < 0) return err;
    for (int i = 0; i < NR_FDS; i++) {
        if (!current->fds[i]) {
            current->fds[i] = f;
            return i;
        }
    }
    vfs_close_file(f);
    return LNXRM_EMFILE;
}

long sys_close(int fd)
{
    struct file *f = fd_get(fd);
    if (!f) return LNXRM_EBADF;
    /* C27: a read/write file's last fd going away is the natural moment
     * to promise durability -- the door is cheap when nothing is staged.
     * Directories and character devices have no data to lose. */
    bool data = !f->is_dir && f->priv != NULL;
    current->fds[fd] = NULL;
    vfs_close_file(f);
    if (data) blk_cache_sync_all();
    return 0;
}

/* C27: SYS_sync -- hand every cached dirty sector of every device to its
 * device before returning, then report what the last failing one said.
 * Nothing is staged anymore when this answers 0. */
long sys_sync(void)
{
    return blk_cache_sync_all();
}

long sys_dup2(int oldfd, int newfd)
{
    if (oldfd == newfd) return fd_get(oldfd) ? newfd : LNXRM_EBADF;
    struct file *f = fd_get(oldfd);
    if (!f || newfd < 0 || newfd >= NR_FDS) return LNXRM_EBADF;
    if (current->fds[newfd]) sys_close(newfd);
    current->fds[newfd] = f;
    __sync_fetch_and_add(&f->refcnt, 1);
    return newfd;
}

long sys_lseek(int fd, long off, int whence)
{
    struct file *f = fd_get(fd);
    long base;

    if (!f) return LNXRM_EBADF;
    switch (whence) {
    case LNXRM_SEEK_SET: base = 0; break;
    case LNXRM_SEEK_CUR: base = (long)f->pos; break;
    case LNXRM_SEEK_END: base = (long)vfs_file_size(f); break;
    default: return LNXRM_EINVAL;
    }
    if (base + off < 0) return LNXRM_EINVAL; /* no negative offsets */
    f->pos = (u64)(base + off);
    return (long)f->pos;
}

long sys_mkdir(const char *path)
{
    char abuf[128];
    const char *norm = abs_path(path, abuf, sizeof(abuf));
    if (!norm) return LNXRM_ENAMETOOLONG;
    path = norm;
    const char *p = path;
    struct mounted_fs *m = fs_for_path(&p);
    if (!m || !m->ops->mkdir) return LNXRM_ENOSYS;
    return m->ops->mkdir(m->priv, p);
}

long sys_unlink(const char *path)
{
    char abuf[128];
    const char *norm = abs_path(path, abuf, sizeof(abuf));
    if (!norm) return LNXRM_ENAMETOOLONG;
    path = norm;
    const char *p = path;
    struct mounted_fs *m = fs_for_path(&p);
    if (!m || !m->ops->unlink) return LNXRM_ENOSYS;
    return m->ops->unlink(m->priv, p);
}

long sys_rmdir(const char *path)
{
    char abuf[128];
    const char *norm = abs_path(path, abuf, sizeof(abuf));
    if (!norm) return LNXRM_ENAMETOOLONG;
    path = norm;
    const char *p = path;
    struct mounted_fs *m = fs_for_path(&p);
    if (!m || !m->ops->rmdir) return LNXRM_ENOSYS;
    return m->ops->rmdir(m->priv, p);
}

/* symlink(66): `target` is the link's CONTENT and is never normalised --
 * it may be relative, absolute, or point at nothing.  Only the path that
 * receives the link goes through abs_path(). */
long sys_symlink(const char *target, const char *path)
{
    char abuf[128];
    if (!target) return LNXRM_EINVAL;
    const char *norm = abs_path(path, abuf, sizeof(abuf));
    if (!norm) return LNXRM_ENAMETOOLONG;
    path = norm;
    const char *p = path;
    struct mounted_fs *m = fs_for_path(&p);
    if (!m || !m->ops->symlink) return LNXRM_ENOSYS;
    return m->ops->symlink(m->priv, target, p);
}

/* link(67): both ends must resolve through ONE mount -- a directory entry
 * cannot name an inode on another device -- and neither final component is
 * dereferenced (a hard link to a symlink names the symlink itself). */
long sys_link(const char *oldpath, const char *newpath)
{
    char abuf1[128], abuf2[128];
    const char *o = abs_path(oldpath, abuf1, sizeof(abuf1));
    const char *n = abs_path(newpath, abuf2, sizeof(abuf2));
    if (!o || !n) return LNXRM_ENAMETOOLONG;
    oldpath = o;
    newpath = n;
    const char *p1 = oldpath, *p2 = newpath;
    struct mounted_fs *m1 = fs_for_path(&p1);
    struct mounted_fs *m2 = fs_for_path(&p2);
    if (!m1 || !m2) return LNXRM_ENOENT;
    if (m1 != m2) return LNXRM_EXDEV;
    if (!m1->ops->link) return LNXRM_ENOSYS;
    return m1->ops->link(m1->priv, p1, p2);
}

/* readlink(68): the path names the link (the final component is not
 * followed), and the target lands in the caller's buffer with no
 * terminator.  Longer targets are truncated to the buffer -- readlink's
 * own contract; the kernel copies through a fixed 256-byte scratch because
 * the largest target symlink(66) accepts is 255 bytes. */
long sys_readlink(const char *path, char *ubuf, size_t len)
{
    char abuf[128];
    char kbuf[256];
    struct vnode vn;

    if (!path || !ubuf) return LNXRM_EFAULT;
    if (!len) return LNXRM_EINVAL;
    const char *norm = abs_path(path, abuf, sizeof(abuf));
    if (!norm) return LNXRM_ENAMETOOLONG;
    long err = vfs_lookup(norm, 0, &vn, false);
    if (err < 0) return err;

    size_t want = len < sizeof(kbuf) ? len : sizeof(kbuf);
    long got = LNXRM_EINVAL;
    if (vn.type == V_LNK && vn.ops && vn.ops->readlink)
        got = vn.ops->readlink(vn.mnt_data, vn.fs_data, kbuf, want);
    if (vn.ops && vn.ops->close_node) vn.ops->close_node(vn.mnt_data, vn.fs_data);
    if (got < 0) return got;
    if (copy_to_user(ubuf, kbuf, (size_t)got) < 0) return LNXRM_EFAULT;
    return got;
}

/* Route a two-path namespace operation to the filesystem owning both ends. */
static long vfs_rename_path(const char *oldpath, const char *newpath)
{
    char abuf1[128], abuf2[128];
    const char *o = abs_path(oldpath, abuf1, sizeof(abuf1));
    const char *n = abs_path(newpath, abuf2, sizeof(abuf2));
    if (!o || !n) return LNXRM_ENAMETOOLONG;
    oldpath = o;
    newpath = n;
    const char *p1 = oldpath, *p2 = newpath;
    struct mounted_fs *m1 = fs_for_path(&p1);
    struct mounted_fs *m2 = fs_for_path(&p2);
    if (!m1 || !m2) return LNXRM_ENOENT;
    /* C39: the ends are compared as *mounts*, not as ops tables.  Two
     * mounts of one filesystem type are still two volumes, and a rename
     * that crossed them would have to move a cluster chain between
     * devices -- EXDEV is what rename(2) says about that. */
    if (m1 != m2) return LNXRM_EXDEV;
    if (!m1->ops->rename) return LNXRM_ENOSYS;
    return m1->ops->rename(m1->priv, p1, p2);
}

long sys_rename(const char *oldpath, const char *newpath)
{ return vfs_rename_path(oldpath, newpath); }

/* ---- cwd: chdir(49) / getcwd(50) ----
 *
 * One field in struct task (sched.h) is the whole story: abs_path() above
 * prepends it to every relative path, and chdir is the only writer.
 * "." and ".." are resolved HERE, lexically, so the filesystem never sees
 * them: fat_resolve_path() matches names with strcasecmp and has no idea
 * what ".." means -- the dot records it writes exist for rmdir's emptiness
 * scan, not as a path language.  The flip side, spelled out because it is
 * a real behaviour: "/nope/.." is collapsed to "/" without ever proving
 * /nope existed.  Whatever survives the walk is checked with a regular
 * stat before the cwd moves, so you can only stand in a directory that
 * exists and really is one. */
long sys_chdir(const char *path)
{
    char abuf[128], nbuf[128];
    struct vfs_attr a;

    if (!path || !path[0]) return LNXRM_ENOENT; /* POSIX: "" is ENOENT */
    const char *abs = abs_path(path, abuf, sizeof(abuf));
    if (!abs) return LNXRM_ENAMETOOLONG;

    /* lexical walk: skip "." and empty components, pop on "..", copy the
     * rest -- each component arrives as '/' + name, so the answer is a
     * normalised absolute path even when the input was not. */
    size_t nl = 0;
    nbuf[0] = 0;
    const char *p = abs;
    for (;;) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *s = p;
        while (*p && *p != '/') p++;
        size_t clen = (size_t)(p - s);
        if (clen == 1 && s[0] == '.') continue;
        if (clen == 2 && s[0] == '.' && s[1] == '.') {
            while (nl > 0 && nbuf[nl - 1] != '/') nl--; /* drop the name */
            if (nl > 0) nl--;                           /* and its '/' */
            nbuf[nl] = 0;
            continue;
        }
        if (nl + 1 + clen + 1 > sizeof(nbuf)) return LNXRM_ENAMETOOLONG;
        nbuf[nl++] = '/';
        memcpy(nbuf + nl, s, clen);
        nl += clen;
        nbuf[nl] = 0;
    }
    if (nl == 0) { nbuf[0] = '/'; nbuf[1] = 0; nl = 1; } /* ".", ".." at "/" */

    long err = vfs_stat_path(nbuf, &a);
    if (err < 0) return err;              /* ENOENT / EIO, as stat says */
    if (a.type != V_DIR) return LNXRM_ENOTDIR;

    memcpy(current->cwd, nbuf, nl + 1); /* nl counts the text, +1 the NUL */
    return 0;
}

/* getcwd(50): the cwd back to user space, NUL-terminated.  Answers 0 on
 * success (the kernel's usual "no news is good news") rather than Linux's
 * byte count, and LNXRM_ERANGE when the caller's buffer cannot hold the
 * whole answer -- a cwd never has a reason to exceed 127 bytes (chdir
 * refuses the walk above at exactly that), so one 128-byte buffer always
 * fits it. */
long sys_getcwd(char *ubuf, size_t len)
{
    const char *cwd = (current && current->cwd[0]) ? current->cwd : "/";
    size_t n = strlen(cwd);

    if (!ubuf) return LNXRM_EFAULT;
    if (n + 1 > len) return LNXRM_ERANGE;
    if (copy_to_user(ubuf, cwd, n + 1) < 0) return LNXRM_EFAULT;
    return 0;
}

long sys_read(int fd, void *ubuf, size_t n)
{
    struct file *f = fd_get(fd);
    if (!f) return LNXRM_EBADF;
    if (f->is_dir) return LNXRM_EFAIL;
    /* A descriptor whose flavour has no read door (the write end of a
     * pipe) says EBADF before any pointer is touched -- the fd gate runs
     * first, exactly as it does for a bad fd. */
    if (!f->ops->read) return LNXRM_EBADF;
      /* Per-syscall stack buffer: a static kbuf would be shared by all tasks and
       * break under concurrent reads (SMP + preemption). */
    char kbuf[4096];
    if (n > sizeof(kbuf)) n = sizeof(kbuf);
    /* Validate the whole (clamped) destination BEFORE reading: a bad
     * pointer must fail without consuming the file position.  The old
     * order read first and copied after, so read(fd, bad, 16) answered
     * EFAULT having already skipped 16 bytes -- data lost on a typo.
     * (2026-10-20) */
    if (n && !user_ptr_writable((u64)ubuf, n)) return LNXRM_EFAULT;
    long r = f->ops->read(f, kbuf, n);
    if (r > 0 && copy_to_user(ubuf, kbuf, r) < 0) return LNXRM_EFAULT;
    return r;
}

long sys_write(int fd, const void *ubuf, size_t n)
{
    struct file *f = fd_get(fd);
    if (!f) return LNXRM_EBADF;
    /* Symmetric with sys_read: no write door (the read end of a pipe) is
     * EBADF, not a NULL call and not a silent success. */
    if (!f->ops->write) return LNXRM_EBADF;
    char kbuf[4096];
    if (n > sizeof(kbuf)) n = sizeof(kbuf);
    if (copy_from_user(kbuf, ubuf, n) < 0) return LNXRM_EFAULT;
    return f->ops->write(f, kbuf, n);
}

long sys_getdent(int fd, void *ubuf, size_t len)
{
    struct file *f = fd_get(fd);
    if (!f || !f->is_dir) return LNXRM_EBADF;
    char kbuf[1024];
    if (len > sizeof(kbuf)) len = sizeof(kbuf);
    /* Same rule as sys_read, for the directory cookie instead of a file
     * offset: the destination is validated before the iterator moves, so
     * a bad pointer cannot eat a directory entry. (2026-10-20) */
    if (len && !user_ptr_writable((u64)ubuf, len)) return LNXRM_EFAULT;
    long r = f->ops->getdent(f, kbuf, len);
    if (r > 0 && copy_to_user(ubuf, kbuf, r) < 0) return LNXRM_EFAULT;
    return r;
}

/* ---------------- generic file/dir fops bridging to fs_ops -------------- */

/* C41: the size the fs reports right now -- the fs size op when one is
 * provided, else the open-time snapshot (e.g. a dev vnode has none). */
static u64 vn_size_now(struct file *f)
{
    struct vnode *vn = f->priv;
    if (!vn || f->is_dir) return 0;
    return vn->ops && vn->ops->size ? vn->ops->size(vn->mnt_data, vn->fs_data)
                                    : vn->size;
}

/* The published half of the same answer, for a caller that must not be
 * fooled by a descriptor's own writes (see the declaration in vfs.h). */
u64 vfs_file_size_now(struct file *f)
{
    if (!f) return 0;
    return vn_size_now(f);
}

      /* C41: an fd's access mode decides what it serves.  An O_RDONLY
       * descriptor that could be written would hand a stale or foreign record a
       * silent rewrite, and an ignored O_APPEND would let a write clobber
       * wherever the descriptor happened to be seeked. */
static long reg_read(struct file *f, void *buf, size_t n)
{
    int mode = f->flags & (O_RDONLY | O_WRONLY | O_RDWR);
    if (mode != O_RDONLY && mode != O_RDWR) return LNXRM_EBADF;
    struct vnode *vn = f->priv;
    long r = vn->ops->read(vn->mnt_data, vn->fs_data, f->pos, buf, n);
    if (r > 0) f->pos += r;
    return r;
}

static long reg_write(struct file *f, const void *buf, size_t n)
{
    int mode = f->flags & (O_RDONLY | O_WRONLY | O_RDWR);
    if (mode != O_WRONLY && mode != O_RDWR) return LNXRM_EBADF;
    /* C41: O_APPEND lands at the fs's *current* end -- the snapshot the
     * open took can already be behind, and other handles may have grown
     * the file since. */
    if (f->flags & O_APPEND)
        f->pos = vn_size_now(f);
    struct vnode *vn = f->priv;
    long r = vn->ops->write(vn->mnt_data, vn->fs_data, f->pos, buf, n);
    if (r > 0) f->pos += r;
    return r;
}

static long dir_getdent(struct file *f, void *buf, size_t n)
{
    struct dir_iter *it = f->priv;
    struct dirent_out d;
    long cnt = 0;
    char *p = buf;
    /* C44: a buffer that cannot hold one record is not an empty answer --
     * a caller wanting data would busy-wait on 0 forever.  Refuse it; a
     * dead scan still outranks the refusal once the answer is possible. */
    if (n < sizeof(struct lnxrm_dirent)) return LNXRM_EINVAL;
    /* T-005: the scan already died -- keep saying so.  Restarting from the
     * old cookie would present the unread remainder as "end of directory". */
    if (it->err < 0) return it->err;
    while ((size_t)(cnt + (long)sizeof(struct lnxrm_dirent)) <= n) {
        int (*fn)(void *, void *, u64 *, struct dirent_out *) =
            it->ops ? it->ops->getdent : NULL;

        if (!fn) break;

        /* Zero first: d_ino must never be whatever was on the stack if a
         * filesystem leaves it unset. */
        memset(&d, 0, sizeof(d));
        int rc = fn(it->mnt_data, it->node, &it->cookie, &d);
        if (rc < 0) {
            /* Surface it now if nothing was gathered yet, else on the next
             * call -- either way a failed read is never a clean end-of-dir. */
            it->err = rc;
            return cnt ? cnt : rc;
        }
        if (rc == 0) break; /* the filesystem says the listing ended */
        struct lnxrm_dirent e;
        memset(&e, 0, sizeof(e));
        e.d_ino = d.ino;
        strncpy(e.d_name, d.name, 55);
        e.d_type = d.type;
        memcpy(p + cnt, &e, sizeof(e));
        cnt += sizeof(e);
    }
    return cnt;
}

static int noop_close(struct file *f)
{ (void)f; return 0; }

static long noop_read(struct file *f, void *buf, size_t n)
{
    (void)f;
    (void)buf;
    (void)n;
    return LNXRM_EFAIL;
}
static long noop_write(struct file *f, const void *buf, size_t n)
{
    (void)f;
    (void)buf;
    (void)n;
    return LNXRM_EFAIL;
}

static int dir_close(struct file *f)
{
    struct dir_iter *it = f->priv;
    if (it && it->ops && it->ops->close_node) /* C40: release the fs node too */
        it->ops->close_node(it->mnt_data, it->node);
    kfree(f->priv);
    return 0;
}

/* C40: a regular file's close releases everything the open took: the fs
 * node (the fs decides how, via close_node) and the ~48-byte vnode copy
 * here.  The refcount gate in vfs_close_file guarantees this runs exactly
 * once.  Exported (include/sys/vfs.h) for kernel/fs/shm.c, which shares
 * this door but not reg_fops' read/write. */
int reg_close(struct file *f)
{
    struct vnode *vn = f->priv;
    if (vn && vn->ops && vn->ops->close_node)
        vn->ops->close_node(vn->mnt_data, vn->fs_data);
    kfree(f->priv);
    f->priv = NULL;
    return 0;
}

struct file_ops console_fops = {
    .read = console_read,
    .write = console_write,
    .close = noop_close,
};

struct file_ops reg_fops = {
    .read = reg_read,
    .write = reg_write,
    .close = reg_close,
};

struct file_ops dir_fops = {
    .read = noop_read,
    .write = noop_write,
    .getdent = dir_getdent,
    .close = dir_close,
};

/* console character device */
long console_read(struct file *f, void *buf, size_t n)
{
    char *p = buf;
    size_t got = 0;
    extern int lnxrm_uart_trygetc(void);
    while (got < n) {
        int c = input_pop();
        if (c < 0) c = lnxrm_uart_trygetc(); /* polled fallback */
        if (c >= 0) {
            p[got++] = (char)c;
            if (c == '\n') break;
            continue;
        }

        /* No input available.  A signal (EINTR) beats sleeping. */
        if (current && current->signal_pending) return got ? (long)got : -4; /* -EINTR */

        /* Sleep until the next tick (1 jiffy safety net) or until
         * input_push() wakes us via console_waiter.  Arm the waiter
         * AFTER setting SLEEPING so a racing push either sees
         * T_SLEEPING and wakes us, or leaves a char that the recheck
         * below / the next loop iteration will pick up. */
        if (!current) return got ? (long)got : -5; /* -EIO, no task context */

        current->state = T_SLEEPING;
        current->sleep_until = jiffies + 1;
        console_waiter_arm(current);
        /* Recheck once more with the waiter armed: an input_push that
         * landed between the empty check and T_SLEEPING would not have
         * woken us (state wasn't SLEEPING yet) — but the char is now
         * in the ring. */
        c = input_pop();
        if (c < 0) c = lnxrm_uart_trygetc();
        if (c >= 0) {
            current->state = T_RUNNING;
            console_waiter_disarm(current);
            p[got++] = (char)c;
            if (c == '\n') break;
            continue;
        }

        runqueue_remove(current); /* off-queue invariant before sleep */
        schedule();
        console_waiter_disarm(current);
        current->state = T_RUNNING;
    }
    return got;
}

long console_write(struct file *f, const void *buf, size_t n)
{
    /* Shares print_lock with kprintf so lines from two CPUs cannot
     * interleave. Chunked: console_putc polls the UART, so one big
     * write would otherwise hold IRQs off for its whole duration. */
    const char *p = buf;
    size_t left = n;
    while (left) {
        size_t chunk = left > 64 ? 64 : left;
        u64 flags;
        console_out_lock(&flags);
        for (size_t i = 0; i < chunk; i++) console_putc(p[i]);
        console_out_unlock(flags);
        p += chunk;
        left -= chunk;
    }
    return n;
}

/* ---------------- boot-time mounting ---------------- */
void vfs_init(void)
{
    blk_cache_init();
}

/* True once a real filesystem answers at "/".  Lets the boot self-test skip
 * root-path assertions on a diskless boot instead of reporting them failed. */
bool vfs_root_ready(void) { return disk_ready; }

/* Is that root the on-disk FAT32 volume?  The boot self-test asks before
 * filling the volume to provoke ENOSPC: a volume with no bottom to hit would
 * walk straight into the OOM tests' territory.  A diskless boot answers
 * nothing at "/", so the question still has a false answer worth asking for.
 * (2026-10-20) */
/* The ops table of whatever owns "/", or NULL on a diskless boot.  Both
 * vfs_root_is_*() answers are this one lookup with a different name on the
 * end: "is the root this filesystem" is one question about one mount entry. */
static struct fs_ops *root_ops(void)
{
    for (int i = 0; i < mount_count; i++) {
        if (!mounts[i].active || mounts[i].prefix_len != 1 || mounts[i].prefix[0] != '/')
            continue;
        return mounts[i].ops;
    }
    return NULL;
}

bool vfs_root_is_fat(void) { return root_ops() == &fat32_ops; }

/* Is that root the on-disk ext2 volume?  The S2 counterpart of
 * vfs_root_is_fat(): the boot self-test asks which filesystem owns "/"
 * before making assertions that hold on only one of them (free-space
 * accounting, mnt_data identity), because "/" has been ext2 since S2 and
 * FAT32 only when some other image says so.  A diskless boot answers false,
 * like the FAT one.  (2026-11-20) */
bool vfs_root_is_ext2(void) { return root_ops() == &ext2_ops; }

      /* The block registry: every device the system knows about, in the order
       * diskinfo reports them.  A driver's device and a parsed partition are
       * registered the same way -- a partition *is* a device, with its own name
       * and its own bounds (C28).
       *
       * The table has a fixed capacity because it is a fixed array, not because
       * a full table is a usable state: once it fills, blk_register() refuses the
       * newcomer and says so.  It never accepts a device and then drops it on
       * the floor.
       *
       * Returns 0 when `b` is in the table, LNXRM_EFAIL when it could not be
       * taken (full or not a device).  Callers that must have their device
       * visible -- the boot disks -- get a loud refusal instead of silently
       * having no disk. */
static struct blkdev *blk_list[BLK_MAX];
static int blk_count;

int blk_register(struct blkdev *b)
{
    if (!b || !b->name) return LNXRM_EFAIL;
    if (blk_count >= BLK_MAX) {
        kprintf("[blk] %s NOT registered: the %d-slot table is full\n", b->name, BLK_MAX);
        return LNXRM_EFAIL;
    }
    blk_list[blk_count++] = b;
    kprintf("[blk] registered %s (%llu sectors, %llu MiB)\n", b->name, b->num_sectors,
            b->num_sectors / 2048);
    return 0;
}

#ifdef CONFIG_KTEST
/* C28 test support: hand the registry over to a case (the table is emptied
 * and the real devices parked here) and take it back.  A case that drives
 * blk_register() to capacity must not leave its dummy devices behind --
 * diskinfo publishes whatever is left in the table.  Never runs while a
 * task exists, so nothing can observe the empty table. */
static struct blkdev *blk_parked[BLK_MAX];
static int blk_parked_n;

int blk_registry_take(void)
{
    blk_parked_n = blk_count;
    for (int i = 0; i < blk_count; i++) blk_parked[i] = blk_list[i];
    blk_count = 0;
    return blk_parked_n;
}

void blk_registry_put(void)
{
    blk_count = blk_parked_n < BLK_MAX ? blk_parked_n : BLK_MAX;
    for (int i = 0; i < blk_count; i++) blk_list[i] = blk_parked[i];
    blk_parked_n = 0;
}

int blk_registry_count(void) { return blk_count; }

struct blkdev *blk_registry_at(int i)
{ return (i >= 0 && i < blk_count) ? blk_list[i] : NULL; }
#endif

int blk_list_all(void *ubuf, int max)
{
    if (max < 0) return LNXRM_EINVAL;
    int n = blk_count < max ? blk_count : max;
          /* Validate the whole record range up front: the per-entry copy below
           * would otherwise answer a bad destination with the count written so
           * far -- 0, indistinguishable from "no devices registered". */
    if (n && !user_ptr_writable((u64)ubuf, (u64)n * 28)) return LNXRM_EFAULT;
    for (int i = 0; i < n; i++) {
        struct blkdev *b = blk_list[i];
        /* pack: name[16] + sector_size(u32) + num_sectors(u64) = 28 bytes */
        char tmp[28];
        memset(tmp, 0, sizeof(tmp));
        int len = 0;
        while (b->name[len] && len < 15) tmp[len] = b->name[len], len++;
        *(u32 *)(tmp + 16) = b->sector_size;
        *(u64 *)(tmp + 20) = b->num_sectors;
        if (copy_to_user((char *)ubuf + i * 28, tmp, 28) < 0) return i;
    }
    return n;
}

/* ---- C51: which volume goes where ------------------------------------
 *
 * Two rules, and the second is the one that makes the first safe:
 *   1. a volume is placed by home_volume(): "/" only to a volume that
 *      carries /bin/init -- the disk this kernel can actually spawn pid 1
 *      from -- and every other volume to the first free /mnt[N];
 *   2. "a filesystem answers at /" is derived from the table
 *      (refresh_root()), never asserted by a caller.
 * Before this, the first mountable volume took "/" whatever was on it: a
 * data disk could not boot anyone (no /bin/init), yet it squatted at the
 * root path, and the home-volume walk then had to work around it (C47) to
 * make room for the disk that does carry one. */

/* Is `prefix` already an active mount? */
static bool prefix_taken(const char *prefix)
{
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && !strcmp(mounts[i].prefix, prefix)) return true;
    return false;
}

/* How many mounts are live -- the table's real occupancy, since a slot an
 * umount left behind is reusable (C51, register_mount()). */
static int mounts_active(void)
{
    int n = 0;
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active) n++;
    return n;
}

/* mount(58) core: resolve `devname` in the block registry and probe ONLY
 * ext2/FAT32 on that exact device.  It never walks partitions and never
 * falls back to another volume: "the disk has a partition table" is not a
 * reason to mount one of its partitions behind the caller's back.  All
 * refusal checks run before the probe, so a rejected mount changes neither
 * the namespace nor the registry.  "/" is the boot root -- mount will not
 * replace it, and umount will not remove it. */
int vfs_mount_dev(const char *devname, const char *prefix)
{
    if (!devname || !devname[0] || !prefix || prefix[0] != '/') return LNXRM_EINVAL;
    if (prefix[1] == 0) return LNXRM_EINVAL;

    size_t plen = strlen(prefix);
    if (plen >= sizeof(mounts[0].prefix)) return LNXRM_ENAMETOOLONG;
    if (prefix[plen - 1] == '/') return LNXRM_EINVAL;
    if (prefix_taken(prefix)) return LNXRM_EEXIST;
    if (mounts_active() >= MAX_MOUNTS) return LNXRM_ENOSPC;

    struct blkdev *bd = NULL;
    for (int i = 0; i < blk_count; i++) {
        if (!strcmp(blk_list[i]->name, devname)) {
            bd = blk_list[i];
            break;
        }
    }
    if (!bd) return LNXRM_ENOENT;

    blk_cache_flush(bd);
    void *priv = ext2_mount(bd);
    struct fs_ops *ops = &ext2_ops;
    if (!priv) {
        priv = fat_mount(bd);
        ops = &fat32_ops;
    }
    if (!priv) {
        kprintf("[vfs] mount %s at %s refused: not ext2/FAT32\n", devname, prefix);
        return LNXRM_EINVAL;
    }

    int rc = register_mount(ops, priv, prefix);
    if (rc == 0)
        kprintf("[vfs] %s mounted at %s (device %s, explicit)\n",
                ops == &ext2_ops ? "ext2" : "FAT32", prefix, devname);
    return rc;
}

/* Does this volume carry the program the kernel spawns as pid 1?  Asked by
 * a direct lookup, not by mounting the candidate at "/" and looking there:
 * that would put a data disk in the root slot first and displace it
 * afterwards, and every path lookup in between would resolve through a
 * volume that cannot be booted from. */
static bool volume_has_init(struct fs_ops *ops, void *priv)
{
    if (!ops || !ops->lookup || !priv) return false;
    struct vnode vn;
    memset(&vn, 0, sizeof(vn)); /* a failed lookup hands out no node (fs_data stays NULL) */
    int rc = ops->lookup(priv, "bin/init", &vn);
    if (vn.fs_data && ops->close_node) ops->close_node(priv, vn.fs_data);
    return rc == 0 && vn.type == V_REG;
}

/* Where a volume may be mounted, in preference order.  Four entries is not
 * a coincidence: it is MAX_MOUNTS, so "some prefix here is free" and "the
 * table still has room" are the same statement. */
static const char *const home_prefixes[MAX_MOUNTS] = {"/", "/mnt", "/mnt2", "/mnt3"};

static const char *home_volume(bool has_init)
{
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (prefix_taken(home_prefixes[i])) continue;
        /* "/" is not a data slot: an init-less disk mounted there would
         * displace nothing -- it would just leave every path resolving
         * through a volume with no pid 1 in it. */
        if (i == 0 && !has_init) continue;
        return home_prefixes[i];
    }
    return NULL;
}

/* Find the first volume on `bd` that can be mounted -- whole disk first
 * (the shipped image is a superfloppy), then each MBR partition -- WITHOUT
 * mounting it.  Every non-extended partition is published as a device
 * before any probe runs (C28), so diskinfo sees the full MBR list whether
 * or not a volume can be mounted.  `whole`/`part` say where the answer came
 * from, for the mount line. */
static int find_volume(struct blkdev *bd, struct fs_ops **ops, void **priv,
                       bool *whole, int *part)
{
    kprintf("[vfs] attempting disk mount on %s (%llu sectors, %llu MiB)\n", bd->name,
            bd->num_sectors, bd->num_sectors / 2048);

    /* Flush cache before mounting to ensure consistent state */
    blk_cache_flush(bd);

    /* 1. Try the whole disk first (the shipped image is a superfloppy, no
     * partition table): ext2, then FAT32.  The two probes cannot claim each
     * other's volume -- ext2_mount() answers only for the 0xEF53 magic at
     * byte 1024, where a FAT32 volume carries its reserved area and FAT
     * data, and fat_mount() answers only for a boot sector whose BPB passes
     * its checks, where an ext2 image has an empty boot block -- so the
     * order decides which refusal prints first, not which volume wins. */
    kprintf("[vfs] trying ext2 (whole disk)...\n");
    void *m = ext2_mount(bd);
    if (m) {
        *ops = &ext2_ops;
        *priv = m;
        *whole = true;
        *part = 0;
        return 0;
    }

    kprintf("[vfs] trying FAT32 (whole disk)...\n");
    m = fat_mount(bd);
    if (m) {
        *ops = &fat32_ops;
        *priv = m;
        *whole = true;
        *part = 0;
        return 0;
    }

    /* 2. Partition table.  A GPT disk carries a protective MBR whose only
     * 0xEE entry covers the whole disk; publishing that entry would register
     * a "partition" containing the GPT header, not a filesystem.  Parse the
     * GPT array first and use it in place of the MBR table. */
    kprintf("[vfs] trying MBR/GPT partition table...\n");
    struct mbr_info mbr;
    struct mbr_info gpt;
    bool have_table = false;
    if (mbr_parse(bd, &mbr) == 0 && mbr.part_count > 0) {
        have_table = true;
        bool protective = false;
        for (int i = 0; i < mbr.part_count; i++)
            if (mbr.parts[i].type == PART_TYPE_GPT_PROTECTIVE) protective = true;

        if (protective) {
            if (gpt_parse(bd, &gpt) == 0 && gpt.part_count > 0) {
                mbr = gpt;
                kprintf("[vfs] GPT detected, %d partitions\n", mbr.part_count);
            } else {
                kprintf("[vfs] protective MBR but no usable GPT header\n");
            }
        } else {
            kprintf("[vfs] MBR detected, %d partitions\n", mbr.part_count);
        }
    }
    if (have_table) {

        /* Phase 1: publish every non-extended partition before probing any
         * of them.  Registration used to share the probe loop and stop at
         * the first mountable partition, leaving every later partition
         * invisible to diskinfo even though the MBR listed it. */
        struct blkdev *part_devs[MBR_MAX_PARTITIONS];
        for (int i = 0; i < MBR_MAX_PARTITIONS; i++) part_devs[i] = NULL;

        for (int i = 0; i < mbr.part_count; i++) {
            if (mbr.parts[i].type == PART_TYPE_NONE) continue;

            kprintf("[vfs] partition %d: type=0x%02X (%s)\n", i, mbr.parts[i].type,
                    mbr_type_name(mbr.parts[i].type));

            /* C28: a partition is published as a device *before* anything is
             * tried on it, so diskinfo sees every partition of every disk
             * whether or not this volume happens to be one we can mount --
             * "the disk has a Linux partition on it" is exactly the case the
             * old code hid.  Extended partitions are the exception: they are
             * containers holding a link record, so they are not devices
             * either (Linux does not export them as /dev nodes either). */
            if (mbr.parts[i].is_extended) continue;

            /* Heap-allocate: fat_mount stores dev pointer in fat_priv */
            struct blkdev *part_dev = kmalloc(sizeof(*part_dev));
            if (!part_dev) continue;

            if (mbr_get_partition(&mbr, i, part_dev, bd) == 0) {
                if (blk_register(part_dev) != 0) {
                    /* Nobody owns it after a refusal: the mount never saw it
                     * and the registry did not take it. */
                    kfree(part_dev->drv);
                    kfree(part_dev);
                    continue;
                }
                /* The registry owns it from here: a failed probe in phase 2
                 * must not free a pointer diskinfo is publishing. */
                part_devs[i] = part_dev;
                continue;
            }
            kfree(part_dev);
        }

        /* Phase 2: walk the published partitions in MBR order and mount the
         * first volume that answers.  Registration is already complete, so
         * partitions after the winner stay visible to diskinfo/ldisk. */
        for (int i = 0; i < mbr.part_count; i++) {
            struct blkdev *part_dev = part_devs[i];
            if (!part_dev) continue;

            /* Try ext2 and FAT32 regardless of the partition's *type byte*.
             * That byte is a label written by whatever formatted the disk
             * and it lies routinely: Windows puts FAT32 in 0x06 as often as
             * 0x0B, a GPT protective MBR stamps 0xEE over a perfectly good
             * FAT32 partition, and hand-built/USB images carry whatever the
             * tool felt like.  Restricting to 0x0B/0x0C meant a mountable
             * disk was rejected on a formality.  What actually decides which
             * filesystem is on the partition is the probe itself:
             * ext2_mount() reads the superblock magic at byte 1024,
             * fat_mount() reads the boot sector and checks the geometry --
             * so a Linux or NTFS partition fails there in one sector read
             * instead of by name. */
            kprintf("[vfs]   trying ext2 on partition %d...\n", i);
            void *pm = ext2_mount(part_dev);
            if (pm) {
                *ops = &ext2_ops;
                *priv = pm;
                *whole = false;
                *part = i;
                return 0;
            }
            kprintf("[vfs]   trying FAT32 on partition %d...\n", i);
            pm = fat_mount(part_dev);
            if (pm) {
                *ops = &fat32_ops;
                *priv = pm;
                *whole = false;
                *part = i;
                return 0;
            }
        }
    }

    return LNXRM_EFAIL;
}

/* Mount one device's first volume where the C51 rules put it.
 * Returns 0 = it became the root, 1 = a data volume, <0 = nothing to mount;
 * `mounted` (optional) receives the mount object so the ktest case behind
 * vfs_probe_home() can release it -- fs_ops has no release hook (C47). */
static int vfs_try_mount_one(struct blkdev *bd, void **mounted)
{
    if (mounted) *mounted = NULL;

    /* Placement needs a free prefix, and a volume with nowhere to go has to
     * be *refused*, not mounted and dropped: fs_ops has no release hook, so
     * an unplaceable volume would leak its whole mount object.  The check
     * runs before the probe for that reason, and it cannot go stale -- the
     * mount probe is single-threaded. */
    if (mounts_active() >= MAX_MOUNTS) {
        kprintf("[vfs] mount table full, %s not probed\n", bd->name);
        return LNXRM_EFAIL;
    }

    struct fs_ops *ops;
    void *priv;
    bool whole;
    int part;
    if (find_volume(bd, &ops, &priv, &whole, &part) != 0) return LNXRM_EFAIL;

    bool has_init = volume_has_init(ops, priv);
    const char *where = home_volume(has_init);
    if (!where) { /* unreachable: the occupancy check above took this path */
        kprintf("[vfs] no place left for %s\n", bd->name);
        return LNXRM_EFAIL;
    }
    if (register_mount(ops, priv, where) != 0) return LNXRM_EFAIL;
    if (mounted) *mounted = priv;

    /* C51: the FAT32 helpers that take no mount argument work through
     * fat_priv, and with it every boot self-test that drives them -- they
     * must name the volume paths under "/" resolve through, never whichever
     * volume happened to mount first or last.  fat_mount() itself claims the
     * pointer only when it is empty (see fat32.c), so probe order alone
     * cannot decide this on a machine with a data disk enumerated first.
     * The ops test is load-bearing since S2: an ext2 root's priv is not a
     * struct fat_mount *, and handing it to fat_*_impl would read an ext2
     * mount as a FAT one.  ext2_priv follows the same rule for the other
     * direction -- root slot only, for the self-test's mnt_data check. */
    if (where[1] == 0) {
        if (ops == &fat32_ops) fat_priv = priv;
        else if (ops == &ext2_ops) ext2_priv = priv;
    }

    const char *kind = ops == &ext2_ops ? "ext2" : "FAT32";
    if (whole)
        kprintf("[vfs] %s mounted at %s (whole disk, %s)\n", kind, where,
                has_init ? "has /bin/init" : "no /bin/init");
    else
        kprintf("[vfs] %s mounted at %s (partition %d, %s)\n", kind, where, part,
                has_init ? "has /bin/init" : "no /bin/init");
    blk_cache_flush(bd);
    return where[1] == 0 ? 0 : 1;
}

      /* Place every registered disk volume (C51), and report whether one of them
       * became the root: 0 = "/" has a disk on it, negative = it does not.  A
       * data volume that mounted is not that answer -- main.c tells the two
       * apart with vfs_data_volume_ready().
       *
       * T-081 / C28: this used to be "mount the first registered device, or give
       * up" -- and the first registered device is whichever driver called
       * blk_register() first.  A speculative probe that found a phantom disk
       * then locked out the real one behind it.  The policy is "every device
       * that actually mounts", each with its own attempt line.
       *
       * C51: the loop does NOT stop at the device that filled "/" -- a data disk
       * behind the boot disk still gets placed at /mnt..., and a boot disk
       * behind a data disk still wins "/" because only its volume carries
       * /bin/init.
       *
       * The bound is snapshotted because an attempt *grows* the table: the
       * partitions of disk N are registered while disk N is being tried, and a
       * bound read fresh each round would then walk into those partitions and try
       * to parse a partition table on them. */
int vfs_try_mount_disk(void)
{
    int n = blk_count;
    if (!n) return LNXRM_EFAIL;
    int root = LNXRM_EFAIL;
    for (int i = 0; i < n; i++)
        if (vfs_try_mount_one(blk_list[i], NULL) == 0) root = 0;
    return root;
}

/* C51: does any volume answer *below* "/"?  This is what separates "no disk"
 * from "a disk, just not one that can be booted from" -- two cases that look
 * identical through vfs_root_ready(), which only ever knows about "/". */
bool vfs_data_volume_ready(void)
{
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && mounts[i].prefix_len > 1) return true;
    return false;
}

#ifdef CONFIG_KTEST
/* C51 test support (ktest/t_vfs.c): the root mount's {ops, priv}, so a case
 * can take "/" down and put the very same volume back.  umount deactivates a
 * mount, it never releases it (C47), so the object handed out here stays
 * valid for the whole run. */
int vfs_root_mount(struct fs_ops **ops, void **priv)
{
    for (int i = 0; i < mount_count; i++) {
        if (!mounts[i].active || mounts[i].prefix_len != 1 || mounts[i].prefix[0] != '/')
            continue;
        *ops = mounts[i].ops;
        *priv = mounts[i].priv;
        return 0;
    }
    return LNXRM_ENOENT;
}

/* C51: drive the placement rules directly -- find `bd`'s first volume and
 * mount it where home_volume() says.  Returns 0 = root, 1 = data prefix,
 * <0 = nothing mountable; *mounted receives the mount object when one was
 * created so the case can release it after unmounting. */
int vfs_probe_home(struct blkdev *bd, void **mounted)
{
    return vfs_try_mount_one(bd, mounted);
}
#endif

bool vfs_file_exists(const char *path)
{
    struct file *f = NULL;
    if (vfs_open_file(path, O_RDONLY, &f) < 0 || !f) return false;
    vfs_close_file(f);
    return true;
}

/* Free space of the filesystem that owns `path`, in bytes -- the caller that
 * makes fs_ops->freespace real (C39: it existed and had nobody calling it).
 * Routed through fs_for_path() like every other path operation, so the
 * answer comes from the mount the path resolves to.  Returns a negative
 * LNXRM error when no mount answers the path or the filesystem has no such
 * hook; 0 is a legitimate answer for a volume that is full or read-only. */
long vfs_free_space(const char *path)
{
    char abuf[128];
    const char *p = abs_path(path, abuf, sizeof(abuf));
    if (!p) return LNXRM_ENAMETOOLONG;
    struct mounted_fs *m = fs_for_path(&p);
    if (!m || !m->ops->freespace) return LNXRM_ENOSYS;
    return (long)m->ops->freespace(m->priv);
}
