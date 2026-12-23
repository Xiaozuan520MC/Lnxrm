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

#include <sys/pipe.h>
#include <sys/sched.h>
#include <console.h> /* memset/memcpy */
#include <mm/mm.h>   /* kmalloc / kfree */

/* ---- wait queue */

void pipe_wq_push(struct pipe_wq *q, struct task *t)
{
    t->wait_next = q->head;
    q->head = t;
}

bool pipe_wq_unlink(struct pipe_wq *q, struct task *t)
{
    struct task **p = &q->head;
    while (*p && *p != t) p = &(*p)->wait_next;
    if (!*p) return false; /* already detached by the waker: no-op, not an error */
    *p = t->wait_next;
    t->wait_next = NULL;
    return true;
}

struct task *pipe_wq_detach(struct pipe_wq *q)
{
    struct task *chain = q->head;
    q->head = NULL;
    return chain;
}

void pipe_wq_wake(struct task *chain)
{
    while (chain) {
        struct task *next = chain->wait_next;
        chain->wait_next = NULL;
        sched_wake_task(chain);
        chain = next;
    }
}

static bool pipe_interrupted(void)
{
    if (!current) return false;
    u64 ready = current->signal_pending & ~current->sig_blocked;
    for (int s = 1; ready && s < _NSIG; s++)
        if ((ready & (1ULL << s)) && !signal_ignored(current, s)) return true;
    return false;
}


static long pipe_read(struct file *f, void *buf, size_t n);
static long pipe_write(struct file *f, const void *buf, size_t n);
static int pipe_rd_close(struct file *f);
static int pipe_wr_close(struct file *f);

struct file_ops pipe_rd_fops = {
    .read = pipe_read,
    .write = NULL,
    .getdent = NULL,
    .close = pipe_rd_close,
};

struct file_ops pipe_wr_fops = {
    .read = NULL,
    .write = pipe_write,
    .getdent = NULL,
    .close = pipe_wr_close,
};

struct pipe *pipe_of(const struct file *f) { return f ? f->drv : NULL; }

struct pipe *pipe_new(void)
{
    struct pipe *p = kmalloc(sizeof(*p));
    if (!p) return NULL;
    memset(p, 0, sizeof(*p)); /* ring empty, both queues empty, lock free */
    p->lock = (spinlock_t)SPINLOCK_INIT;
    p->nreaders = 1;
    p->nwriters = 1;
    return p;
}

struct file *pipe_end_new(struct pipe *p, bool writer)
{
    struct file *f = kmalloc(sizeof(*f));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    f->ops = writer ? &pipe_wr_fops : &pipe_rd_fops;
    f->flags = writer ? O_WRONLY : O_RDONLY;
    f->refcnt = 1;
    f->drv = p; /* borrowed: the pair of ends owns p between them */
    return f;
}


static long pipe_read(struct file *f, void *buf, size_t n)
{
    struct pipe *p = pipe_of(f);
    if (!p) return LNXRM_EFAIL;
    if (!n) return 0; /* a zero-length read never waits, per POSIX */

    for (;;) {
        u64 flags;
        spin_lock_irqsave(&p->lock, &flags);

        if (p->used) {
            u32 take = p->used < n ? p->used : (u32)n;
            u32 head = p->rd;
            u32 first = PIPE_SZ - head < take ? PIPE_SZ - head : take;
            memcpy(buf, p->buf + head, first);
            if (take > first) memcpy((char *)buf + first, p->buf, take - first);
            p->rd = (p->rd + take) % PIPE_SZ;
            p->used -= take;

            struct task *wakees = pipe_wq_detach(&p->wwait);
            spin_unlock_irqrestore(&p->lock, flags);
            pipe_wq_wake(wakees);
            return (long)take;
        }

        if (p->nwriters == 0) {
            spin_unlock_irqrestore(&p->lock, flags);
            return 0;
        }
        if (pipe_interrupted()) {
            spin_unlock_irqrestore(&p->lock, flags);
            return LNXRM_EINTR;
        }
        if (!current) { /* no task context: nothing could ever wake us */
            spin_unlock_irqrestore(&p->lock, flags);
            return LNXRM_EFAIL;
        }

        pipe_wq_push(&p->rwait, current);
        current->sleep_until = ~0ULL;
        current->state = T_SLEEPING;
        runqueue_remove(current); /* off-queue invariant before sleep */
        spin_unlock_irqrestore(&p->lock, flags);
        schedule();

        spin_lock_irqsave(&p->lock, &flags);
        pipe_wq_unlink(&p->rwait, current);
        current->state = T_RUNNING;
        spin_unlock_irqrestore(&p->lock, flags);
    }
}


