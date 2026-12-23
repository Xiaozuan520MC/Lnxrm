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

#include <sys/dipc.h>
#include <sys/vfs.h>
#include <sys/sched.h>
#include <mm/mm.h>       /* kmalloc / kfree / pmm_free */
#include <mm/filepage.h> /* filepage_get / filepage_drop_file */
#include <console.h>     /* memset / memcpy / strlen / strcmp / kprintf */

LNXRM_STATIC_ASSERT(LNXRM_DIPC_RING_SIZE == PAGE_SIZE,
                    "a dipc ring must fill exactly one frame");
LNXRM_STATIC_ASSERT(sizeof(struct dipc_hdr) == LNXRM_DIPC_HDR_SIZE,
                    "dipc header and its layout constant disagree");
LNXRM_STATIC_ASSERT(LNXRM_DIPC_PAY_SIZE > 1,
                    "the ring needs room for a payload and a full marker");


static struct dipc *dipc_head;
static u32 dipc_live; /* channels created and not yet freed by close_node */
spinlock_t dipc_lock = SPINLOCK_INIT;

struct dipc *dipc_find(const char *name)
{
    if (!name) return NULL;
    for (struct dipc *d = dipc_head; d; d = d->next)
        if (strcmp(d->name, name) == 0) return d;
    return NULL;
}

/* Caller holds dipc_lock. */
static void dipc_remove(struct dipc *d)
{
    struct dipc **p = &dipc_head;
    while (*p && *p != d) p = &(*p)->next;
    if (*p) *p = d->next;
}

static int dipc_norm(const char *in, char out[LNXRM_DIPC_NAME_MAX])
{
    if (!in || !in[0]) return LNXRM_EINVAL;
    const char *p = in;
    while (*p == '/') p++;
    if (!*p) return LNXRM_EINVAL;
    size_t n = strlen(p);
    if (n >= LNXRM_DIPC_NAME_MAX) return LNXRM_ENAMETOOLONG;
    for (size_t i = 0; i < n; i++)
        if (p[i] == '/') return LNXRM_EINVAL;
    memcpy(out, p, n + 1);
    return 0;
}


static u32 ring_next(u32 i)
{
    return (i + 1 == LNXRM_DIPC_PAY_SIZE) ? 0 : i + 1;
}

static u32 ring_adv(u32 i, u32 k)
{
    i += k;
    return i >= LNXRM_DIPC_PAY_SIZE ? i - LNXRM_DIPC_PAY_SIZE : i;
}

static u32 ring_count(const struct dipc_hdr *h)
{
    u32 rd = h->rd, wr = h->wr;
    return wr >= rd ? wr - rd : LNXRM_DIPC_PAY_SIZE - rd + wr;
}

static void ring_check(struct dipc_hdr *h)
{
    if (h->rd >= LNXRM_DIPC_PAY_SIZE || h->wr >= LNXRM_DIPC_PAY_SIZE) {
        h->rd = 0;
        h->wr = 0;
    }
}

static u32 ring_push(struct dipc *d, const u8 *buf, u32 len)
{
    struct dipc_hdr *h = (struct dipc_hdr *)d->ring;
    u8 *pay = d->ring + LNXRM_DIPC_HDR_SIZE;
    u32 rd = h->rd, wr = h->wr, n = 0;

    while (n < len && ring_next(wr) != rd) {
        pay[wr] = buf[n++];
        wr = ring_next(wr);
    }
    h->wr = wr; /* bytes first, index second: the index publishes them */
    return n;
}

static long ring_take(struct dipc *d, struct dipc_hdr *h, void *ubuf, u32 n)
{
    u8 *pay = d->ring + LNXRM_DIPC_HDR_SIZE;
    u32 rd = h->rd;
    u32 first = LNXRM_DIPC_PAY_SIZE - rd;
    if (first > n) first = n;

    if (copy_to_user(ubuf, pay + rd, first) < 0) return LNXRM_EFAULT;
    if (first < n && copy_to_user((u8 *)ubuf + first, pay, n - first) < 0)
        return LNXRM_EFAULT;

    h->rd = ring_adv(rd, n);
    return 0;
}

static long ring_take_k(struct dipc *d, struct dipc_hdr *h, void *kbuf, u32 n)
{
    u8 *pay = d->ring + LNXRM_DIPC_HDR_SIZE;
    u32 rd = h->rd;
    u32 first = LNXRM_DIPC_PAY_SIZE - rd;
    if (first > n) first = n;

    memcpy(kbuf, pay + rd, first);
    if (first < n) memcpy((u8 *)kbuf + first, pay, n - first);
    h->rd = ring_adv(rd, n);
    return 0;
}


