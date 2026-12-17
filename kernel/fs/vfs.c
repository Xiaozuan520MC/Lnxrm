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

/* Virtual filesystem: path routing, the mount table, synthesised /dev nodes,
 * and the fd table & surface.  A path is answered by ONE mount entry --
 * longest matching prefix, on a component boundary -- with the root mounted
 * ext2 first, then FAT32.  A directory scan must hold every mount point. */
#include <sys/vfs.h>
#include <sys/dev.h>
#include <console.h>
#include <mm/mm.h>
#include <mm/filepage.h> /* MAP_SHARED frames die with their struct file */
#include <sys/sched.h>
#include <cpu.h>
#include <sys/cred.h>       /* cred_capable() -- /dev/fb0's open gate */
#include <framebuffer.h>    /* the drawing primitives /dev/fb0 forwards to */
#include <fs/disk.h>
#include <abi/lnxrm_abi.h> /* device request codes and ABI structs */
#include <abi/ps2-keyboard.h>   /* LNXRM_KBD_CHANNEL */
#include <abi/ps2-mouse.h>      /* LNXRM_MOUSE_CHANNEL */
#include <sys/input.h>          /* unified input queue doors (/dev/input0) */
#include <sys/dipc.h>           /* channel backing (/dev/dipc-*) */
#include <sys/ps2.h>            /* role broker doors (/dev/ps2-*) */

/* ---- fat32 backend (kernel/fs/fat32.c) ---- */
#include <fs/fat32.h> /* fat_priv, set here when a volume takes "/" */
/* ---- ext2 backend (kernel/fs/ext2/) ---- */
#include <fs/ext2.h>  /* ext2_priv, the same role for the root volume */

/* Mounted filesystem info */
struct mounted_fs {
    struct fs_ops *ops;
    void *priv;
    char prefix[32];
    int prefix_len;
    bool active;
    /* A builtin mount is published by the kernel itself (/dev) and has no
     * volume behind it: unmounting it, or replacing it through mount(2),
     * would take the device namespace away from every process. */
    bool builtin;
};

/* Four disk placements (home_prefixes below) plus room for the builtin /dev
 * and explicit mount(2)s. */
#define MAX_MOUNTS 8
LNXRM_STATIC_ASSERT(MAX_MOUNTS <= DIR_ITER_MAX_MOUNTS,
                    "a directory scan must hold every mount point");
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
 * A path is answered by ONE mount entry, and the entry -- not the ops table --
 * is what the caller keeps.  ops+priv are a pair: looking them up separately
 * lets two mounts of the same filesystem hand back the wrong volume, which is
 * why vnode.mnt_data names the mount the path was resolved through.
 *
 * Longest matching prefix wins.  The root mount "/" is a prefix of *every*
 * absolute path, so a first-match scan would never reach "/alt" and the second
 * mount point could be registered and then be permanently unreachable.  A
 * prefix only matches on a component boundary, so "/alt" cannot claim
 * "/alphabet". */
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
 * caller remembers to set: every mount and every umount rederives it from the
 * active entries.  A deactivated root therefore cannot leave vfs_root_ready()
 * claiming otherwise, and no caller writes disk_ready directly. */
static void refresh_root(void)
{
    disk_ready = false;
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && mounts[i].prefix_len == 1 && mounts[i].prefix[0] == '/')
            disk_ready = true;
}

/* Register a filesystem mount */
static int register_mount(struct fs_ops *ops, void *priv, const char *prefix, bool builtin)
{
    if (!ops || !prefix || prefix[0] != '/') return LNXRM_EINVAL;
    /* Two active entries under one prefix would make routing depend on
     * registration order, and umount() could not say which one it removed. */
    int slot = -1;
    for (int i = 0; i < mount_count; i++) {
        if (mounts[i].active && !strcmp(mounts[i].prefix, prefix)) return LNXRM_EFAIL;
        if (slot < 0 && !mounts[i].active) slot = i;
    }
    /* A deactivated slot is free again: appending unconditionally would spend
     * one fixed-array slot per mount/umount pair and lock mounting out of a
     * table standing three quarters empty.  Order carries no meaning --
     * routing takes the longest matching prefix, and two mounts may not share
     * a prefix at all (checked above). */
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
    mounts[slot].builtin = builtin;
    refresh_root();

    return 0;
}

/* Publish {ops, priv} under `prefix`.  The boot probe, the home-volume walk
 * and mount(58) share this one entry point so that a second mount point
 * cannot be wired up in a way umount() then cannot undo. */
int vfs_mount_fs(struct fs_ops *ops, void *priv, const char *prefix)
{ return register_mount(ops, priv, prefix, false); }

/* A mount the kernel publishes for itself (currently only /dev): no volume,
 * no mount data, and immune to mount(2)/umount(2). */
static int register_builtin(struct fs_ops *ops, const char *prefix)
{ return register_mount(ops, NULL, prefix, true); }

/* Deactivate every mount at `prefix`.
 *
 * Routing is all it does: the mount data is *shared* with any other mount of
 * the same volume (the root mount of a disk still holds it), so releasing it
 * here would free memory out from under a mount that stays.  There is no
 * fs-level release hook -- unmounting a volume out of the table is a change of
 * namespace, not of ownership.
 *
 * Sync first: after this returns the path is gone, so everything written
 * through it has to be durable before the last reference to the route is. */