static long pipe_write(struct file *f, const void *buf, size_t n)
{
    struct pipe *p = pipe_of(f);
    if (!p) return LNXRM_EFAIL;
    if (!n) return 0;
    if (n > PIPE_SZ) n = PIPE_SZ;

    for (;;) {
        u64 flags;
        spin_lock_irqsave(&p->lock, &flags);

        if (p->nreaders == 0) {
            spin_unlock_irqrestore(&p->lock, flags);
            return LNXRM_EPIPE;
        }

        if (PIPE_SZ - p->used >= n) {
            u32 tail = p->wr;
            u32 first = PIPE_SZ - tail < n ? PIPE_SZ - tail : (u32)n;
            memcpy(p->buf + tail, buf, first);
            if (n > first) memcpy(p->buf, (const char *)buf + first, n - first);
            p->wr = (p->wr + n) % PIPE_SZ;
            p->used += n;

            struct task *wakees = pipe_wq_detach(&p->rwait);
            spin_unlock_irqrestore(&p->lock, flags);
            pipe_wq_wake(wakees);
            return (long)n;
        }

        if (pipe_interrupted()) {
            spin_unlock_irqrestore(&p->lock, flags);
            return LNXRM_EINTR;
        }
        if (!current) {
            spin_unlock_irqrestore(&p->lock, flags);
            return LNXRM_EFAIL;
        }

        pipe_wq_push(&p->wwait, current);
        current->sleep_until = ~0ULL;
        current->state = T_SLEEPING;
        runqueue_remove(current);
        spin_unlock_irqrestore(&p->lock, flags);
        schedule();

        spin_lock_irqsave(&p->lock, &flags);
        pipe_wq_unlink(&p->wwait, current);
        current->state = T_RUNNING;
        spin_unlock_irqrestore(&p->lock, flags);
    }
}


static int pipe_end_close(struct file *f, bool writer)
{
    struct pipe *p = pipe_of(f);
    if (!p) return 0;
    f->drv = NULL; /* this end can never be closed twice (refcnt gate) */

    u64 flags;
    spin_lock_irqsave(&p->lock, &flags);

    bool dead;
    struct task *wakees = NULL;
    if (writer) {
        if (p->nwriters) p->nwriters--;
        dead = (p->nreaders == 0 && p->nwriters == 0);
        if (p->nwriters == 0) wakees = pipe_wq_detach(&p->rwait);
    } else {
        if (p->nreaders) p->nreaders--;
        dead = (p->nreaders == 0 && p->nwriters == 0);
        if (p->nreaders == 0) wakees = pipe_wq_detach(&p->wwait);
    }

    spin_unlock_irqrestore(&p->lock, flags);
    pipe_wq_wake(wakees);
    if (dead) kfree(p);
    return 0;
}

static int pipe_rd_close(struct file *f) { return pipe_end_close(f, false); }
static int pipe_wr_close(struct file *f) { return pipe_end_close(f, true); }


long sys_pipe(int *ufds)
{
    if (!user_ptr_writable((u64)ufds, 2 * sizeof(int))) return LNXRM_EFAULT;

    int a = -1, b = -1;
    for (int i = 0; i < NR_FDS; i++) {
        if (current->files->fds[i]) continue;
        if (a < 0)
            a = i;
        else {
            b = i;
            break;
        }
    }
    if (b < 0) return LNXRM_EMFILE;

    struct pipe *p = pipe_new();
    if (!p) return LNXRM_ENOMEM;
    struct file *rd = pipe_end_new(p, false);
    struct file *wr = rd ? pipe_end_new(p, true) : NULL;
    if (!rd || !wr) {
        kfree(rd);
        kfree(wr);
        kfree(p);
        return LNXRM_ENOMEM;
    }

    current->files->fds[a] = rd;
    current->files->fds[b] = wr;
    int out[2] = {a, b};
    if (copy_to_user(ufds, out, sizeof(out)) < 0) {
        current->files->fds[a] = NULL;
        current->files->fds[b] = NULL;
        vfs_close_file(rd);
        vfs_close_file(wr);
        return LNXRM_EFAULT;
    }
    return 0;
}