static int dipc_node_read(void *mnt, void *node, u64 off, void *buf, size_t n);
static int dipc_node_write(void *mnt, void *node, u64 off, const void *buf, size_t n);
static u64 dipc_size(void *mnt, void *node);
static void dipc_close_node(void *mnt, void *node);
static long dipc_f_read(struct file *f, void *buf, size_t n);
static long dipc_f_write(struct file *f, const void *buf, size_t n);

static struct fs_ops dipc_fs_ops = {
    .lookup = NULL,
    .getdent = NULL,
    .read = dipc_node_read,
    .write = dipc_node_write,
    .size = dipc_size,
    .close_node = dipc_close_node,
    .create = NULL,
    .mkdir = NULL,
    .unlink = NULL,
    .rmdir = NULL,
    .rename = NULL,
    .freespace = NULL,
};

static struct file_ops dipc_fops = {
    .read = dipc_f_read,
    .write = dipc_f_write,
    .getdent = NULL,
    .close = reg_close,
};

static int dipc_node_read(void *mnt, void *node, u64 off, void *buf, size_t n)
{
    memset(buf, 0, n);
    if (off >= LNXRM_DIPC_RING_SIZE) return 0;
    size_t left = (size_t)(LNXRM_DIPC_RING_SIZE - off);
    if (left > n) left = n;
    return (int)left;
}

static int dipc_node_write(void *mnt, void *node, u64 off, const void *buf, size_t n)
{
    if (n > 0x7fffffffU) return 0; /* `int` return: nothing this big is mapped */
    return (int)n;
}

static u64 dipc_size(void *mnt, void *node)
{
    return LNXRM_DIPC_RING_SIZE; /* one frame, forever */
}

static void dipc_close_node(void *mnt, void *node)
{
    struct dipc *d = node;
    if (!d) return;

    u64 iflags;
    bool named;
    spin_lock_irqsave(&dipc_lock, &iflags);
    named = d->linked;
    if (named) {
        dipc_remove(d);
        d->linked = false;
    }
    spin_unlock_irqrestore(&dipc_lock, iflags);
    if (named) kprintf("[dipc] %s released while still named\n", d->name);

    pmm_free(d->ring_pa); /* the channel's OWN reference (filepage_get's) */
    dipc_live--;
    kfree(d);
}

static struct file *dipc_file_new(struct dipc *d)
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
    vn->size = LNXRM_DIPC_RING_SIZE;
    vn->fs_data = d;       /* what close_node receives, back to front */
    vn->ops = &dipc_fs_ops;
    vn->mnt_data = NULL;   /* no volume: a channel is RAM, not a file on one */
    vn->ino = 0;
    vn->dev = 0;
    vn->ro = false;
    vn->uid = 0;
    vn->gid = 0;
    vn->mode = LNXRM_S_IFREG | 0666;

    memset(f, 0, sizeof(*f));
    f->ops = &dipc_fops;
    f->flags = O_RDWR;
    f->refcnt = 1; /* the entry's reference */
    f->priv = vn; /* priv set, drv left NULL by the memset above */
    return f;
}


int dipc_create(const char *name, long (*sink)(const u8 *, u32))
{
    char key[LNXRM_DIPC_NAME_MAX];
    int rc = dipc_norm(name, key);
    if (rc < 0) return rc;

    struct dipc *d = kmalloc(sizeof(*d));
    if (!d) return LNXRM_ENOMEM;
    memset(d, 0, sizeof(*d));
    memcpy(d->name, key, strlen(key) + 1);
    d->sink = sink;

    struct file *f = dipc_file_new(d);
    if (!f) {
        kfree(d);
        return LNXRM_ENOMEM;
    }

    u64 pa = filepage_get(f, 0);
    if (!pa) {
        kfree(f->priv);
        kfree(f);
        kfree(d);
        return LNXRM_ENOMEM;
    }
    d->ring_pa = pa;
    d->ring = (u8 *)PHYS_TO_VIRT(pa);
    ((struct dipc_hdr *)d->ring)->rd = 0;
    ((struct dipc_hdr *)d->ring)->wr = 0;

    u64 iflags;
    int err = 0;
    spin_lock_irqsave(&dipc_lock, &iflags);
    if (dipc_find(key)) {
        err = LNXRM_EEXIST; /* somebody published the same name first */
    } else if (dipc_live >= LNXRM_DIPC_MAX) {
        err = LNXRM_ENOSPC;
    } else {
        d->linked = true;
        d->file = f;
        d->next = dipc_head;
        dipc_head = d;
        dipc_live++;
    }
    spin_unlock_irqrestore(&dipc_lock, iflags);
    if (!err) return 0;

    pmm_free(pa);
    filepage_drop_file(f);
    kfree(f->priv);
    kfree(f);
    kfree(d);
    return err;
}

