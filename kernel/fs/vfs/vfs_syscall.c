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

/* The descriptor table and every sys_* that lands on it.  Split out of
 * vfs.c: the core file keeps routing, lookup, the permission gate and the
 * mount table; this file owns fd slots, the read/write/seek plumbing and
 * the per-syscall wrappers (sys_open .. sys_getdent). */
#include <sys/vfs.h>
#include <sys/sched.h>
#include <sys/cred.h>
#include <fs/disk.h>
#include <console.h>
#include <uapi/lnxrm_abi.h>
#include <internal/vfs_internal.h>

int copy_from_user(void *, const void *, size_t);
int copy_to_user(void *, const void *, size_t);
bool user_ptr_ok(u64 p, u64 n);
bool user_ptr_writable(u64 p, u64 n);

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

/* The shared body of open/openat: resolve, gate, and take the first free
 * descriptor slot.  `mode` only matters when O_CREAT is set. */
static long open_common(const char *path, int flags, u32 mode)
{
    struct file *f = NULL;
    long err = vfs_open_file(path, flags, mode, &f);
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

long sys_open(const char *path, int flags)
{
    /* O_CREAT's mode: open(2) has no mode argument, so the POSIX default
     * (0666) masked by the process umask is the one answer.  openat(71) is
     * the door that carries an explicit mode. */
    u32 mode = 0666u & ~(current ? current->cred.umask : 0u);
    return open_common(path, flags, mode);
}

long sys_openat(int dirfd, const char *path, int flags, u32 mode)
{
    if (!path) return LNXRM_EFAULT;
    if (dirfd != LNXRM_AT_FDCWD) {
        /* Resolving against an arbitrary directory descriptor needs a
         * path to splice, and a descriptor does not carry one.  A bad
         * descriptor is EBADF; a good one this kernel cannot honour is
         * ENOSYS rather than a silent resolution against the cwd. */
        struct files_struct *fs = current->files;
        if (!fs || dirfd < 0 || dirfd >= NR_FDS || !fs->fds[dirfd])
            return LNXRM_EBADF;
        return LNXRM_ENOSYS;
    }
    u32 m = mode & 07777u;
    if (current) m &= ~current->cred.umask;
    return open_common(path, flags, m);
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
    long perm = vfs_perm_parent(path, CRED_MAY_WRITE | CRED_MAY_EXEC);
    if (perm < 0) return perm;
    u32 mode = 0777u & ~(current ? current->cred.umask : 0u);
    return m->ops->mkdir(m->priv, p, mode);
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
    long perm = vfs_perm_remove(path);
    if (perm < 0) return perm;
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
    long perm = vfs_perm_remove(path);
    if (perm < 0) return perm;
    return m->ops->rmdir(m->priv, p);
}

/* symlink(43): `target` is the link's CONTENT and is never normalised --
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
    long perm = vfs_perm_parent(path, CRED_MAY_WRITE | CRED_MAY_EXEC);
    if (perm < 0) return perm;
    return m->ops->symlink(m->priv, target, p);
}

/* link(44): both ends must resolve through ONE mount -- a directory entry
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
    long perm = vfs_perm_parent(newpath, CRED_MAY_WRITE | CRED_MAY_EXEC);
    if (perm < 0) return perm;
    return m1->ops->link(m1->priv, p1, p2);
}

/* readlink(45): the path names the link (the final component is not
 * followed), and the target lands in the caller's buffer with no
 * terminator.  Longer targets are truncated to the buffer -- readlink's
 * own contract; the kernel copies through a fixed 256-byte scratch because
 * the largest target symlink(43) accepts is 255 bytes. */
long sys_readlink(const char *path, char *ubuf, size_t len)
{
    char abuf[128];
    char kbuf[256];
    struct vnode vn;

    if (!path || !ubuf) return LNXRM_EFAULT;
    if (!len) return LNXRM_EINVAL;
    const char *norm = abs_path(path, abuf, sizeof(abuf));
    if (!norm) return LNXRM_ENAMETOOLONG;
    long err = vfs_lookup(norm, 0, 0, &vn, false);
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
    /* Renaming is a directory edit at both ends: the old parent loses the
     * name and the new parent gains it. */
    long perm = vfs_perm_parent(oldpath, CRED_MAY_WRITE | CRED_MAY_EXEC);
    if (perm < 0) return perm;
    perm = vfs_perm_parent(newpath, CRED_MAY_WRITE | CRED_MAY_EXEC);
    if (perm < 0) return perm;
    return m1->ops->rename(m1->priv, p1, p2);
}

long sys_rename(const char *oldpath, const char *newpath)
{ return vfs_rename_path(oldpath, newpath); }

/* ---- ownership, mode and access calls (chmod 64 .. faccessat 72) ----
 *
 * All of them resolve the path once and then hand the node back through
 * close_node, exactly like stat.  The owner rules are POSIX's:
 *   chmod   -- the owner or root, nobody else;
 *   chown   -- root may name any id; the owner may change the GROUP to one
 *              of its own groups but cannot give the file away;
 *   access  -- the same permission rule open() uses, asked without opening.
 * A filesystem with no chmod/chown hook (FAT32, /dev) answers ENOSYS
 * rather than pretending the change stuck. */
static long lookup_node(const char *path, bool follow, struct vnode *vn)
{
    char abuf[128];
    const char *p = abs_path(path, abuf, sizeof(abuf));
    if (!p) return LNXRM_ENAMETOOLONG;
    return vfs_lookup(p, 0, 0, vn, follow);
}

static void node_release(struct vnode *vn)
{
    if (vn->ops && vn->ops->close_node) vn->ops->close_node(vn->mnt_data, vn->fs_data);
}

long sys_chmod(const char *path, u32 mode)
{
    struct vnode vn;
    long err = lookup_node(path, true, &vn);
    if (err < 0) return err;
    long rc;
    if (current && !cred_may_chmod(&current->cred, vn.uid))
        rc = LNXRM_EACCES;
    else if (!vn.ops || !vn.ops->chmod)
        rc = LNXRM_ENOSYS;
    else
        rc = vn.ops->chmod(vn.mnt_data, vn.fs_data, mode & 07777u);
    node_release(&vn);
    return rc;
}

/* `uid`/`gid` of (u32)-1 mean "leave this id alone". */
static long chown_common(const char *path, u32 uid, u32 gid, bool follow)
{
    struct vnode vn;
    long err = lookup_node(path, follow, &vn);
    if (err < 0) return err;

    long rc = 0;
    if (current) rc = cred_chown_check(&current->cred, vn.uid, uid, gid);
    if (!rc) {
        if (!vn.ops || !vn.ops->chown)
            rc = LNXRM_ENOSYS;
        else
            rc = vn.ops->chown(vn.mnt_data, vn.fs_data, uid, gid);
    }
    node_release(&vn);
    return rc;
}

long sys_chown(const char *path, u32 uid, u32 gid)
{ return chown_common(path, uid, gid, true); }

long sys_lchown(const char *path, u32 uid, u32 gid)
{ return chown_common(path, uid, gid, false); }

long sys_access(const char *path, int mode)
{
    if (mode & ~7) return LNXRM_EINVAL;
    struct vnode vn;
    long err = lookup_node(path, true, &vn);
    if (err < 0) return err;
    long rc = 0;
    if (current && !cred_perm(&current->cred, vn.uid, vn.gid, vn.mode, mode))
        rc = LNXRM_EACCES;
    node_release(&vn);
    return rc;
}

/* Reach the node a descriptor names: a regular file keeps a vnode copy,
 * a directory keeps its dir_iter (which captured the identity at open). */
static long fd_node(struct file *f, struct fs_ops **ops, void **mnt, void **node,
                    u32 *uid)
{
    if (f->is_dir) {
        struct dir_iter *it = f->priv;
        if (!it) return LNXRM_EBADF;
        *ops = it->ops;
        *mnt = it->mnt_data;
        *node = it->node;
        *uid = it->attr.uid;
        return 0;
    }
    struct vnode *vn = f->priv;
    if (!vn) return LNXRM_ENOSYS; /* character device: no inode to change */
    *ops = vn->ops;
    *mnt = vn->mnt_data;
    *node = vn->fs_data;
    *uid = vn->uid;
    return 0;
}

long sys_fchmod(int fd, u32 mode)
{
    struct file *f = fd_get(fd);
    if (!f) return LNXRM_EBADF;
    struct fs_ops *ops;
    void *mnt, *node;
    u32 uid;
    long err = fd_node(f, &ops, &mnt, &node, &uid);
    if (err < 0) return err;
    if (current && !cred_may_chmod(&current->cred, uid))
        return LNXRM_EACCES;
    if (!ops || !ops->chmod) return LNXRM_ENOSYS;
    return ops->chmod(mnt, node, mode & 07777u);
}

long sys_fchown(int fd, u32 uid, u32 gid)
{
    struct file *f = fd_get(fd);
    if (!f) return LNXRM_EBADF;
    struct fs_ops *ops;
    void *mnt, *node;
    u32 owner;
    long err = fd_node(f, &ops, &mnt, &node, &owner);
    if (err < 0) return err;
    if (current && cred_chown_check(&current->cred, owner, uid, gid) < 0)
        return LNXRM_EACCES;
    if (!ops || !ops->chown) return LNXRM_ENOSYS;
    return ops->chown(mnt, node, uid, gid);
}

/* fstat(70): the same record stat(2) builds, from the descriptor instead
 * of a path.  A node opened before a chmod reports what the open saw --
 * the same snapshot rule stat's own doc states -- because the vnode copy
 * is what the descriptor owns. */
long sys_fstat(int fd, struct lnxrm_stat *buf)
{
    struct file *f = fd_get(fd);
    if (!f) return LNXRM_EBADF;
    if (!buf) return LNXRM_EFAULT;

    struct lnxrm_stat st;
    memset(&st, 0, sizeof(st));
    st.st_blksize = 512;
    st.st_nlink = 1;
    if (f->is_dir) {
        struct dir_iter *it = f->priv;
        st.st_dev = it ? it->attr.dev : 0;
        st.st_ino = it ? it->attr.ino : 0;
        st.st_mode = it && it->attr.mode ? it->attr.mode
                                         : (LNXRM_S_IFDIR | 0755);
        st.st_uid = it ? it->attr.uid : 0;
        st.st_gid = it ? it->attr.gid : 0;
    } else if (f->priv) {
        struct vnode *vn = f->priv;
        u64 size = vfs_file_size_now(f);
        st.st_dev = vn->dev;
        st.st_ino = vn->ino;
        st.st_mode = vn->mode ? vn->mode : (LNXRM_S_IFREG | 0644);
        st.st_uid = vn->uid;
        st.st_gid = vn->gid;
        st.st_nlink = vn->nlink ? vn->nlink : 1;
        st.st_size = size;
        st.st_blocks = (size + 511) / 512;
    } else {
        /* A character device: no inode, and /dev's published mode. */
        st.st_mode = LNXRM_S_IFCHR | 0666;
    }
    if (copy_to_user(buf, &st, sizeof(st)) < 0) return LNXRM_EFAULT;
    return 0;
}

/* ---- cwd: chdir(35) / getcwd(36) ----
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
    /* Standing in a directory needs search permission on it. */
    if (current &&
        !cred_perm(&current->cred, a.uid, a.gid, a.mode, CRED_MAY_EXEC))
        return LNXRM_EACCES;

    memcpy(current->fs->cwd, nbuf, nl + 1); /* nl counts the text, +1 the NUL */
    return 0;
}

/* getcwd(36): the cwd back to user space, NUL-terminated.  Answers 0 on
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

/* ioctl(47): the fd gate first, then the flavour's own request door.  A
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