static int umount_prefix(const char *prefix, const char *why)
{
    if (!prefix || prefix[0] != '/') return LNXRM_EINVAL;
    int n = 0;
    for (int i = 0; i < mount_count; i++) {
        if (!mounts[i].active || strcmp(mounts[i].prefix, prefix)) continue;
        /* The kernel's own mounts are not the caller's to remove. */
        if (mounts[i].builtin) return LNXRM_EINVAL;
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
 * named.
 * NULL means "no room": every caller turns it into LNXRM_ENAMETOOLONG.
 * `bufsz < 2` cannot hold "/" plus its terminator, which is the same
 * refusal; nothing is written in that case (every real caller passes
 * 128 bytes).  The boot self-test (ktest/t_fs.c) pins both ends:
 * a path that fits is byte-exact and never touches the byte after the
 * terminator, an overlong one is refused without being partially written. */
static const char *abs_path(const char *path, char *buf, size_t bufsz)
{
    if (path[0] == '/') return path;
    const char *cwd = (current && current->fs->cwd[0]) ? current->fs->cwd : "/";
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
 * normalised path would not fit `buf` (LNXRM_ENAMETOOLONG) */
const char *vfs_abs_path(const char *path, char *buf, size_t bufsz)
{
    return abs_path(path, buf, bufsz);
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
                vn->mnt_data = m->priv; /* the mount this node came from */
                vn->dev = (u64)(m - mounts) + 1; /* st_dev: slot 1.., 0 = no volume */
                return 0;
            }
        }
        return LNXRM_ENOENT;
    }

    struct mounted_fs *m = fs_for_path(&p);
    if (!m) return LNXRM_ENOENT; /* no mount owns this path */
    struct fs_ops *ops = m->ops;
    void *mnt = m->priv;
    /* defensive: a corrupted ops table must not kill the system */
    extern bool kern_text_ptr(u64 p);
    if (!kern_text_ptr((u64)ops->lookup)) return LNXRM_ENOENT;
    int (*lookfn)(void *, const char *, struct vnode *) = ops->lookup;
    if (!follow && ops->lookup_nofollow) lookfn = ops->lookup_nofollow;
    int lrc = lookfn(mnt, p, vn);
    if (lrc < 0) {
        /* "the disk would not answer" is not "there is no such file" and not
         * "you may not create it" -- an unreadable directory has to reach the
         * caller as EIO, or open() hides a dead disk behind ENOENT.  The
         * path-shape answers a caller can act on must survive too: a component
         * that is not a directory, a symlink cycle, and a link expansion that
         * outgrows the walker.  Collapsing those to ENOENT would make "loop"
         * and "not a directory" indistinguishable from "missing". */
        if (lrc == LNXRM_EIO || lrc == LNXRM_ENOTDIR ||
            lrc == LNXRM_ELOOP || lrc == LNXRM_ENAMETOOLONG)
            return lrc;
        if (!(flags & O_CREAT) || !ops->create) return LNXRM_ENOENT; /* ENOENT */
        int crc = ops->create(mnt, p);
        if (crc < 0)
            return crc == LNXRM_EIO ? LNXRM_EIO : LNXRM_EACCES; /* EACCES-ish */
        int rrc = lookfn(mnt, p, vn);
        if (rrc < 0) return rrc == LNXRM_EIO ? LNXRM_EIO : LNXRM_ENOENT;
        vn->size = 0;
    } else if ((flags & O_TRUNC) && vn->type == V_REG) {
        /* a truncation that did not happen must fail the open --
         * returning the file would hand the caller something it believes
         * is empty (and O_TRUNC on a file that cannot be written is an
         * I/O error, not a silent success). */
        if (ops->write(mnt, vn->fs_data, 0, NULL, 0) < 0) return LNXRM_EIO;
        vn->size = 0;
    }
    /* every node that leaves here -- resolved, created or truncated --
     * carries the mount it was resolved through, so read/write/size/close
     * below never have to ask "which volume was that?" by matching ops.
     * The slot index rides along for stat's st_dev, numbered FROM ONE so
     * that 0 stays unambiguous: 0 means "this node has no volume behind
     * it" (the builtin /dev mount, an unmounted fallback), which slot 0
     * at "/" would otherwise also read as. */
    if (m->builtin) {
        vn->mnt_data = NULL;
        vn->dev = 0;
    } else {
        vn->mnt_data = m->priv;
        vn->dev = (u64)(m - mounts) + 1;
    }
    return 0;
}

/* Record the active mounts that sit DIRECTLY under `dir` (an absolute path).
 * Those are the names its listing must show although no volume holds a
 * directory for them: `dir` is "/" for /mnt, or "/mnt" for /mnt/x, and a
 * prefix further down is somebody else's child.  A prefix that is the root
 * ("/"), ends in a slash or now sits under an inactive slot is never a
 * child name. */
static void dir_mounts_init(struct dir_iter *it, const char *dir)
{
    size_t dl = strlen(dir);
    it->child_off = (u8)(dl == 1 ? 1 : dl + 1);
    for (int i = 0; i < MAX_MOUNTS && it->mnt_count < DIR_ITER_MAX_MOUNTS; i++) {
        const char *pre = mounts[i].prefix;
        size_t pl;
        if (!mounts[i].active || pre[0] != '/') continue;
        pl = strlen(pre);
        if (pl <= 1 || pre[pl - 1] == '/') continue;
        if (dl == 1) {
            if (pre[1] == 0 || strchr(pre + 1, '/')) continue;
        } else {
            if (strncmp(pre, dir, dl) != 0 || pre[dl] != '/') continue;
            if (pre[dl + 1] == 0 || strchr(pre + dl + 1, '/')) continue;
        }
        it->mnt_idx[it->mnt_count++] = (u8)i;
    }
}

/* Wrap a resolved vnode in a struct file of the right flavour.  `path` is
 * the absolute path it was resolved from; only a directory scan uses it. */
static struct file *file_alloc(const struct vnode *vn, int flags, const char *path)
{
    struct file *f = kmalloc(sizeof(*f));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    f->flags = flags;
    f->refcnt = 1;

    if (vn->type == V_CHR) {
        extern struct file_ops dev_fops;
        /* No devfs record means no device to reach: there is nothing to
         * hand the caller an fd for.  Every V_CHR node comes from devfs, but
         * the check guards a NULL ops dereference if a filesystem ever grows
         * device files. */
        if (!vn->devnode) {
            kfree(f);
            return NULL;
        }
        f->ops = &dev_fops;
        /* `drv`, not `priv`: priv is the "backing vnode" slot that
         * vfs_file_size()/vfs_pread() dereference, and a device has no
         * vnode copy behind it. */
        f->drv = vn->devnode;
        f->is_dir = false;
    } else if (vn->type == V_DIR) {
        extern struct file_ops dir_fops;
        f->ops = &dir_fops;
        f->is_dir = true;
        struct dir_iter *it = kmalloc(sizeof(*it));
        if (!it) { /* kmalloc may fail; memset(NULL) is not an answer */
            kfree(f);
            return NULL;
        }
        memset(it, 0, sizeof(*it));
        it->node = vn->fs_data;
        it->ops = vn->ops;
        it->mnt_data = vn->mnt_data; /* same mount the node came from */
        dir_mounts_init(it, path);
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

    struct file *f = file_alloc(&vn, flags, p);
    if (!f) return LNXRM_ENOMEM;
    /* A device whose bytes live in a shared file answers that file here
     * and the descriptor is the backing file's, not the fresh device
     * one (the dipc channels).  Its own read/write/mmap/close doors then
     * apply, so a /dev node and dipc_open(53) hand out the same object. */
    if (vn.type == V_CHR && vn.devnode->ops->backing) {
        long err = 0;
        struct file *bf = vn.devnode->ops->backing(vn.devnode, flags, &err);
        kfree(f);
        if (!bf) return err ? err : LNXRM_ENOMEM;
        *out = bf;
        return 0;
    }
    /* The device's own open hook runs before the descriptor is published,
     * so a refusal (CAP_FB on /dev/fb0) costs the caller no fd slot.  A
     * regular file or directory has no such hook. */
    if (vn.type == V_CHR && vn.devnode->ops->open) {
        long rc = vn.devnode->ops->open(vn.devnode, flags);
        if (rc < 0) {
            kfree(f);
            return rc;
        }
    }
    *out = f;
    return 0;
}

/* stat's door: one lookup, the four numbers copied out, the node handed
 * straight back.  Deliberately NOT open-then-close -- that would cost a
 * struct file, an fd slot and (on O_CREAT paths) the side effect of creating
 * what was asked about -- and deliberately NOT a size snapshot either: the
 * size comes from the filesystem's own size op, the same source
 * vfs_file_size_now() uses, so a file this process has just written reports
 * the length it has NOW rather than the one the lookup that opened it took
 * (see the header comment on vfs_attr).
 *
 * flags is 0: a stat never creates and never truncates, so the O_CREAT arm of
 * vfs_lookup() is unreachable from here and asking for a missing path is
 * ENOENT, not an empty file nobody wanted. */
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