int dipc_destroy(const char *name)
{
    char key[LNXRM_DIPC_NAME_MAX];
    int rc = dipc_norm(name, key);
    if (rc < 0) return rc;

    u64 iflags;
    struct file *f = NULL;
    spin_lock_irqsave(&dipc_lock, &iflags);
    struct dipc *d = dipc_find(key);
    if (d) {
        dipc_remove(d);   /* out of the table BEFORE the reference goes, so a
                           * racing dipc_create can never find a dying entry */
        d->linked = false;
        f = d->file;      /* read under the lock: the pointer is why we hold it */
    }
    spin_unlock_irqrestore(&dipc_lock, iflags);
    if (!d) return LNXRM_ENOENT;

    vfs_close_file(f);
    return 0;
}


u32 dipc_push(const char *name, const u8 *buf, u32 len)
{
    if (!name || !buf || !len) return 0;

    u64 iflags;
    struct task *wakees = NULL;
    u32 stored = 0;

    spin_lock_irqsave(&dipc_lock, &iflags);
    struct dipc *d = dipc_find(name);
    if (d) {
        stored = ring_push(d, buf, len);
        if (stored < len) d->dropped += len - stored;
        wakees = d->waiters;
        d->waiters = NULL;
    }
    spin_unlock_irqrestore(&dipc_lock, iflags);

    while (wakees) {
        struct task *next = wakees->wait_next;
        wakees->wait_next = NULL;
        sched_wake_task(wakees);
        wakees = next;
    }
    return stored;
}


struct dipc *dipc_from_fd(int fd)
{
    if (!current || fd < 0 || fd >= NR_FDS) return NULL;
    struct file *f = current->files->fds[fd];
    if (!f || f->ops != &dipc_fops || !f->priv) return NULL;
    return (struct dipc *)((struct vnode *)f->priv)->fs_data;
}

static struct dipc *dipc_from_file(struct file *f)
{
    if (!f || f->ops != &dipc_fops || !f->priv) return NULL;
    return (struct dipc *)((struct vnode *)f->priv)->fs_data;
}

static long dipc_recv_core(struct dipc *d, void *buf, u32 len, bool nonblock,
                           bool to_user)
{
    for (;;) {
        u64 iflags;

        spin_lock_irqsave(&dipc_lock, &iflags);
        struct dipc_hdr *h = (struct dipc_hdr *)d->ring;
        ring_check(h);
        u32 have = ring_count(h);
        if (have) {
            u32 n = have > len ? len : have;
            long rc = to_user ? ring_take(d, h, buf, n)
                              : ring_take_k(d, h, buf, n);
            spin_unlock_irqrestore(&dipc_lock, iflags);
            if (rc < 0) return rc;
            return (long)n;
        }
        if (nonblock) {
            spin_unlock_irqrestore(&dipc_lock, iflags);
            return LNXRM_EAGAIN;
        }
        spin_unlock_irqrestore(&dipc_lock, iflags);

        {
            u64 ready = current->signal_pending & ~current->sig_blocked;
            for (int s = 1; ready && s < _NSIG; s++) {
                if ((ready & (1ULL << s)) && !signal_ignored(current, s))
                    return LNXRM_EINTR;
            }
        }

        spin_lock_irqsave(&dipc_lock, &iflags);
        h = (struct dipc_hdr *)d->ring;
        ring_check(h);
        have = ring_count(h);
        if (have) {
            u32 n = have > len ? len : have;
            long rc = to_user ? ring_take(d, h, buf, n)
                              : ring_take_k(d, h, buf, n);
            spin_unlock_irqrestore(&dipc_lock, iflags);
            if (rc < 0) return rc;
            return (long)n;
        }
        current->wait_next = d->waiters;
        d->waiters = current;
        current->sleep_until = ~0ULL; /* no deadline: a producer or a signal */
        current->state = T_SLEEPING;
        runqueue_remove(current); /* safe no-op: current is not on a runq */
        spin_unlock_irqrestore(&dipc_lock, iflags);
        schedule();

        spin_lock_irqsave(&dipc_lock, &iflags);
        {
            struct task **p = &d->waiters;
            while (*p && *p != current) p = &(*p)->wait_next;
            if (*p == current) *p = current->wait_next;
            current->wait_next = NULL;
        }
        current->state = T_RUNNING;
        spin_unlock_irqrestore(&dipc_lock, iflags);
    }
}

