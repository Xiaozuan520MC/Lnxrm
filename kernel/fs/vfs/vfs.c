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

#include <fs/fat32.h> /* fat_priv, set here when a volume takes "/" */
#include <fs/ext2.h>  /* ext2_priv, the same role for the root volume */
#include <internal/vfs_internal.h>


long console_read(struct file *f, void *buf, size_t n);
long console_write(struct file *f, const void *buf, size_t n);

int copy_from_user(void *, const void *, size_t);
int copy_to_user(void *, const void *, size_t);
bool user_ptr_ok(u64 p, u64 n);
bool user_ptr_writable(u64 p, u64 n);

/* ---------------- routing */
struct mounted_fs *fs_for_path(const char **path)
{
    struct mounted_fs *best = NULL;
    const char *best_rest = NULL;

    for (int i = 0; i < mount_count; i++) {
        struct mounted_fs *m = &mounts[i];
        if (!m->active) continue;
        if (strncmp(*path, m->prefix, m->prefix_len)) continue;
        const char *rest = *path + m->prefix_len;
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


const char *abs_path(const char *path, char *buf, size_t bufsz)
{
    if (path[0] == '/') return path;
    const char *cwd = (current && current->fs->cwd[0]) ? current->fs->cwd : "/";
    if (cwd[0] == '/' && cwd[1] == 0) {
        if (bufsz < 2) return NULL;
        buf[0] = '/';
        size_t i;
        for (i = 1; i < bufsz - 2 && path[i - 1]; i++) buf[i] = path[i - 1];
        buf[i] = 0;
        if (i >= bufsz - 2 && path[i - 1]) return NULL;
        return buf;
    }
    size_t cl = strlen(cwd), plen = strlen(path);
    if (cl + plen + 2 >= bufsz) return NULL;
    memcpy(buf, cwd, cl);
    buf[cl] = '/';
    memcpy(buf + cl + 1, path, plen + 1);
    return buf;
}

const char *vfs_abs_path(const char *path, char *buf, size_t bufsz)
{
    return abs_path(path, buf, bufsz);
}

/* ---------------- permission gate */
long vfs_perm_vnode(const struct vnode *vn, int want)
{
    if (!current) return 0;
    return cred_perm(&current->cred, vn->uid, vn->gid, vn->mode, want)
               ? 0 : LNXRM_EACCES;
}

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

long vfs_lookup(const char *path, int flags, u32 mode, struct vnode *vn,
                       bool follow)
{
    const char *p = path;
    memset(vn, 0, sizeof(*vn));
    if (!strcmp(path, "/")) {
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
        if (lrc == LNXRM_EIO || lrc == LNXRM_ENOTDIR ||
            lrc == LNXRM_ELOOP || lrc == LNXRM_ENAMETOOLONG)
            return lrc;
        if (!(flags & O_CREAT) || !ops->create) return LNXRM_ENOENT; /* ENOENT */
        long perr = vfs_perm_parent(path, CRED_MAY_WRITE | CRED_MAY_EXEC);
        if (perr < 0) return perr;
        int crc = ops->create(mnt, p, mode);
        if (crc < 0)
            return crc == LNXRM_EIO ? LNXRM_EIO : LNXRM_EACCES; /* EACCES-ish */
        int rrc = lookfn(mnt, p, vn);
        if (rrc < 0) return rrc == LNXRM_EIO ? LNXRM_EIO : LNXRM_ENOENT;
        vn->size = 0;
    }
    if (m->builtin) {
        vn->mnt_data = NULL;
        vn->dev = 0;
    } else {
        vn->mnt_data = m->priv;
        vn->dev = (u64)(m - mounts) + 1;
    }
    return 0;
}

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
        if (!vn->devnode) {
            kfree(f);
            return NULL;
        }
        f->ops = &dev_fops;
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
    if (vn.type == V_LNK) return LNXRM_ELOOP;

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
    if (vn.type == V_CHR && vn.devnode->ops->backing) {
        long err = 0;
        struct file *bf = vn.devnode->ops->backing(vn.devnode, flags, &err);
        kfree(f);
        if (!bf) return err ? err : LNXRM_ENOMEM;
        *out = bf;
        return 0;
    }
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
    out->size = vn.type != V_DIR && vn.ops && vn.ops->size
                    ? vn.ops->size(vn.mnt_data, vn.fs_data)
                    : vn.size;

    if (vn.ops && vn.ops->close_node) vn.ops->close_node(vn.mnt_data, vn.fs_data);
    return 0;
}

long vfs_stat_path(const char *path, struct vfs_attr *out)
{ return stat_path(path, out, true); }

long vfs_stat_path_nofollow(const char *path, struct vfs_attr *out)
{ return stat_path(path, out, false); }

size_t vfs_file_size(struct file *f)
{
    if (!f || f->is_dir) return 0;
    struct vnode *vn = f->priv;
    if (!vn) return 0;
    return vn->size;
}

long vfs_read_file(struct file *f, void *buf, size_t n)
{ return f->ops->read(f, buf, n); }

bool vfs_file_is_regular(const struct file *f)
{
    return f && !f->is_dir && f->priv && !f->drv;
}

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
    if (!f || f->is_dir || !f->priv || !buf) return LNXRM_EINVAL;
    int mode = f->flags & (O_RDONLY | O_WRONLY | O_RDWR);
    if (mode != O_WRONLY && mode != O_RDWR) return LNXRM_EBADF;
    struct vnode *vn = f->priv;
    if (!vn->ops || !vn->ops->write) return LNXRM_EINVAL;
    return vn->ops->write(vn->mnt_data, vn->fs_data, off, buf, n);
}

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
    filepage_drop_file(f);
    if (f->ops && f->ops->close) f->ops->close(f);
    kfree(f);
}