    /* the node belongs to the filesystem -- release it exactly the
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
    /* a character device carries no backing vnode -- file_alloc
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

/* Dropping a reference must never take the count below zero.
 *
 * The plain `fetch_and_sub(...) > 1` form answers "you were the last holder"
 * for *every* value <= 1, so a close that arrived after the count had already
 * reached 0 -- a double close, or a caller that forgot to pair its dup -- runs
 * the count to -1 and frees a struct file someone might still hold.
 *
 * The compare-and-swap loop only commits a drop the caller actually owns.  A
 * count of 0 or less means there is nothing left to drop: the file is left
 * exactly as it is and the extra close is reported, so the bug shows up as a
 * log line rather than as a use-after-free.  The count can still be *written*
 * negative by a test driving it directly -- it just can never be driven
 * further down from here. */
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
/* The descriptor table is shared by CLONE_FILES threads, so every lookup and
 * every slot change takes files->lock.  The lock covers the TABLE, not the
 * I/O: callers hold a `struct file *` after unlocking, and closing a
 * descriptor another thread is concurrently reading is the caller's race to
 * avoid (the same rule Linux's close() has). */
static struct file *fd_get(int fd)
{
    struct files_struct *fs = current->files;
    if (!fs || fd < 0 || fd >= NR_FDS) return NULL;
    u64 fl;
    spin_lock_irqsave(&fs->lock, &fl);
    struct file *f = fs->fds[fd];
    spin_unlock_irqrestore(&fs->lock, fl);
    return f;
}

long sys_open(const char *path, int flags)
{
    struct file *f = NULL;
    long err = vfs_open_file(path, flags, &f);
    if (err < 0) return err;
    struct files_struct *fs = current->files;
    if (!fs) {
        vfs_close_file(f);
        return LNXRM_EBADF;
    }
    u64 fl;
    spin_lock_irqsave(&fs->lock, &fl);
    for (int i = 0; i < NR_FDS; i++) {
        if (!fs->fds[i]) {
            fs->fds[i] = f;
            spin_unlock_irqrestore(&fs->lock, fl);
            return i;
        }
    }
    spin_unlock_irqrestore(&fs->lock, fl);
    vfs_close_file(f);
    return LNXRM_EMFILE;
}

long sys_close(int fd)
{
    struct files_struct *fs = current->files;
    if (!fs || fd < 0 || fd >= NR_FDS) return LNXRM_EBADF;
    u64 fl;
    spin_lock_irqsave(&fs->lock, &fl);
    struct file *f = fs->fds[fd];
    fs->fds[fd] = NULL;
    spin_unlock_irqrestore(&fs->lock, fl);
    if (!f) return LNXRM_EBADF;
    /* a read/write file's last fd going away is the natural moment
     * to promise durability -- the door is cheap when nothing is staged.
     * Directories and character devices have no data to lose.  Runs outside
     * the lock: the release path may touch the block cache. */
    bool data = !f->is_dir && f->priv != NULL;
    vfs_close_file(f);
    if (data) blk_cache_sync_all();
    return 0;
}

/* Close a whole descriptor table.  The owner is gone, so there is no
 * `current` to consult: walk the table itself, and sync once at the end if
 * any descriptor was a data file (the per-fd rule sys_close applies, paid
 * once instead of once per descriptor). */
void files_close_all(struct files_struct *files)
{
    if (!files) return;
    bool data = false;
    for (int i = 0; i < NR_FDS; i++) {
        struct file *f = files->fds[i];
        if (!f) continue;
        files->fds[i] = NULL;
        if (!f->is_dir && f->priv != NULL) data = true;
        vfs_close_file(f);
    }
    if (data) blk_cache_sync_all();
}

/* SYS_sync -- hand every cached dirty sector of every device to its
 * device before returning, then report what the last failing one said.
 * Nothing is staged when this answers 0. */
long sys_sync(void)
{
    return blk_cache_sync_all();
}

long sys_dup2(int oldfd, int newfd)
{
    struct files_struct *fs = current->files;
    if (!fs || oldfd < 0 || oldfd >= NR_FDS || newfd < 0 || newfd >= NR_FDS)
        return LNXRM_EBADF;
    u64 fl;
    spin_lock_irqsave(&fs->lock, &fl);
    struct file *f = fs->fds[oldfd];
    if (!f) {
        spin_unlock_irqrestore(&fs->lock, fl);
        return LNXRM_EBADF;
    }
    if (oldfd == newfd) {
        spin_unlock_irqrestore(&fs->lock, fl);
        return newfd;
    }
    struct file *replaced = fs->fds[newfd];
    fs->fds[newfd] = f;
    __sync_fetch_and_add(&f->refcnt, 1);
    spin_unlock_irqrestore(&fs->lock, fl);
    /* Close the displaced descriptor outside the lock: its release may run
     * device teardown, which must never nest inside the table lock. */
    if (replaced) vfs_close_file(replaced);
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
    /* the ends are compared as *mounts*, not as ops tables. Two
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

    memcpy(current->fs->cwd, nbuf, nl + 1); /* nl counts the text, +1 the NUL */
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
    const char *cwd = (current && current->fs->cwd[0]) ? current->fs->cwd : "/";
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
      /* Per-syscall stack buffer: a static kbuf would be shared by all tasks
       * and break under concurrent reads (SMP + preemption). */
    char kbuf[4096];
    if (n > sizeof(kbuf)) n = sizeof(kbuf);
    /* Validate the whole (clamped) destination BEFORE reading: a bad
     * pointer must fail without consuming the file position, so
     * read(fd, bad, 16) cannot answer EFAULT having already skipped 16
     * bytes. */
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
    /* count==0 is a legal no-op that touches no memory (POSIX: write may
     * return 0 without looking at buf).  Symmetric with sys_read's
     * `if (n && ...)`; without this copy_from_user refuses an empty range
     * and every zero-length write answers EFAULT. */
    if (!n) return 0;
    char kbuf[4096];
    if (n > sizeof(kbuf)) n = sizeof(kbuf);
    if (copy_from_user(kbuf, ubuf, n) < 0) return LNXRM_EFAULT;
    return f->ops->write(f, kbuf, n);
}

/* ioctl(70): the fd gate first, then the flavour's own request door.  A
 * regular file, a directory and a pipe have none, so ENOTTY -- the answer
 * Linux gives an operation a descriptor's type does not speak. */
long sys_ioctl(int fd, u64 req, u64 arg)
{
    struct file *f = fd_get(fd);
    if (!f) return LNXRM_EBADF;
    if (!f->ops->ioctl) return LNXRM_ENOTTY;
    return f->ops->ioctl(f, req, arg);
}

long sys_getdent(int fd, void *ubuf, size_t len)
{
    struct file *f = fd_get(fd);
    if (!f || !f->is_dir) return LNXRM_EBADF;
    char kbuf[1024];
    if (len > sizeof(kbuf)) len = sizeof(kbuf);
    /* Same rule as sys_read, for the directory cookie instead of a file
     * offset: the destination is validated before the iterator moves, so
     * a bad pointer cannot eat a directory entry. */
    if (len && !user_ptr_writable((u64)ubuf, len)) return LNXRM_EFAULT;
    long r = f->ops->getdent(f, kbuf, len);
    if (r > 0 && copy_to_user(ubuf, kbuf, r) < 0) return LNXRM_EFAULT;
    return r;
}

/* ---------------- generic file/dir fops bridging to fs_ops -------------- */

/* the size the fs reports right now -- the fs size op when one is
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

    /* an fd's access mode decides what it serves.  An O_RDONLY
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
    /* O_APPEND lands at the fs's *current* end -- the snapshot the
     * open took can already be behind, and other handles may have grown
     * the file since. */
    if (f->flags & O_APPEND)
        f->pos = vn_size_now(f);
    struct vnode *vn = f->priv;
    long r = vn->ops->write(vn->mnt_data, vn->fs_data, f->pos, buf, n);
    if (r > 0) f->pos += r;
    return r;
}

