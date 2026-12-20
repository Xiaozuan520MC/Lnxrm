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

/* kobject model and the sysfs view of it.  Registration happens once at
 * boot; afterwards the tree is read-only.  A kobject is a directory, each
 * entry of its type's attrs is a file whose bytes are produced by show(). */
#include <fs/sysfs.h>
#include <fs/procfs.h> /* LNXRM_OSRELEASE */
#include <sys/dev.h>
#include <sys/percpu.h>
#include <sys/spinlock.h>
#include <mm/mm.h>
#include <console.h>
#include <cpu.h>
#include <uapi/lnxrm_abi.h>

static struct kobject sysfs_root = {.name = "/"};
static u64 sysfs_id_seq;

struct kobject *kobject_create(const char *name, struct kobject *parent,
                               const struct kobj_type *type, void *priv)
{
    struct kobject *k = kmalloc(sizeof(*k));
    if (!k) return NULL;
    memset(k, 0, sizeof(*k));
    k->name = name;
    k->parent = parent;
    k->type = type;
    k->priv = priv;
    k->refcnt = 1;
    k->id = ++sysfs_id_seq;
    return k;
}

int kobject_add(struct kobject *kobj)
{
    if (!kobj || kobj->registered) return LNXRM_EINVAL;
    if (!kobj->parent) kobj->parent = &sysfs_root;
    struct kobject *p = kobj->parent;
    struct kobject **tail = &p->children;
    while (*tail) tail = &(*tail)->sibling;
    *tail = kobj;
    kobj->registered = true;
    return 0;
}

void kobject_del(struct kobject *kobj)
{
    if (!kobj || !kobj->registered) return;
    struct kobject **p = &kobj->parent->children;
    while (*p && *p != kobj) p = &(*p)->sibling;
    if (*p == kobj) *p = kobj->sibling;
    kobj->sibling = NULL;
    kobj->registered = false;
}

void kobject_put(struct kobject *kobj)
{
    if (!kobj || --kobj->refcnt > 0) return;
    if (kobj->type && kobj->type->release) kobj->type->release(kobj);
    kfree(kobj);
}

struct kobject *kobject_find(struct kobject *parent, const char *name)
{
    if (!parent) return NULL;
    for (struct kobject *k = parent->children; k; k = k->sibling)
        if (!strcmp(k->name, name)) return k;
    return NULL;
}

/* ---------------- sysfs dentries ---------------- */

struct sysfs_node {
    struct kobject *kobj;
    const struct kobj_attribute *attr; /* NULL = the kobject's directory */
};

struct sysfs_ctx {
    char *buf;
    size_t len;
};

#define SYSFS_BUF 4096

static const struct kobj_attribute *attr_find(const struct kobject *k,
                                              const char *name, int *idx_out)
{
    if (!k->type || !k->type->attrs) return NULL;
    for (int i = 0; k->type->attrs[i]; i++)
        if (!strcmp(k->type->attrs[i]->attr.name, name)) {
            if (idx_out) *idx_out = i;
            return k->type->attrs[i];
        }
    return NULL;
}

static const char *seg_next(const char *p, char *seg, size_t n)
{
    size_t i = 0;
    while (*p && *p != '/') {
        if (i + 1 < n) seg[i++] = *p;
        p++;
    }
    seg[i] = 0;
    while (*p == '/') p++;
    return p;
}

static int sysfs_lookup(void *mnt, const char *path, struct vnode *vn)
{
    (void)mnt;
    struct kobject *k = &sysfs_root;
    char seg[64];
    const char *p = path;

    while (p && *p) {
        p = seg_next(p, seg, sizeof(seg));
        int ai = 0;
        const struct kobj_attribute *ka = attr_find(k, seg, &ai);
        if (ka) {
            if (*p) return LNXRM_ENOTDIR;
            struct sysfs_node *n = kmalloc(sizeof(*n));
            if (!n) return LNXRM_ENOMEM;
            n->kobj = k;
            n->attr = ka;
            vn->type = V_REG;
            vn->ops = &sysfs_ops;
            vn->fs_data = n;
            vn->ino = (k->id << 8) | (u64)(ai + 1);
            vn->uid = 0;
            vn->gid = 0;
            vn->mode = ka->attr.mode;
            vn->nlink = 1;
            vn->ro = (ka->attr.mode & 0222) == 0;
            return 0;
        }
        struct kobject *c = kobject_find(k, seg);
        if (!c) return LNXRM_ENOENT;
        k = c;
    }

    struct sysfs_node *n = kmalloc(sizeof(*n));
    if (!n) return LNXRM_ENOMEM;
    n->kobj = k;
    n->attr = NULL;
    vn->type = V_DIR;
    vn->ops = &sysfs_ops;
    vn->fs_data = n;
    vn->ino = k->id << 8;
    vn->uid = 0;
    vn->gid = 0;
    vn->mode = LNXRM_S_IFDIR | 0555;
    vn->nlink = 1;
    return 0;
}

