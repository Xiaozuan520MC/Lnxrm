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

#include <sys/shm.h>
#include <sys/vfs.h>
#include <sys/spinlock.h>
#include <sys/sched.h>
#include <console.h> /* memset / memcpy / strlen / strcmp / kprintf */
#include <mm/mm.h>   /* kmalloc / kfree */

LNXRM_STATIC_ASSERT(LNXRM_O_CREAT == O_CREAT && LNXRM_O_EXCL == O_EXCL,
                    "shm_open flags: abi and vfs.h disagree");

#define SHM_BUCKETS 32 /* power of two: the hash masks instead of dividing */

struct shm_ent {
    /* Canonical key: no leading '/', never empty, no interior '/'. */
    char name[LNXRM_SHM_NAME_MAX];
    u64 size;             /* page-rounded at creation, fixed forever */
    bool linked;          /* still in shm_tab[]?  Cleared before the entry's
                           * reference is dropped, so close_node can tell the
                           * normal case from a bug at a glance */
    struct file *file;    /* THE file: every opener shares this one */
    struct shm_ent *next;
};

static struct shm_ent *shm_tab[SHM_BUCKETS];
static spinlock_t shm_lock = SPINLOCK_INIT;
static u32 shm_live; /* entries created and not yet freed by close_node */

/* ---- table (every one of these runs with shm_lock held) ---- */

static u32 shm_hash(const char *key)
{
    u32 h = 5381;
    for (const char *p = key; *p; p++) h = h * 33 + (u8)*p;
    return h & (SHM_BUCKETS - 1);
}

static struct shm_ent *shm_find(const char *key)
{
    for (struct shm_ent *e = shm_tab[shm_hash(key)]; e; e = e->next)
        if (strcmp(e->name, key) == 0) return e;
    return NULL;
}

static void shm_remove(struct shm_ent *e)
{
    struct shm_ent **p = &shm_tab[shm_hash(e->name)];
    while (*p && *p != e) p = &(*p)->next;
    if (*p) *p = e->next;
}


static u64 shm_size(void *mnt, void *node)
{
    return ((struct shm_ent *)node)->size;
}

static int shm_node_read(void *mnt, void *node, u64 off, void *buf, size_t n)
{
    struct shm_ent *e = node;
    memset(buf, 0, n);
    if (off >= e->size) return 0;
    size_t left = (size_t)(e->size - off);
    if (left > n) left = n;
    return (int)left;
}

static int shm_node_write(void *mnt, void *node, u64 off, const void *buf, size_t n)
{
    if (n > 0x7fffffffU) return 0; /* `int` return: nothing this big is mapped */
    return (int)n;
}

static void shm_close_node(void *mnt, void *node)
{
    struct shm_ent *e = node;
    if (!e) return;

    u64 iflags;
    bool named;
    spin_lock_irqsave(&shm_lock, &iflags);
    named = e->linked;
    if (named) {
        shm_remove(e);
        e->linked = false;
    }
    spin_unlock_irqrestore(&shm_lock, iflags);
    /* Outside the lock: kprintf must never run under a spinlock. */
    if (named) kprintf("[shm] %s released while still named\n", e->name);

    shm_live--;
    kfree(e);
}

static struct fs_ops shm_fs_ops = {
    .lookup = NULL,
    .getdent = NULL,
    .read = shm_node_read,
    .write = shm_node_write,
    .size = shm_size,
    .close_node = shm_close_node,
    .create = NULL,
    .mkdir = NULL,
    .unlink = NULL,
    .rmdir = NULL,
    .rename = NULL,
    .freespace = NULL,
};

static struct file_ops shm_fops = {
    .read = NULL,
    .write = NULL,
    .getdent = NULL,
    .close = reg_close,
};

static struct file *shm_file_new(struct shm_ent *e)
{
    struct file *f = kmalloc(sizeof(*f));
    struct vnode *vn = kmalloc(sizeof(*vn));
    if (!f || !vn) {
        kfree(f);
        kfree(vn);
        return NULL;
    }

    memset(vn, 0, sizeof(*vn));
    vn->type = V_REG;      /* sys_mmap's second gate (kernel/syscall.c) */
    vn->size = e->size;    /* vfs_file_size()'s answer, the open-time snapshot */
    vn->fs_data = e;       /* what close_node receives, back to front */
    vn->ops = &shm_fs_ops; /* ...and what vfs_file_size_now/pread/pwrite use */
    vn->mnt_data = NULL;   /* no volume: an object is RAM, not a file on one,
                            * so stat's st_dev is 0 ("no volume behind this") */
    vn->ino = 0;
    vn->dev = 0;
    vn->ro = false;
    vn->uid = current ? current->cred.uid : 0;
    vn->gid = current ? current->cred.gid : 0;
    vn->mode = LNXRM_S_IFREG | 0666;