/* Put one name into the caller's buffer.  Zero first: d_ino must never be
 * whatever was on the stack if a source leaves it unset. */
static void dir_put(char *dst, u64 ino, const char *name, u8 type)
{
    struct lnxrm_dirent e;
    memset(&e, 0, sizeof(e));
    e.d_ino = ino;
    strncpy(e.d_name, name, sizeof(e.d_name) - 1);
    e.d_type = type;
    memcpy(dst, &e, sizeof(e));
}

/* A volume entry that carries a mount point's name is the one and only entry
 * for it: the synthetic copy must not repeat a name the listing already has.
 * Caller has the fs entry in `name`. */
static void dir_note_shadow(struct dir_iter *it, const char *name)
{
    for (u8 k = 0; k < it->mnt_count; k++) {
        if ((it->mnt_shown >> k) & 1u) continue;
        if (strcmp(name, mounts[it->mnt_idx[k]].prefix + it->child_off) == 0)
            it->mnt_shown |= (u8)(1u << k);
    }
}

static long dir_getdent(struct file *f, void *buf, size_t n)
{
    struct dir_iter *it = f->priv;
    struct dirent_out d;
    long cnt = 0;
    char *p = buf;
    /* a buffer that cannot hold one record is not an empty answer --
     * a caller wanting data would busy-wait on 0 forever.  Refuse it; a
     * dead scan still outranks the refusal once the answer is possible. */
    if (n < sizeof(struct lnxrm_dirent)) return LNXRM_EINVAL;
    /* the scan already died -- keep saying so. Restarting from the
     * old cookie would present the unread remainder as "end of directory". */
    if (it->err < 0) return it->err;
    while ((size_t)(cnt + (long)sizeof(struct lnxrm_dirent)) <= n) {
        if (it->stage == 0 && it->ops && it->ops->getdent) {
        memset(&d, 0, sizeof(d));
            int rc = it->ops->getdent(it->mnt_data, it->node, &it->cookie, &d);
        if (rc < 0) {
/* Surface it now if nothing was gathered yet, else on the
                 * next call -- a failed read is never a clean end-of-dir. */
            it->err = rc;
            return cnt ? cnt : rc;
        }
            if (rc > 0) {
                dir_note_shadow(it, d.name);
                dir_put(p + cnt, d.ino, d.name, d.type);
                cnt += sizeof(struct lnxrm_dirent);
                continue;
            }
/* rc == 0: the volume's own entries are done. */
            it->stage = 1;
        }
/* Mounts are routing-only, so a mounted prefix is a name in this
         * directory that the volume underneath does not contain.  Emit it
         * here, and only while the slot is still active: an umount between
         * two getdent calls takes the name away with it. */
        u8 k = 0;
        while (k < it->mnt_count &&
               ((it->mnt_shown >> k) & 1u || !mounts[it->mnt_idx[k]].active))
            k++;
        if (k >= it->mnt_count) break;
        it->mnt_shown |= (u8)(1u << k);
        dir_put(p + cnt, 0, mounts[it->mnt_idx[k]].prefix + it->child_off, 4);
        cnt += sizeof(struct lnxrm_dirent);
    }
    return cnt;
}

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
    if (it && it->ops && it->ops->close_node) /* release the fs node too */
        it->ops->close_node(it->mnt_data, it->node);
    kfree(f->priv);
    return 0;
}

/* a regular file's close releases everything the open took: the fs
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

/* Character-device flavour: every door forwards to the struct dev the
 * vnode named.  A missing door answers EINVAL instead of calling NULL. */
static long devf_read(struct file *f, void *buf, size_t n)
{
    struct dev *d = f->drv;
    if (!d || !d->ops->read) return LNXRM_EINVAL;
    return d->ops->read(d, buf, n);
}

static long devf_write(struct file *f, const void *buf, size_t n)
{
    struct dev *d = f->drv;
    if (!d || !d->ops->write) return LNXRM_EINVAL;
    return d->ops->write(d, buf, n);
}