static void sysfs_close_node(void *mnt, void *node)
{
    (void)mnt;
    kfree(node);
}

static void sysfs_dput(struct dirent_out *d, const char *name, u8 type)
{
    memset(d, 0, sizeof(*d));
    strncpy(d->name, name, sizeof(d->name) - 1);
    d->type = type;
}

static int sysfs_getdent(void *mnt, void *dirnode, u64 *cookie,
                         struct dirent_out *d)
{
    (void)mnt;
    struct sysfs_node *n = dirnode;
    struct kobject *k = n->kobj;
    u64 i = *cookie;

    for (struct kobject *c = k->children; c; c = c->sibling) {
        if (i-- == 0) {
            sysfs_dput(d, c->name, 4);
            (*cookie)++;
            return 1;
        }
    }
    if (k->type && k->type->attrs) {
        for (int a = 0; k->type->attrs[a]; a++) {
            if (i-- == 0) {
                sysfs_dput(d, k->type->attrs[a]->attr.name, 8);
                (*cookie)++;
                return 1;
            }
        }
    }
    return 0;
}

/* ---------------- attribute files ---------------- */

static int sysfs_open_node(void *mnt, void *node, void **ctx, int flags)
{
    (void)mnt;
    struct sysfs_node *n = node;
    if (!n->attr) return 0;
    struct sysfs_ctx *c = kmalloc(sizeof(*c));
    if (!c) return LNXRM_ENOMEM;
    c->buf = kmalloc(SYSFS_BUF);
    if (!c->buf) {
        kfree(c);
        return LNXRM_ENOMEM;
    }
    c->len = 0;
    if (!(flags & O_WRONLY) && n->attr->show) {
        long r = n->attr->show(n->kobj, c->buf, SYSFS_BUF);
        if (r < 0) {
            kfree(c->buf);
            kfree(c);
            return (int)r;
        }
        c->len = (size_t)r;
    }
    *ctx = c;
    return 0;
}

static long sysfs_read_ctx(void *mnt, void *node, void *ctx, u64 off,
                           void *buf, size_t n)
{
    (void)mnt;
    (void)node;
    struct sysfs_ctx *c = ctx;
    if (off >= c->len) return 0;
    size_t take = c->len - (size_t)off;
    if (take > n) take = n;
    memcpy(buf, c->buf + off, take);
    return (long)take;
}

static long sysfs_write_ctx(void *mnt, void *node, void *ctx, u64 off,
                            const void *buf, size_t n)
{
    (void)mnt;
    (void)ctx;
    struct sysfs_node *sn = node;
    if (!sn->attr || !sn->attr->store) return LNXRM_EACCES;
    if (off != 0) return LNXRM_EINVAL;
    return sn->attr->store(sn->kobj, buf, n);
}

static void sysfs_close_ctx(void *mnt, void *node, void *ctx)
{
    (void)mnt;
    (void)node;
    struct sysfs_ctx *c = ctx;
    if (!c) return;
    kfree(c->buf);
    kfree(c);
}

struct fs_ops sysfs_ops = {
    .lookup = sysfs_lookup,
    .getdent = sysfs_getdent,
    .close_node = sysfs_close_node,
    .open_node = sysfs_open_node,
    .read_ctx = sysfs_read_ctx,
    .write_ctx = sysfs_write_ctx,
    .close_ctx = sysfs_close_ctx,
    .name = "sysfs",
};

/* ---------------- the published tree ---------------- */

/* vsnprintf takes a va_list; attribute shows want the printf shape. */
static long fmt(char *buf, size_t n, const char *f, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, f);
    size_t r = vsnprintf(buf, n, f, ap);
    __builtin_va_end(ap);
    return (long)r;
}

static long block_size_show(struct kobject *k, char *buf, size_t n)
{
    int idx = (int)(uptr)k->priv;
    struct blkdev *b = blkdev_at(idx);
    if (!b) return LNXRM_ENOENT;
    return fmt(buf, n, "%lu\n", (unsigned long)b->num_sectors);
}

static long block_dev_show(struct kobject *k, char *buf, size_t n)
{
    int idx = (int)(uptr)k->priv;
    return fmt(buf, n, "0:%d\n", idx);
}

static long cpu_online_show(struct kobject *k, char *buf, size_t n)
{
    int id = (int)(uptr)k->priv;
    return fmt(buf, n, "%d\n",
               cpu_table[id].started || cpu_table[id].bsp ? 1 : 0);
}

