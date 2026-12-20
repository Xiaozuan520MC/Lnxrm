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
#include <uapi/lnxrm_abi.h> /* device request codes and ABI structs */
#include <uapi/ps2-keyboard.h>   /* LNXRM_KBD_CHANNEL */
#include <uapi/ps2-mouse.h>      /* LNXRM_MOUSE_CHANNEL */
#include <sys/input.h>          /* unified input queue doors (/dev/input0) */
#include <sys/dipc.h>           /* channel backing (/dev/dipc-*) */
#include <sys/ps2.h>            /* role broker doors (/dev/ps2-*) */
#include <fs/procfs.h>          /* the builtin /proc mount */
#include <fs/sysfs.h>           /* the builtin /sys mount */
#include <internal/fb_internal.h> /* /dev/fb0's mmap/ioctl doors */

/* ---- fat32 backend (kernel/fs/fat32.c) ---- */
#include <fs/fat32.h> /* fat_priv, set here when a volume takes "/" */
/* ---- ext2 backend (kernel/fs/ext2/) ---- */
#include <fs/ext2.h>  /* ext2_priv, the same role for the root volume */
#include <internal/vfs_internal.h>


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
struct mounted_fs *fs_for_path(const char **path)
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
const char *abs_path(const char *path, char *buf, size_t bufsz)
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

/* ---------------- permission gate ----------------
 *
 * One check for every path operation: the caller's credential against the
 * inode's owner, group and mode.  A task that is not `current` (the boot
 * probe, a ktest driving the fs_ops table directly) passes -- there is no
 * credential to judge, and refusing would make kernel bring-up depend on a
 * process that does not exist yet. */
long vfs_perm_vnode(const struct vnode *vn, int want)
{
    if (!current) return 0;
    return cred_perm(&current->cred, vn->uid, vn->gid, vn->mode, want)
               ? 0 : LNXRM_EACCES;
}

/* Attribute of the directory holding `abs` (a normalised absolute path):
 * strip trailing slashes, then the last component; the parent of "/" is
 * "/" itself.  Returns the stat error when the parent cannot be resolved
 * (a missing or unreadable component). */
static long vfs_parent_attr(const char *abs, struct vfs_attr *dir)
{
    char buf[128];
    size_t n = strlen(abs);

    if (n >= sizeof(buf)) return LNXRM_ENAMETOOLONG;
    memcpy(buf, abs, n + 1);
    while (n > 1 && buf[n - 1] == '/') buf[--n] = 0;
    while (n > 1 && buf[n - 1] != '/') n--;
    if (n > 0 && buf[n - 1] == '/') n--;
    if (n == 0) { buf[0] = '/'; buf[1] = 0; }
    else buf[n] = 0;

    long err = vfs_stat_path(buf, dir);
    if (err < 0) return err;
    return dir->type == V_DIR ? 0 : LNXRM_ENOTDIR;
}

/* May the caller search/modify the directory holding `abs`? */
long vfs_perm_parent(const char *abs, int want)
{
    struct vfs_attr dir;
    long err = vfs_parent_attr(abs, &dir);
    if (err < 0) return err;
    if (!current) return 0;
    return cred_perm(&current->cred, dir.uid, dir.gid, dir.mode, want)
               ? 0 : LNXRM_EACCES;
}

/* unlink/rmdir: parent write+execute, plus the sticky-bit rule -- in a
 * 01777 directory (the /tmp shape) only the entry's owner, the
 * directory's owner or root may remove a name. */
long vfs_perm_remove(const char *abs)
{
    struct vfs_attr dir;
    long err = vfs_parent_attr(abs, &dir);
    if (err < 0) return err;
    if (!current) return 0;
    if (!cred_perm(&current->cred, dir.uid, dir.gid, dir.mode,
                   CRED_MAY_WRITE | CRED_MAY_EXEC))
        return LNXRM_EACCES;
    if (!(dir.mode & 01000) || cred_root(&current->cred)) return 0;
    struct vfs_attr tgt;
    err = vfs_stat_path_nofollow(abs, &tgt);
    if (err < 0) return err;
    if (current->cred.uid == tgt.uid || current->cred.uid == dir.uid) return 0;
    return LNXRM_EACCES;
}