    memset(f, 0, sizeof(*f));
    f->ops = &shm_fops;
    f->flags = O_RDWR;
    f->refcnt = 1; /* the entry's reference */
    f->priv = vn; /* priv set, drv left NULL by the memset above */
    return f;
}

static long shm_norm(const char *in, char out[LNXRM_SHM_NAME_MAX])
{
    if (!in || !in[0]) return LNXRM_EINVAL;
    const char *p = in;
    while (*p == '/') p++;
    if (!*p) return LNXRM_EINVAL; /* "///": no name under the slashes */
    size_t n = strlen(p);
    if (n >= LNXRM_SHM_NAME_MAX) return LNXRM_ENAMETOOLONG;
    for (size_t i = 0; i < n; i++)
        if (p[i] == '/') return LNXRM_EINVAL;
    memcpy(out, p, n + 1);
    return 0;
}

long sys_shm_open(const char *name, int flags, u64 size)
{
    char key[LNXRM_SHM_NAME_MAX];
    long rc = shm_norm(name, key);
    if (rc < 0) return rc;

    if (flags & ~(O_CREAT | O_EXCL | O_WRONLY | O_RDWR)) return LNXRM_EINVAL;

    int slot = -1;
    for (int i = 0; i < NR_FDS; i++)
        if (!current->files->fds[i]) {
            slot = i;
            break;
        }
    if (slot < 0) return LNXRM_EMFILE;

    u64 iflags;

    spin_lock_irqsave(&shm_lock, &iflags);
    struct shm_ent *e = shm_find(key);
    if (e) {
        if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
            spin_unlock_irqrestore(&shm_lock, iflags);
            return LNXRM_EEXIST;
        }
        struct file *f = e->file;
        __sync_fetch_and_add(&f->refcnt, 1);
        spin_unlock_irqrestore(&shm_lock, iflags);
        current->files->fds[slot] = f;
        return slot;
    }
    spin_unlock_irqrestore(&shm_lock, iflags);

    if (!(flags & O_CREAT)) return LNXRM_ENOENT;
    if (!size) return LNXRM_EINVAL;
    if (size > LNXRM_SHM_MAX_SIZE) return LNXRM_ENOMEM;
    size = ALIGN_UP(size, PAGE_SIZE);

    struct shm_ent *ne = kmalloc(sizeof(*ne));
    if (!ne) return LNXRM_ENOMEM;
    memset(ne, 0, sizeof(*ne));
    memcpy(ne->name, key, strlen(key) + 1);
    ne->size = size;

    struct file *nf = shm_file_new(ne);
    if (!nf) {
        kfree(ne);
        return LNXRM_ENOMEM;
    }

    spin_lock_irqsave(&shm_lock, &iflags);
    e = shm_find(key);
    if (e) {
        struct file *f = e->file;
        __sync_fetch_and_add(&f->refcnt, 1);
        spin_unlock_irqrestore(&shm_lock, iflags);
        kfree(nf->priv);
        kfree(nf);
        kfree(ne);
        current->files->fds[slot] = f;
        return slot;
    }
    if (shm_live >= LNXRM_SHM_MAX_OBJECTS) {
        spin_unlock_irqrestore(&shm_lock, iflags);
        kfree(nf->priv);
        kfree(nf);
        kfree(ne);
        return LNXRM_ENOSPC;
    }

    ne->linked = true;
    ne->file = nf;
    __sync_fetch_and_add(&nf->refcnt, 1);
    {
        u32 b = shm_hash(key);
        ne->next = shm_tab[b];
        shm_tab[b] = ne;
    }
    shm_live++;
    spin_unlock_irqrestore(&shm_lock, iflags);

    current->files->fds[slot] = nf;
    return slot;
}

long sys_shm_unlink(const char *name)
{
    char key[LNXRM_SHM_NAME_MAX];
    long rc = shm_norm(name, key);
    if (rc < 0) return rc;

    u64 iflags;
    spin_lock_irqsave(&shm_lock, &iflags);
    struct shm_ent *e = shm_find(key);
    if (e) {
        shm_remove(e);   /* out of the table BEFORE the reference goes, so a
                          * racing shm_open can never reach a dying entry */
        e->linked = false;
    }
    spin_unlock_irqrestore(&shm_lock, iflags);
    if (!e) return LNXRM_ENOENT;

    vfs_close_file(e->file);
    return 0;
}

#ifdef CONFIG_KTEST
u32 shm_live_objects(void)
{
    u64 iflags;
    spin_lock_irqsave(&shm_lock, &iflags);
    u32 n = shm_live;
    spin_unlock_irqrestore(&shm_lock, iflags);
    return n;
}
#endif