/* The range of CPUs that are online, in Linux's cpulist form. */
static long cpus_online_show(struct kobject *k, char *buf, size_t n)
{
    (void)k;
    int last = -1;
    for (int i = 0; i < MAX_CPUS; i++)
        if (cpu_table[i].started || cpu_table[i].bsp) last = i;
    if (last < 0) return fmt(buf, n, "\n");
    return fmt(buf, n, "0-%d\n", last);
}

static long osrelease_show(struct kobject *k, char *buf, size_t n)
{
    (void)k;
    return fmt(buf, n, "%s\n", LNXRM_OSRELEASE);
}

static long charmem_dev_show(struct kobject *k, char *buf, size_t n)
{
    u64 ino = (u64)(uptr)k->priv;
    return fmt(buf, n, "%lu:0\n", (unsigned long)ino);
}

static const struct kobj_attribute block_size_attr = {
    .attr = {"size", LNXRM_S_IFREG | 0444}, .show = block_size_show};
static const struct kobj_attribute block_dev_attr = {
    .attr = {"dev", LNXRM_S_IFREG | 0444}, .show = block_dev_show};
static const struct kobj_attribute *const block_attrs[] = {&block_size_attr,
                                                           &block_dev_attr,
                                                           NULL};
static const struct kobj_type block_type = {.attrs = block_attrs};

static const struct kobj_attribute charmem_dev_attr = {
    .attr = {"dev", LNXRM_S_IFREG | 0444}, .show = charmem_dev_show};
static const struct kobj_attribute *const charmem_attrs[] = {&charmem_dev_attr,
                                                             NULL};
static const struct kobj_type charmem_type = {.attrs = charmem_attrs};

static const struct kobj_attribute cpu_online_attr = {
    .attr = {"online", LNXRM_S_IFREG | 0444}, .show = cpu_online_show};
static const struct kobj_attribute *const cpu_attrs[] = {&cpu_online_attr, NULL};
static const struct kobj_type cpu_type = {.attrs = cpu_attrs};

static const struct kobj_attribute cpus_online_attr = {
    .attr = {"online", LNXRM_S_IFREG | 0444}, .show = cpus_online_show};
static const struct kobj_attribute *const cpus_attrs[] = {&cpus_online_attr,
                                                          NULL};
static const struct kobj_type cpus_type = {.attrs = cpus_attrs};

static const struct kobj_attribute osrelease_attr = {
    .attr = {"osrelease", LNXRM_S_IFREG | 0444}, .show = osrelease_show};
static const struct kobj_attribute *const kernel_attrs[] = {&osrelease_attr,
                                                            NULL};
static const struct kobj_type kernel_type = {.attrs = kernel_attrs};

static struct kobject *mkdir(const char *name, struct kobject *parent,
                             const struct kobj_type *type, void *priv)
{
    struct kobject *k = kobject_create(name, parent, type, priv);
    if (!k) return NULL;
    if (kobject_add(k) < 0) {
        kobject_put(k);
        return NULL;
    }
    return k;
}

void sysfs_init(void)
{
    /* /sys/block/<dev>: one directory per registered block device. */
    struct kobject *block = mkdir("block", &sysfs_root, NULL, NULL);
    if (block)
        for (int i = 0; i < blkdev_count(); i++) {
            struct blkdev *b = blkdev_at(i);
            if (b) mkdir(b->name, block, &block_type, (void *)(uptr)i);
        }

    /* /sys/class/mem/<name>: the character devices devfs registered. */
    struct kobject *cls = mkdir("class", &sysfs_root, NULL, NULL);
    struct kobject *mem = cls ? mkdir("mem", cls, NULL, NULL) : NULL;
    if (mem) {
        int idx = 0;
        const char *name;
        u64 ino;
        while (devfs_iter(&idx, &name, &ino)) mkdir(name, mem, &charmem_type, (void *)(uptr)ino);
    }

    /* /sys/devices/system/cpu: one directory per logical CPU. */
    struct kobject *devices = mkdir("devices", &sysfs_root, NULL, NULL);
    struct kobject *system = devices ? mkdir("system", devices, NULL, NULL) : NULL;
    struct kobject *cpus = system ? mkdir("cpu", system, &cpus_type, NULL) : NULL;
    if (cpus)
        for (int i = 0; i < MAX_CPUS; i++) {
            if (!cpu_table[i].started && !cpu_table[i].bsp) continue;
            char name[8];
            name[0] = 'c';
            name[1] = 'p';
            name[2] = 'u';
            name[3] = (char)('0' + i);
            name[4] = 0;
            char *copy = kmalloc(8);
            if (!copy) continue;
            memcpy(copy, name, 8);
            if (!mkdir(copy, cpus, &cpu_type, (void *)(uptr)i)) kfree(copy);
        }

    /* /sys/kernel/osrelease. */
    struct kobject *kern = mkdir("kernel", &sysfs_root, &kernel_type, NULL);
    (void)kern;
}