/* Resolve a path to a vnode, honouring O_CREAT (with the creation `mode`).
 * O_TRUNC is deliberately NOT handled here: it is a write, so it runs in
 * vfs_open_file() after the permission gate.
       *
 * `follow` is false only for the final component (lstat/readlink): a
 * filesystem with symlinks then reports the link itself, while every
 * intermediate component still follows.  A filesystem without symlinks
 * leaves lookup_nofollow NULL and the ordinary lookup answers -- there is
 * nothing for it to stop at. */
long vfs_lookup(const char *path, int flags, u32 mode, struct vnode *vn,
                       bool follow)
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
        /* Creating a name needs write AND search permission on the
         * directory that will hold it. */
        long perr = vfs_perm_parent(path, CRED_MAY_WRITE | CRED_MAY_EXEC);
        if (perr < 0) return perr;
        int crc = ops->create(mnt, p, mode);
        if (crc < 0)
            return crc == LNXRM_EIO ? LNXRM_EIO : LNXRM_EACCES; /* EACCES-ish */
        int rrc = lookfn(mnt, p, vn);
        if (rrc < 0) return rrc == LNXRM_EIO ? LNXRM_EIO : LNXRM_ENOENT;
        vn->size = 0;
    }
    /* O_TRUNC is NOT handled here: it is a write to the file, so the
     * caller's permission has to be checked first -- doing it during the
     * lookup would let an open that is about to be refused (O_WRONLY on a
     * 0444 file) empty the file on its way out.  vfs_open_file() runs the
     * truncation right after the permission gate. */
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
 * the normalised absolute path it was resolved from; the descriptor keeps a
 * copy (procfs reports it) and a directory scan uses it.  A synthesised
 * filesystem's open_node hook runs here, before the descriptor escapes, so
 * its refusal costs the caller nothing. */
struct file *file_alloc(const struct vnode *vn, int flags,
                        const char *path, long *err)
{
    *err = LNXRM_ENOMEM;
    struct file *f = kmalloc(sizeof(*f));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    f->flags = flags;
    f->refcnt = 1;
    strncpy(f->path, path, sizeof(f->path) - 1);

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
        /* fstat/chmod on this descriptor have no path to resolve again. */
        it->attr.type = vn->type;
        it->attr.ino = vn->ino;
        it->attr.dev = vn->dev;
        it->attr.ro = vn->ro;
        it->attr.nlink = vn->nlink;
        it->attr.uid = vn->uid;
        it->attr.gid = vn->gid;
        it->attr.mode = vn->mode;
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
        if (vn->ops && vn->ops->open_node) {
            long rc = vn->ops->open_node(vn->mnt_data, vn->fs_data,
                                         &f->fs_ctx, flags);
            if (rc < 0) {
                kfree(f->priv);
                kfree(f);
                *err = rc;
                return NULL;
            }
        }
    }
    return f;
}