static int devf_close(struct file *f)
{
    struct dev *d = f->drv;
    if (d && d->ops->close) return d->ops->close(d);
    return 0;
}

static long devf_ioctl(struct file *f, u64 req, u64 arg)
{
    struct dev *d = f->drv;
    if (!d) return LNXRM_ENODEV;
    if (!d->ops->ioctl) return LNXRM_ENOTTY;
    return d->ops->ioctl(d, req, arg);
}

struct file_ops dev_fops = {
    .read = devf_read,
    .write = devf_write,
    .ioctl = devf_ioctl,
    .close = devf_close,
};

/* /dev/console: the console's byte doors. */
static long console_dev_read(struct dev *d, void *buf, size_t n)
{
    (void)d;
    return console_read(NULL, buf, n);
}

static long console_dev_write(struct dev *d, const void *buf, size_t n)
{
    (void)d;
    return console_write(NULL, buf, n);
}

static const struct dev_ops console_dev_ops = {
    .read = console_dev_read,
    .write = console_dev_write,
};

/* /dev/fb0: the framebuffer as one character device.  CAP_FB is checked
 * once, when the device is opened -- a process that may not draw never gets
 * a descriptor -- and the single-owner rule is enforced per request: a
 * descriptor can be inherited across fork(), and a child must not take the
 * surface just because it holds its parent's fd.  Ownership is claimed by
 * the first drawing request and released when the last descriptor closes
 * (or when the holder dies: sys_exit's fallback covers that). */
static int fb_open_count;

static long fb_dev_open(struct dev *d, int flags)
{
    (void)d;
    (void)flags;
    if (!cred_capable(&current->cred, CAP_FB)) {
        kprintf("[cap] denied fb_open: pid %u (uid %u) lacks CAP_FB\n",
                (unsigned)current->pid, (unsigned)current->cred.uid);
        return LNXRM_EACCES;
    }
    fb_open_count++;
    return 0;
}

static int fb_dev_close(struct dev *d)
{
    (void)d;
    if (fb_open_count > 0) fb_open_count--;
    /* Only the holder releases the surface: a descriptor inherited by a
     * child must not clear its parent's claim when the child closes it.
     * A holder that dies without closing is covered by sys_exit. */
    if (fb_open_count == 0) fb_disown(current->pid);
    return 0;
}

/* The owner gate for requests that touch the surface.  Capability was
 * settled at open; this answers only "is this process the one sitting in
 * front of the screen?".  A refusal never takes the surface. */
static long fb_io_owner(const char *what)
{
    if (fb_claim(current->pid)) return 0;
    kprintf("[fb] denied %s: pid %u holds the surface, pid %u draws\n", what,
            (unsigned)fb_owner_get(), (unsigned)current->pid);
    return LNXRM_EACCES;
}

/* The mmap door: only the surface owner may map it, only the back surface
 * exists to map, and only a whole-page range inside the surface.  The
 * MAP_* / PROT rules (shared only, never executable, O_RDWR) are settled by
 * sys_mmap before this hook runs. */
static long fb_dev_mmap(struct dev *d, u64 off, u64 len, u32 flags)
{
    (void)d;
    (void)flags;
    long err = fb_io_owner("fb_mmap");
    if (err) return err;
    u64 bytes = fb_back_bytes();
    if (!bytes) return LNXRM_ENODEV; /* single buffered: nothing to map */
    /* `len` arrives page-aligned (sys_mmap rounds it up before the door), so
     * the bound has to be page-aligned too: a mode whose pitch*height is not
     * a multiple of 4 KiB (most of them) otherwise looks "too big" by the
     * fraction of a page the rounding added, and a perfectly valid mapping of
     * the whole surface would be refused.  The surface itself is allocated in
     * whole frames (fb_back_init ALIGN_UPs), so every byte up to that bound is
     * a real page of it. */
    u64 limit = ALIGN_UP(bytes, PAGE_SIZE);
    if (off + len < off || off + len > limit) return LNXRM_EINVAL;
    return 0;
}

static u64 fb_dev_mmap_pa(struct dev *d, u64 off)
{
    (void)d;
    return fb_back_page_pa(off); /* 0 = past the surface: the fault is fatal */
}

static long fb_dev_ioctl(struct dev *d, u64 req, u64 arg)
{
    (void)d;
    struct lnxrm_fb_info info;
    struct lnxrm_fb_rect r;
    struct lnxrm_fb_char c;
    struct lnxrm_fb_str s;
    char kbuf[256];
    u64 fl;
    long err;

    switch (req) {
    case LNXRM_FBIO_INFO:
        /* Geometry only: reads and draws nothing, so it needs no owner. */
        info.width = fb_width;
        info.height = fb_height;
        info.bpp = fb_bpp;
        info.pitch = fb_pitch;
        return copy_to_user((void *)arg, &info, sizeof(info)) < 0
                   ? LNXRM_EFAULT : 0;

    case LNXRM_FBIO_CLEAR:
        if ((err = fb_io_owner("fb_clear")) != 0) return err;
        console_out_lock(&fl);
        fb_clear((u32)arg);
        console_out_unlock(fl);
        return 0;

    case LNXRM_FBIO_FILL:
        if ((err = fb_io_owner("fb_fill")) != 0) return err;
        if (!user_ptr_ok(arg, sizeof(r))) return LNXRM_EFAULT;
        if (copy_from_user(&r, (void *)arg, sizeof(r)) < 0) return LNXRM_EFAULT;
        console_out_lock(&fl);
        fb_fill_rect(r.x, r.y, r.w, r.h, r.color);
        console_out_unlock(fl);
        return 0;

    case LNXRM_FBIO_CHAR:
        if ((err = fb_io_owner("fb_char")) != 0) return err;
        if (!user_ptr_ok(arg, sizeof(c))) return LNXRM_EFAULT;
        if (copy_from_user(&c, (void *)arg, sizeof(c)) < 0) return LNXRM_EFAULT;
        console_out_lock(&fl);
        fb_draw_char(c.x, c.y, (char)c.ch, c.fg, c.bg);
        console_out_unlock(fl);
        return 0;

    case LNXRM_FBIO_PUTS:
        if ((err = fb_io_owner("fb_puts")) != 0) return err;
        if (!user_ptr_ok(arg, sizeof(s))) return LNXRM_EFAULT;
        if (copy_from_user(&s, (void *)arg, sizeof(s)) < 0) return LNXRM_EFAULT;
        if (copy_user_str(kbuf, (u64)s.str, sizeof(kbuf)) < 0)
            return LNXRM_EFAULT;
        console_out_lock(&fl);
        fb_puts(s.x, s.y, kbuf, s.fg, s.bg);
        console_out_unlock(fl);
        return 0;

    case LNXRM_FBIO_FLIP:
        if ((err = fb_io_owner("fb_flip")) != 0) return err;
        fb_flip();
        return 0;

    case LNXRM_FBIO_LAYOUT: {
        /* Describes the stored pixel; reads and draws nothing, so like INFO
         * it needs no owner.  This is the whole colour contract: the kernel
         * names the layout once and ring3 does the packing. */
        struct lnxrm_fb_layout l;
        fb_layout_describe(&l);
        return copy_to_user((void *)arg, &l, sizeof(l)) < 0 ? LNXRM_EFAULT : 0;
    }

    case LNXRM_FBIO_PRESENT:
        /* The mapped-surface present: the caller already wrote the pixels,
         * so the box it names is the only dirty information there is. */
        if ((err = fb_io_owner("fb_present")) != 0) return err;
        if (!user_ptr_ok(arg, sizeof(r))) return LNXRM_EFAULT;
        if (copy_from_user(&r, (void *)arg, sizeof(r)) < 0) return LNXRM_EFAULT;
        if (!r.w || !r.h || r.x >= fb_width || r.y >= fb_height ||
            r.w > fb_width - r.x || r.h > fb_height - r.y)
            return LNXRM_EINVAL;
        fb_mark_dirty_rect(r.x, r.y, r.w, r.h);
        fb_flip();
        return 0;

    default:
        /* A request this device does not implement: the same answer a
         * descriptor with no request door gives. */
        return LNXRM_ENOTTY;
    }
}