static long dipc_f_read(struct file *f, void *buf, size_t n)
{
    struct dipc *d = dipc_from_file(f);
    if (!d) return LNXRM_EBADF;
    if (n == 0) return 0;
    if (n > LNXRM_DIPC_RECV_MAX) return LNXRM_EINVAL;
    return dipc_recv_core(d, buf, (u32)n, false, false);
}

static long dipc_f_write(struct file *f, const void *buf, size_t n)
{
    struct dipc *d = dipc_from_file(f);
    if (!d) return LNXRM_EBADF;
    if (n == 0 || n > LNXRM_DIPC_SEND_MAX) return LNXRM_EINVAL;
    if (!d->sink) return LNXRM_EINVAL;
    long rc = d->sink(buf, (u32)n);
    return rc < 0 ? rc : (long)n; /* POSIX write returns the byte count */
}

struct file *dipc_open_file(const char *name, long *err)
{
    char key[LNXRM_DIPC_NAME_MAX];
    int rc = dipc_norm(name, key);
    if (rc < 0) {
        if (err) *err = rc;
        return NULL;
    }

    u64 iflags;
    spin_lock_irqsave(&dipc_lock, &iflags);
    struct dipc *d = dipc_find(key);
    struct file *f = d ? d->file : NULL;
    if (f) __sync_fetch_and_add(&f->refcnt, 1);
    spin_unlock_irqrestore(&dipc_lock, iflags);
    if (!f && err) *err = LNXRM_ENOENT;
    return f;
}


long sys_dipc_open(const char *name, u64 flags)
{
    char key[LNXRM_DIPC_NAME_MAX];
    int rc = dipc_norm(name, key);
    if (rc < 0) return rc;
    if (flags != 0) return LNXRM_EINVAL;

    int slot = -1;
    for (int i = 0; i < NR_FDS; i++)
        if (!current->files->fds[i]) {
            slot = i;
            break;
        }
    if (slot < 0) return LNXRM_EMFILE;

    u64 iflags;
    spin_lock_irqsave(&dipc_lock, &iflags);
    struct dipc *d = dipc_find(key);
    if (!d) {
        spin_unlock_irqrestore(&dipc_lock, iflags);
        return LNXRM_ENOENT;
    }
    struct file *f = d->file;
    __sync_fetch_and_add(&f->refcnt, 1);
    spin_unlock_irqrestore(&dipc_lock, iflags);

    current->files->fds[slot] = f;
    return slot;
}

long sys_dipc_recv(int fd, void *ubuf, u64 len, u64 flags)
{
    if (len == 0 || len > LNXRM_DIPC_RECV_MAX) return LNXRM_EINVAL;
    if (flags & ~(u64)LNXRM_DIPC_NONBLOCK) return LNXRM_EINVAL;
    if (!ubuf) return LNXRM_EFAULT;

    struct dipc *d = dipc_from_fd(fd);
    if (!d) return LNXRM_EBADF;
    return dipc_recv_core(d, ubuf, (u32)len,
                          (flags & LNXRM_DIPC_NONBLOCK) != 0, true);
}

long sys_dipc_send(int fd, const void *ubuf, u64 len, u64 flags)
{
    if (flags != 0) return LNXRM_EINVAL;
    if (len == 0 || len > LNXRM_DIPC_SEND_MAX) return LNXRM_EINVAL;

    struct dipc *d = dipc_from_fd(fd);
    if (!d) return LNXRM_EBADF;
    if (!d->sink) return LNXRM_EINVAL;

    u8 buf[LNXRM_DIPC_SEND_MAX];
    if (copy_from_user(buf, ubuf, (size_t)len) < 0) return LNXRM_EFAULT;

    return d->sink(buf, (u32)len);
}

#ifdef CONFIG_KTEST
u32 dipc_live_objects(void)
{
    u64 iflags;
    spin_lock_irqsave(&dipc_lock, &iflags);
    u32 n = dipc_live;
    spin_unlock_irqrestore(&dipc_lock, iflags);
    return n;
}

u32 dipc_pending(const char *name)
{
    u64 iflags;
    spin_lock_irqsave(&dipc_lock, &iflags);
    struct dipc *d = dipc_find(name);
    u32 n = d ? ring_count((struct dipc_hdr *)d->ring) : 0;
    spin_unlock_irqrestore(&dipc_lock, iflags);
    return n;
}

u64 dipc_dropped(const char *name)
{
    u64 iflags;
    spin_lock_irqsave(&dipc_lock, &iflags);
    struct dipc *d = dipc_find(name);
    u64 n = d ? d->dropped : 0;
    spin_unlock_irqrestore(&dipc_lock, iflags);
    return n;
}
#endif