u64 vn_size_now(struct file *f)
{
    struct vnode *vn = f->priv;
    if (!vn || f->is_dir) return 0;
    return vn->ops && vn->ops->size ? vn->ops->size(vn->mnt_data, vn->fs_data)
                                    : vn->size;
}

u64 vfs_file_size_now(struct file *f)
{
    if (!f) return 0;
    return vn_size_now(f);
}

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

static void dir_put(char *dst, u64 ino, const char *name, u8 type)
{
    struct lnxrm_dirent e;
    memset(&e, 0, sizeof(e));
    e.d_ino = ino;
    strncpy(e.d_name, name, sizeof(e.d_name) - 1);
    e.d_type = type;
    memcpy(dst, &e, sizeof(e));
}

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
    if (n < sizeof(struct lnxrm_dirent)) return LNXRM_EINVAL;
    if (it->err < 0) return it->err;
    while ((size_t)(cnt + (long)sizeof(struct lnxrm_dirent)) <= n) {
        if (it->stage == 0 && it->ops && it->ops->getdent) {
        memset(&d, 0, sizeof(d));
            int rc = it->ops->getdent(it->mnt_data, it->node, &it->cookie, &d);
        if (rc < 0) {
            it->err = rc;
            return cnt ? cnt : rc;
        }
            if (rc > 0) {
                dir_note_shadow(it, d.name);
                dir_put(p + cnt, d.ino, d.name, d.type);
                cnt += sizeof(struct lnxrm_dirent);
                continue;
            }
            it->stage = 1;
        }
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

/* ---- input stack as /dev character devices */
static long devf_admin_gate(const char *what)
{
    if (cred_capable(&current->cred, CAP_SYS_ADMIN)) return 0;
    kprintf("[cap] denied %s: pid %u (uid %u) lacks CAP_SYS_ADMIN\n", what,
            (unsigned)current->pid, (unsigned)current->cred.uid);
    return LNXRM_EACCES;
}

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

static int ps2_role_kbd = LNXRM_PS2_KBD;
static int ps2_role_mouse = LNXRM_PS2_MOUSE;

static long ps2_dev_open(struct dev *d, int flags)
{
    (void)flags;
    int role = *(int *)d->priv;
    long rc = devf_admin_gate(role == LNXRM_PS2_KBD ? "ps2-kbd_open"
                                                    : "ps2-mouse_open");
    if (rc < 0) return rc;
    long rc2 = sys_ps2_claim((u64)role);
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
    if (!ps2_cmd_allowed(role, b)) return LNXRM_EINVAL;
    long rc = sys_ps2_write((u64)role, b);
    return rc < 0 ? rc : 1; /* POSIX write returns the byte count */
}

static long ps2_dev_ioctl(struct dev *d, u64 req, u64 arg)
{
    int role = *(int *)d->priv;
    switch (req) {
    case LNXRM_PS2IO_CMD:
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

        if (current && current->signal_pending) return got ? (long)got : -4; /* -EINTR */

        if (!current) return got ? (long)got : -5; /* -EIO, no task context */

        current->state = T_SLEEPING;
        current->sleep_until = jiffies + 1;
        console_waiter_arm(current);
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

void vfs_init(void)
{
    blk_cache_init();
    register_builtin(&devfs_ops, "/dev");
    register_builtin(&procfs_ops, "/proc");
    register_builtin(&sysfs_ops, "/sys");
    dev_register("console", &console_dev_ops, NULL);
    dev_register("fb0", &fb_dev_ops, NULL);
    dev_register("kbd0", &kbd_dev_ops, NULL);
    dev_register("mouse0", &mouse_dev_ops, NULL);
    dev_register("input0", &input_dev_ops, NULL);
    dev_register("ps2-kbd", &ps2_dev_ops, &ps2_role_kbd);
    dev_register("ps2-mouse", &ps2_dev_ops, &ps2_role_mouse);
    dev_register("dipc-kbd", &dipc_dev_ops, (void *)LNXRM_KBD_CHANNEL);
    dev_register("dipc-mouse", &dipc_dev_ops, (void *)LNXRM_MOUSE_CHANNEL);
}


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
    if (n && !user_ptr_writable((u64)ubuf, (u64)n * 28)) return LNXRM_EFAULT;
    for (int i = 0; i < n; i++) {
        struct blkdev *b = blk_list[i];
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

long vfs_free_space(const char *path)
{
    char abuf[128];
    const char *p = abs_path(path, abuf, sizeof(abuf));
    if (!p) return LNXRM_ENAMETOOLONG;
    struct mounted_fs *m = fs_for_path(&p);
    if (!m || !m->ops->freespace) return LNXRM_ENOSYS;
    return (long)m->ops->freespace(m->priv);
}