static const struct dev_ops fb_dev_ops = {
    .open = fb_dev_open,
    .ioctl = fb_dev_ioctl,
    .close = fb_dev_close,
    .mmap = fb_dev_mmap,
    .mmap_pa = fb_dev_mmap_pa,
};

/* ---- input stack as /dev character devices ----
       *
 * Each door below is a thin POSIX face over the kernel routine the /dev
 * node shares, so the node and the kernel's own driver see one ring and
 * one set of counters.
       *
 * CAP_SYS_ADMIN is checked ONCE, when a node is opened: the raw key/mouse
 * bytes and the event queue are administrative.  A process without the
 * capability never gets a descriptor, so the per-request functions below
 * need no gate of their own. */
static long devf_admin_gate(const char *what)
{
    if (cred_capable(&current->cred, CAP_SYS_ADMIN)) return 0;
    kprintf("[cap] denied %s: pid %u (uid %u) lacks CAP_SYS_ADMIN\n", what,
            (unsigned)current->pid, (unsigned)current->cred.uid);
    return LNXRM_EACCES;
}

/* /dev/kbd0: read() pops one console key byte, write() injects bytes on the
 * console's behalf, INFO reports the ring counters. */
static long kbd_dev_open(struct dev *d, int flags)
{
    (void)d;
    (void)flags;
    return devf_admin_gate("kbd_open");
}

static long kbd_dev_read(struct dev *d, void *buf, size_t n)
{
    (void)d;
    if (n < 1) return LNXRM_EINVAL;
    long k = kbd_get_byte();
    if (k < 0) return k;
    *(u8 *)buf = (u8)k;
    return 1;
}

static long kbd_dev_write(struct dev *d, const void *buf, size_t n)
{
    (void)d;
    if (!n) return 0;
    if (n > 256) n = 256; /* the inject door's own bound (syscall 35) */
    return kbd_inject_bytes((const char *)buf, (u32)n);
}

static long kbd_dev_ioctl(struct dev *d, u64 req, u64 arg)
{
    (void)d;
    if (req != LNXRM_KBDIO_INFO) return LNXRM_ENOTTY;
    struct lnxrm_kbd_info info;
    kbd_stats(&info);
    return copy_to_user((void *)arg, &info, sizeof(info)) < 0
               ? LNXRM_EFAULT : 0;
}

static const struct dev_ops kbd_dev_ops = {
    .open = kbd_dev_open,
    .read = kbd_dev_read,
    .write = kbd_dev_write,
    .ioctl = kbd_dev_ioctl,
};

/* /dev/mouse0: read() hands back one decoded packet, INFO the counters. */
static long mouse_dev_open(struct dev *d, int flags)
{
    (void)d;
    (void)flags;
    return devf_admin_gate("mouse_open");
}

static long mouse_dev_read(struct dev *d, void *buf, size_t n)
{
    (void)d;
    if (n < sizeof(struct lnxrm_mouse_state)) return LNXRM_EINVAL;
    struct lnxrm_mouse_state m;
    if (mouse_pop(&m) != 0) return LNXRM_EAGAIN;
    memcpy(buf, &m, sizeof(m));
    return (long)sizeof(m);
}

static long mouse_dev_ioctl(struct dev *d, u64 req, u64 arg)
{
    (void)d;
    if (req != LNXRM_MOUSEIO_INFO) return LNXRM_ENOTTY;
    struct lnxrm_mouse_info info;
    ms_stats(&info);
    return copy_to_user((void *)arg, &info, sizeof(info)) < 0
               ? LNXRM_EFAULT : 0;
}

static const struct dev_ops mouse_dev_ops = {
    .open = mouse_dev_open,
    .read = mouse_dev_read,
    .ioctl = mouse_dev_ioctl,
};

/* /dev/input0: read() pops one unified event without blocking; the
 * blocking timeout shape is ioctl(INPUTIO_WAIT), whose argument is a
 * struct lnxrm_input_wait (event buffer first, then ms). */
static long input_dev_open(struct dev *d, int flags)
{
    (void)d;
    (void)flags;
    return devf_admin_gate("input_open");
}

static long input_dev_read(struct dev *d, void *buf, size_t n)
{
    (void)d;
    if (n < sizeof(struct lnxrm_input_event)) return LNXRM_EINVAL;
    struct lnxrm_input_event e;
    if (input_event_pop(&e) != 0) return LNXRM_EAGAIN;
    memcpy(buf, &e, sizeof(e));
    return (long)sizeof(e);
}