long vfs_open_file(const char *path, int flags, u32 mode, struct file **out)
{
    char abuf[128];
    struct vnode vn;
    const char *p = abs_path(path, abuf, sizeof(abuf));
    if (!p) return LNXRM_ENAMETOOLONG;
    long err = vfs_lookup(p, flags, mode, &vn, true);
    if (err < 0) return err;
    /* open(2) follows a final symlink, so a V_LNK here would mean the
     * filesystem ignored that; refuse rather than hand it a regular file's
     * byte doors with no data behind them. */
    if (vn.type == V_LNK) return LNXRM_ELOOP;

    /* The access mode decides which permission bits the open needs.  It
     * runs after the lookup (which may have created the file) and before
     * any descriptor exists, so a refusal costs the caller no fd slot. */
    int amode = flags & (O_RDONLY | O_WRONLY | O_RDWR);
    int want = 0;
    if (amode != O_WRONLY) want |= CRED_MAY_READ;
    if (amode != O_RDONLY) want |= CRED_MAY_WRITE;
    if (flags & O_TRUNC) want |= CRED_MAY_WRITE;
    long perm = vfs_perm_vnode(&vn, want);
    if (perm < 0) {
        if (vn.ops && vn.ops->close_node) vn.ops->close_node(vn.mnt_data, vn.fs_data);
        return perm;
    }
    /* O_TRUNC now, on a file the caller is allowed to write: a truncation
     * that did not happen must fail the open (returning the file would
     * hand the caller something it believes is empty), and an O_TRUNC on
     * a file that cannot be written is an I/O error, not a silent
     * success.  A synthesised file has no length to truncate -- its bytes
     * are produced per read -- so write_ctx stands in for write here. */
    if ((flags & O_TRUNC) && vn.type == V_REG) {
        bool can = vn.ops && (vn.ops->write || vn.ops->write_ctx);
        if (!can || (vn.ops->write &&
                     vn.ops->write(vn.mnt_data, vn.fs_data, 0, NULL, 0) < 0)) {
            if (vn.ops && vn.ops->close_node)
                vn.ops->close_node(vn.mnt_data, vn.fs_data);
            return LNXRM_EIO;
        }
        vn.size = 0;
    }

    long aerr = 0;
    struct file *f = file_alloc(&vn, flags, p, &aerr);
    if (!f) {
        if (vn.ops && vn.ops->close_node)
            vn.ops->close_node(vn.mnt_data, vn.fs_data);
        return aerr;
    }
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
long stat_path(const char *path, struct vfs_attr *out, bool follow)
{
    char abuf[128];
    struct vnode vn;

    if (!path || !out) return LNXRM_EINVAL;
    const char *p = abs_path(path, abuf, sizeof(abuf));
    if (!p) return LNXRM_ENAMETOOLONG;
    long err = vfs_lookup(p, 0, 0, &vn, follow);
    if (err < 0) return err;

    out->type = vn.type;
    out->ino = vn.ino;
    out->dev = vn.dev;
    out->ro = vn.ro;
    out->nlink = vn.nlink ? vn.nlink : 1;
    out->uid = vn.uid;
    out->gid = vn.gid;
    out->mode = vn.mode;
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
/* ---------------- generic file/dir fops bridging to fs_ops -------------- */

/* the size the fs reports right now -- the fs size op when one is
 * provided, else the open-time snapshot (e.g. a dev vnode has none). */
u64 vn_size_now(struct file *f)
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
    long r;
    if (vn->ops && vn->ops->read_ctx)
        r = vn->ops->read_ctx(vn->mnt_data, vn->fs_data, f->fs_ctx, f->pos,
                              buf, n);
    else
        r = vn->ops->read(vn->mnt_data, vn->fs_data, f->pos, buf, n);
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
    long r;
    if (vn->ops && vn->ops->write_ctx)
        r = vn->ops->write_ctx(vn->mnt_data, vn->fs_data, f->fs_ctx, f->pos,
                               buf, n);
    else
        r = vn->ops->write(vn->mnt_data, vn->fs_data, f->pos, buf, n);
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
    if (vn && vn->ops && vn->ops->close_ctx)
        vn->ops->close_ctx(vn->mnt_data, vn->fs_data, f->fs_ctx);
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
    /* The kernel's own namespace: /proc next to the devices, so both are
     * resolvable whatever the disk root turns out to be. */
    register_builtin(&procfs_ops, "/proc");
    register_builtin(&sysfs_ops, "/sys");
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

int blkdev_count(void) { return blk_count; }

struct blkdev *blkdev_at(int i)
{ return (i >= 0 && i < blk_count) ? blk_list[i] : NULL; }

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



bool vfs_file_exists(const char *path)
{
    struct file *f = NULL;
    if (vfs_open_file(path, O_RDONLY, 0, &f) < 0 || !f) return false;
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