static long input_dev_ioctl(struct dev *d, u64 req, u64 arg)
{
    (void)d;
    switch (req) {
    case LNXRM_INPUTIO_INFO: {
        struct lnxrm_input_info info;
        input_event_stats(&info);
        return copy_to_user((void *)arg, &info, sizeof(info)) < 0
                   ? LNXRM_EFAULT : 0;
    }
    case LNXRM_INPUTIO_WAIT: {
        /* The event buffer leads the ABI struct so input_event_wait() can
         * fill it in place; ms is the word that follows it. */
        if (!user_ptr_ok(arg, sizeof(struct lnxrm_input_wait)))
            return LNXRM_EFAULT;
        u64 ms;
        if (copy_from_user(&ms,
                           (const void *)(arg + sizeof(struct lnxrm_input_event)),
                           sizeof(ms)) < 0)
            return LNXRM_EFAULT;
        return input_event_wait((struct lnxrm_input_event *)arg, ms);
    }
    default:
        return LNXRM_ENOTTY;
    }
}

static const struct dev_ops input_dev_ops = {
    .open = input_dev_open,
    .read = input_dev_read,
    .ioctl = input_dev_ioctl,
};

/* /dev/ps2-kbd and /dev/ps2-mouse: the role broker as a character device.
 * open() claims the role (masking its IRQ), close() releases it, read/write
 * move one device byte at a time, and CMD/IRQ reach the controller.  The
 * two nodes share one ops table and differ only in priv (the role number). */
static int ps2_role_kbd = LNXRM_PS2_KBD;
static int ps2_role_mouse = LNXRM_PS2_MOUSE;

static long ps2_dev_open(struct dev *d, int flags)
{
    (void)flags;
    int role = *(int *)d->priv;
    long rc = devf_admin_gate(role == LNXRM_PS2_KBD ? "ps2-kbd_open"
                                                    : "ps2-mouse_open");
    if (rc < 0) return rc;
    /* A second opener answers -EBUSY and a role still resetting answers
     * -EAGAIN, which the ring3 module retries on its own open(). */
    long rc2 = sys_ps2_claim((u64)role);
    /* A fresh owner must not inherit the previous one's half-sent command
     * (a pending parameter byte would swallow its first command). */
    if (rc2 == 0) ps2_cmd_reset(role);
    return rc2;
}

static int ps2_dev_close(struct dev *d)
{
    int role = *(int *)d->priv;
    (void)sys_ps2_release((u64)role); /* a non-owner (fork child) is refused */
    ps2_cmd_reset(role); /* drop a pending parameter byte */
    return 0;
}

static long ps2_dev_read(struct dev *d, void *buf, size_t n)
{
    int role = *(int *)d->priv;
    if (n < 1) return LNXRM_EINVAL;
    long b = sys_ps2_read((u64)role);
    if (b < 0) return b;
    *(u8 *)buf = (u8)b;
    return 1;
}

static long ps2_dev_write(struct dev *d, const void *buf, size_t n)
{
    int role = *(int *)d->priv;
    if (n != 1) return LNXRM_EINVAL; /* one device byte per write */
    u8 b = ((const u8 *)buf)[0];
    /* The whitelist lives here, at the device boundary: a refused byte never
     * reaches the controller, so /dev cannot switch the AUX port (0xD4) or
     * rewrite the 8042's own configuration. */
    if (!ps2_cmd_allowed(role, b)) return LNXRM_EINVAL;
    long rc = sys_ps2_write((u64)role, b);
    return rc < 0 ? rc : 1; /* POSIX write returns the byte count */
}

static long ps2_dev_ioctl(struct dev *d, u64 req, u64 arg)
{
    int role = *(int *)d->priv;
    switch (req) {
    case LNXRM_PS2IO_CMD:
        /* Same gate as write(): CMD is the second door onto the controller. */
        if (arg > 0xFF || !ps2_cmd_allowed(role, (u8)arg)) return LNXRM_EINVAL;
        return sys_ps2_cmd((u64)role, arg);
    case LNXRM_PS2IO_IRQ: return sys_ps2_irq((u64)role, arg);
    default: return LNXRM_ENOTTY;
    }
}

static const struct dev_ops ps2_dev_ops = {
    .open = ps2_dev_open,
    .read = ps2_dev_read,
    .write = ps2_dev_write,
    .ioctl = ps2_dev_ioctl,
    .close = ps2_dev_close,
};

/* /dev/dipc-kbd and /dev/dipc-mouse: names for the driver channels.  The
 * backing door hands out THE channel file, so read()/write()/mmap() are the
 * channel's own and a /dev open is indistinguishable from dipc_open(53). */
static struct file *dipc_dev_backing(struct dev *d, int flags, long *err)
{
    (void)flags;
    long rc = devf_admin_gate("dipc_open");
    if (rc < 0) {
        if (err) *err = rc;
        return NULL;
    }
    return dipc_open_file((const char *)d->priv, err);
}

static const struct dev_ops dipc_dev_ops = {
    .backing = dipc_dev_backing,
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
    /* /dev is a mount the kernel publishes for itself, so a device node is
     * an ordinary path whatever (or whether) the disk root turns out to
     * be.  Devices register here, once, and the nodes are resolvable from
     * the first lookup. */
    register_builtin(&devfs_ops, "/dev");
    dev_register("console", &console_dev_ops, NULL);
    dev_register("fb0", &fb_dev_ops, NULL);
/* the input stack as ordinary device nodes. */
    dev_register("kbd0", &kbd_dev_ops, NULL);
    dev_register("mouse0", &mouse_dev_ops, NULL);
    dev_register("input0", &input_dev_ops, NULL);
    dev_register("ps2-kbd", &ps2_dev_ops, &ps2_role_kbd);
    dev_register("ps2-mouse", &ps2_dev_ops, &ps2_role_mouse);
    dev_register("dipc-kbd", &dipc_dev_ops, (void *)LNXRM_KBD_CHANNEL);
    dev_register("dipc-mouse", &dipc_dev_ops, (void *)LNXRM_MOUSE_CHANNEL);
}

/* True once a real filesystem answers at "/".  Lets the boot self-test skip
 * root-path assertions on a diskless boot instead of reporting them failed. */
bool vfs_root_ready(void) { return disk_ready; }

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

/* Is that root the on-disk FAT32 volume?  The boot self-test asks before
 * filling the volume to provoke ENOSPC: a volume with no bottom to hit would
 * walk straight into the OOM tests' territory.  A diskless boot answers
 * nothing at "/", so the question still has a false answer worth asking for. */
bool vfs_root_is_fat(void) { return root_ops() == &fat32_ops; }

/* Is that root the on-disk ext2 volume?  The counterpart of
 * vfs_root_is_fat(): the boot self-test asks which filesystem owns "/" before
 * making assertions that hold on only one of them (free-space accounting,
 * mnt_data identity).  A diskless boot answers false, like the FAT one. */
bool vfs_root_is_ext2(void) { return root_ops() == &ext2_ops; }

/* The block registry: every device the system knows about, in the order
 * diskinfo reports them.  A driver's device and a parsed partition are
 * registered the same way -- a partition *is* a device, with its own name and
 * its own bounds.
 *
 * The table has a fixed capacity because it is a fixed array, not because a
 * full table is a usable state: once it fills, blk_register() refuses the
 * newcomer and says so.  It never accepts a device and then drops it on the
 * floor.
 *
 * Returns 0 when `b` is in the table, LNXRM_EFAIL when it could not be taken
 * (full or not a device).  Callers that must have their device visible -- the
 * boot disks -- get a loud refusal instead of silently having no disk. */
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
/* test support: hand the registry over to a case (the table is emptied and
 * the real devices parked here) and take it back.  A case that drives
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

/* which volume goes where
 *
 * Two rules, and the second is the one that makes the first safe:
 *   1. a volume is placed by home_volume(): "/" only to a volume that
 *      carries /bin/init -- the disk this kernel can actually spawn pid 1
 *      from -- and every other volume to the first free /mnt[N];
 *   2. "a filesystem answers at /" is derived from the table
 *      (refresh_root()), never asserted by a caller.
 *
 * Rule 1 is what keeps a data disk from squatting at the root path and
 * displacing the disk that does carry pid 1. */

/* Is `prefix` already an active mount? */
static bool prefix_taken(const char *prefix)
{
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && !strcmp(mounts[i].prefix, prefix)) return true;
    return false;
}

/* How many mounts are live -- the table's real occupancy, since a slot an
 * umount left behind is reusable (register_mount()). */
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

    int rc = register_mount(ops, priv, prefix, false);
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

/* Where a volume may be mounted, in preference order.  The four data
 * placements (/ plus three spares) leave the rest of MAX_MOUNTS to the
 * builtin /dev and explicit mount(2)s; the trailing NULLs are slots a data
 * volume never takes and home_volume() skips. */
static const char *const home_prefixes[MAX_MOUNTS] = {"/", "/mnt", "/mnt2", "/mnt3"};

static const char *home_volume(bool has_init)
{
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (i > 0 && !home_prefixes[i]) break;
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
 * before any probe runs, so diskinfo sees the full MBR list whether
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
         * of them, so a partition that cannot be mounted still stays visible
         * to diskinfo instead of hiding every later partition the table
         * lists. */
        struct blkdev *part_devs[MBR_MAX_PARTITIONS];
        for (int i = 0; i < MBR_MAX_PARTITIONS; i++) part_devs[i] = NULL;

        for (int i = 0; i < mbr.part_count; i++) {
            if (mbr.parts[i].type == PART_TYPE_NONE) continue;

            kprintf("[vfs] partition %d: type=0x%02X (%s)\n", i, mbr.parts[i].type,
                    mbr_type_name(mbr.parts[i].type));

            /* a partition is published as a device *before* anything is
             * tried on it, so diskinfo sees every partition of every disk
             * whether or not this volume happens to be one we can mount --
             * "the disk has a Linux partition on it" is exactly the case
             * that must stay visible.  Extended partitions are the exception: they are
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
             * tool felt like.  What actually decides which filesystem is on
             * the partition is the probe itself: ext2_mount() reads the
             * superblock magic at byte 1024, fat_mount() reads the boot
             * sector and checks the geometry -- so a Linux or NTFS partition
             * fails there in one sector read instead of by name. */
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

/* Mount one device's first volume where the rules put it.
 * Returns 0 = it became the root, 1 = a data volume, <0 = nothing to mount;
 * `mounted` (optional) receives the mount object so the ktest case behind
 * vfs_probe_home() can release it -- fs_ops has no release hook. */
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
    if (register_mount(ops, priv, where, false) != 0) return LNXRM_EFAIL;
    if (mounted) *mounted = priv;

    /* the FAT32 helpers that take no mount argument work through
     * fat_priv, and with it every boot self-test that drives them -- they
     * must name the volume paths under "/" resolve through, never whichever
     * volume happened to mount first or last.  fat_mount() itself claims the
     * pointer only when it is empty (see fat32.c), so probe order alone
     * cannot decide this on a machine with a data disk enumerated first.
     * The ops test is load-bearing: an ext2 root's priv is not a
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

/* Place every registered disk volume, and report whether one of them became
 * the root: 0 = "/" has a disk on it, negative = it does not.  A data volume
 * that mounted is not that answer -- main.c tells the two apart with
 * vfs_data_volume_ready().
 *
 * The policy is "every device that actually mounts", each with its own attempt
 * line: a speculative probe that finds a phantom disk must not lock out the
 * real one behind it.  The loop does NOT stop at the device that filled "/":
 * a data disk behind the boot disk still gets placed at /mnt..., and a boot
 * disk behind a data disk still wins "/" because only its volume carries
 * /bin/init.
 *
 * The bound is snapshotted because an attempt *grows* the table: the
 * partitions of disk N are registered while disk N is being tried, and a bound
 * read fresh each round would then walk into those partitions and try to parse
 * a partition table on them. */
int vfs_try_mount_disk(void)
{
    int n = blk_count;
    if (!n) return LNXRM_EFAIL;
    int root = LNXRM_EFAIL;
    for (int i = 0; i < n; i++)
        if (vfs_try_mount_one(blk_list[i], NULL) == 0) root = 0;
    return root;
}

/* does any volume answer *below* "/"? This is what separates "no disk"
 * from "a disk, just not one that can be booted from" -- two cases that look
 * identical through vfs_root_ready(), which only ever knows about "/". */
bool vfs_data_volume_ready(void)
{
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && mounts[i].prefix_len > 1) return true;
    return false;
}

#ifdef CONFIG_KTEST
/* test support (ktest/t_vfs.c): the root mount's {ops, priv}, so a case
 * can take "/" down and put the very same volume back.  umount deactivates a
 * mount, it never releases it, so the object handed out here stays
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

/* drive the placement rules directly -- find `bd`'s first volume and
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

/* Free space of the filesystem that owns `path`, in bytes.  Routed through
 * fs_for_path() like every other path operation, so the answer comes from the
 * mount the path resolves to.  Returns a negative LNXRM error when no mount
 * answers the path or the filesystem has no such hook; 0 is a legitimate
 * answer for a volume that is full or read-only. */
long vfs_free_space(const char *path)
{
    char abuf[128];
    const char *p = abs_path(path, abuf, sizeof(abuf));
    if (!p) return LNXRM_ENAMETOOLONG;
    struct mounted_fs *m = fs_for_path(&p);
    if (!m || !m->ops->freespace) return LNXRM_ENOSYS;
    return (long)m->ops->freespace(m->priv);
}
