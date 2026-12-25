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

#include <mm/vma.h>
#include <mm/rmap.h>
#include <mm/mm.h>
#include <sys/sched.h>
#include <sys/vfs.h>

static void vma_file_inherit(struct vma *dst, const struct vma *src, u64 new_start)
{
    dst->flags = src->flags;
    dst->file_off = src->file_off + (new_start - src->start);
    dst->file = src->file;
    dst->dev = src->dev; /* device memory: no reference, dev is static */
    if (dst->file) __sync_fetch_and_add(&dst->file->refcnt, 1);
}

static void vma_file_drop(const struct vma *v)
{
    if (v->file) vfs_close_file(v->file);
}

/* ---- list access */
static struct vma *find_locked(struct mm_struct *mm, u64 va)
{
    for (struct vma *v = mm->vmas; v && v->start <= va; v = v->next)
        if (va < v->end) return v;
    return NULL;
}

struct vma *vma_find(const struct task *t, u64 va)
{
    if (!t || !t->mm) return NULL;
    u64 fl;
    spin_lock_irqsave(&t->mm->lock, &fl);
    struct vma *v = find_locked(t->mm, va);
    spin_unlock_irqrestore(&t->mm->lock, fl);
    return v;
}

bool vma_overlaps(const struct task *t, u64 start, u64 end)
{
    if (!t || !t->mm || start >= end) return false;
    u64 fl;
    spin_lock_irqsave(&t->mm->lock, &fl);
    bool hit = false;
    for (struct vma *v = t->mm->vmas; v && v->start < end; v = v->next)
        if (v->end > start) {
            hit = true;
            break;
        }
    spin_unlock_irqrestore(&t->mm->lock, fl);
    return hit;
}

bool vma_snapshot(struct task *t, u64 va, struct vma *out)
{
    if (!t || !t->mm) return false;
    u64 fl;
    spin_lock_irqsave(&t->mm->lock, &fl);
    struct vma *v = find_locked(t->mm, va);
    bool found = v != NULL;
    if (found) {
        *out = *v;
        out->next = NULL;
        if (out->file) __sync_fetch_and_add(&out->file->refcnt, 1);
    }
    spin_unlock_irqrestore(&t->mm->lock, fl);
    return found;
}

int vma_insert(struct task *t, u64 start, u64 end, u32 prot, u32 flags,
               u64 file_off, struct file *file, struct dev *dev)
{
    if (!t || !t->mm || start >= end) return LNXRM_EINVAL;
    struct vma *v = kmalloc(sizeof(*v));
    if (!v) return LNXRM_ENOMEM;
    v->start = start;
    v->end = end;
    v->prot = prot;
    v->flags = flags;
    v->file_off = file_off;
    v->file = file; /* takes over the caller's reference (see vma.h) */
    v->dev = dev;
    v->mm = t->mm;
    v->anon_vma = NULL;
    v->av_next = NULL;
    v->as = NULL;
    v->as_next = NULL;

    u64 fl;
    spin_lock_irqsave(&t->mm->lock, &fl);
    for (struct vma *o = t->mm->vmas; o && o->start < end; o = o->next) {
        if (o->end > start) {
            spin_unlock_irqrestore(&t->mm->lock, fl);
            kfree(v);
            return LNXRM_EINVAL;
        }
    }
    struct vma **link = &t->mm->vmas;
    while (*link && (*link)->start < start) link = &(*link)->next;
    v->next = *link;
    *link = v;
    spin_unlock_irqrestore(&t->mm->lock, fl);
    return 0;
}

static int vma_recut(struct task *t, struct vma *v, u64 vs, u64 ve)
{
    struct vma *n = kmalloc(sizeof(*n));
    if (!n) return LNXRM_ENOMEM;
    n->start = vs;
    n->end = ve;
    n->prot = v->prot;
    vma_file_inherit(n, v, vs);
    n->mm = v->mm;
    n->anon_vma = NULL;
    n->av_next = NULL;
    n->as = NULL;
    n->as_next = NULL;
    n->next = v->next;
    v->next = n;
    return 0;
}

int vma_erase(struct task *t, u64 start, u64 end)
{
    if (!t || !t->mm || start >= end) return LNXRM_EINVAL;
    u64 fl;
    spin_lock_irqsave(&t->mm->lock, &fl);
    bool hit = false;
    struct vma **link = &t->mm->vmas;

    int rc = LNXRM_EINVAL;
    while (*link) {
        struct vma *v = *link;
        if (v->start >= end) break;        /* sorted: nothing past here intersects */
        if (v->end <= start) { link = &v->next; continue; }
        hit = true;

        if (v->start >= start && v->end <= end) {
            *link = v->next;
            rmap_detach(v); /* leave the reverse map before the node goes */
            vma_file_drop(v);
            kfree(v);
            continue; /* `link` already points at the next node */
        }
        if (v->start >= start) {
            v->file_off += end - v->start;
            v->start = end;
            rc = 0;
            goto out;
        }
        if (v->end <= end) {
            v->end = start;
            link = &v->next;
            continue;
        }
        u64 tail_lo = end, tail_hi = v->end;
        v->end = start;
        rc = vma_recut(t, v, tail_lo, tail_hi) < 0 ? LNXRM_ENOMEM : 0;
        goto out;
    }
    rc = hit ? 0 : LNXRM_EINVAL;
out:
    spin_unlock_irqrestore(&t->mm->lock, fl);
    return rc;
}

static int vma_protect_locked(struct task *t, u64 start, u64 end, u32 prot);

int vma_protect(struct task *t, u64 start, u64 end, u32 prot)
{
    if (!t || !t->mm || start >= end) return LNXRM_EINVAL;
    u64 fl;
    spin_lock_irqsave(&t->mm->lock, &fl);
    int rc = vma_protect_locked(t, start, end, prot);
    spin_unlock_irqrestore(&t->mm->lock, fl);
    return rc;
}

static int vma_protect_locked(struct task *t, u64 start, u64 end, u32 prot)
{
    if (!t || start >= end) return LNXRM_EINVAL;

    int need = 0;
    for (const struct vma *v = t->mm->vmas; v && v->start < end; v = v->next) {
        if (v->end <= start) continue;                 /* stops before the range */
        if (v->start >= start && v->end <= end) continue; /* whole: re-prot in place */
        if (v->start < start && v->end > end) { need += 2; continue; } /* hole */
        need += 1;                                      /* head or tail */
    }

    struct vma *pool = NULL;
    while (need-- > 0) {
        struct vma *n = kmalloc(sizeof(*n));
        if (!n) {
            while (pool) { struct vma *x = pool->next; kfree(pool); pool = x; }
            return LNXRM_ENOMEM;
        }
        n->next = pool;
        pool = n;
    }

    struct vma **link = &t->mm->vmas;
    while (*link) {
        struct vma *v = *link;
        if (v->start >= end) break;                    /* sorted: past the range */
        if (v->end <= start) { link = &v->next; continue; }
        u32 old = v->prot;

        if (v->start >= start && v->end <= end) {
            v->prot = prot;
            link = &v->next;
        } else if (v->start < start && v->end > end) {
            struct vma *mid = pool; pool = pool->next;
            struct vma *tail = pool; pool = pool->next;
            mid->start = start; mid->end = end; mid->prot = prot;
            tail->start = end; tail->end = v->end; tail->prot = old;
            vma_file_inherit(mid, v, mid->start);
            vma_file_inherit(tail, v, tail->start);
            tail->next = v->next;
            mid->next = tail;
            v->end = start;
            v->next = mid;
            link = &tail->next;
        } else if (v->start >= start) {
            struct vma *tail = pool; pool = pool->next;
            tail->start = end; tail->end = v->end; tail->prot = old;
            vma_file_inherit(tail, v, tail->start);
            tail->next = v->next;
            v->end = end;
            v->prot = prot;
            v->next = tail;
            link = &tail->next;
        } else {
            struct vma *part = pool; pool = pool->next;
            part->start = start; part->end = v->end; part->prot = prot;
            vma_file_inherit(part, v, part->start);
            part->mm = v->mm;
            part->anon_vma = NULL;
            part->av_next = NULL;
            part->as = NULL;
            part->as_next = NULL;
            part->next = v->next;
            v->end = start;
            v->next = part;
            link = &part->next;
        }
    }
    return 0;
}

int vma_dup(const struct task *src, struct task *dst)
{
    dst->mm->vmas = NULL;
    if (!src) return 0;

    u64 fl = 0;
    bool locked = src->mm && src->mm != dst->mm;
    if (locked) spin_lock_irqsave(&src->mm->lock, &fl);

    struct vma **link = &dst->mm->vmas;
    for (const struct vma *s = src->mm->vmas; s; s = s->next) {
        if (s->dev) continue;
        struct vma *n = kmalloc(sizeof(*n));
        if (!n) {
            if (locked) spin_unlock_irqrestore(&src->mm->lock, fl);
            vma_free_all(dst);
            return LNXRM_ENOMEM;
        }
        *n = *s;
        n->next = NULL;
        n->mm = dst->mm;
        n->anon_vma = NULL;
        n->av_next = NULL;
        n->as = NULL;
        n->as_next = NULL;
        if (n->file) __sync_fetch_and_add(&n->file->refcnt, 1);
        *link = n;
        link = &n->next;
    }
    if (locked) spin_unlock_irqrestore(&src->mm->lock, fl);
    return 0;
}

void vma_free_list(struct vma *v)
{
    while (v) {
        struct vma *n = v->next;
        rmap_detach(v);
        vma_file_drop(v);
        kfree(v);
        v = n;
    }
}

void vma_free_all(struct task *t)
{
    if (!t || !t->mm) return;
    struct vma *v = t->mm->vmas;
    t->mm->vmas = NULL;
    vma_free_list(v);
}

void vma_rmap_add(struct mm_struct *mm, u64 va, u64 pa)
{
    if (!mm) return;
    u64 fl;
    spin_lock_irqsave(&mm->lock, &fl);
    struct vma *v = find_locked(mm, va);
    if (v) rmap_add(pa, v);
    spin_unlock_irqrestore(&mm->lock, fl);
}

u64 vma_writeback(struct task *t, u64 pml4, u64 lo, u64 hi)
{
    if (!t || !t->mm || !pml4 || lo >= hi) return 0;
    u64 npages = 0;

    for (struct vma *v = t->mm->vmas; v; v = v->next) {
        if (v->start >= hi) break;        /* sorted: nothing past the range */
        if (v->end <= lo) continue;       /* stops before the range */
        if (v->dev) continue;             /* device memory: nothing to write back */
        if (!v->file || !(v->flags & LNXRM_MAP_SHARED)) continue;

        u64 from = v->start > lo ? v->start : lo;
        u64 to = v->end < hi ? v->end : hi;
        u64 fsz = vfs_file_size_now(v->file);

        for (u64 va = from; va < to; va += PAGE_SIZE) {
            /* Per-page critical sections only: the I/O itself runs unlocked
             * (ext2 takes sleepable mutexes, which must never nest under a
             * spinlock), with the frame pinned so kswapd cannot free it. */
            u64 fl;
            spin_lock_irqsave(&t->mm->pt_lock, &fl);
            u64 pte = vmm_user_pte(pml4, va);
            if (!pte || !(pte & PG_P) || !(pte & PG_D)) {
                spin_unlock_irqrestore(&t->mm->pt_lock, fl);
                continue; /* never faulted in, or read, never written */
            }
            u64 pa = pte & PTE_PA_MASK;
            pmm_ref(pa);
            spin_unlock_irqrestore(&t->mm->pt_lock, fl);

            u64 off = v->file_off + (va - v->start);
            if (off >= fsz) {              /* the file ends before this page */
                pmm_free(pa);
                continue;
            }
            size_t n = PAGE_SIZE;
            if (off + n > fsz) n = (size_t)(fsz - off);

            long r = vfs_pwrite(v->file, (const void *)PHYS_TO_VIRT(pa), n, off);
            if (r == (long)n) {
                npages++;
                /* Clear PG_D only if the very same page is still mapped: a
                 * concurrent swap-out (entry) or COW break (new frame) must
                 * not be undone over a fresh PTE. */
                spin_lock_irqsave(&t->mm->pt_lock, &fl);
                u64 now = vmm_user_pte_raw(pml4, va);
                if ((now & PG_P) && (now & PTE_PA_MASK) == pa && (now & PG_D))
                    vmm_user_pte_write(pml4, va, now & ~PG_D);
                spin_unlock_irqrestore(&t->mm->pt_lock, fl);
            }
            pmm_free(pa); /* drop the pin */
        }
    }
    return npages;
}

void vma_fork_shared(struct task *t, u64 parent_pml4, u64 child_pml4)
{
    if (!t || !t->mm || !parent_pml4 || !child_pml4) return;

    /* pt_lock excludes kswapd's swap_out on the parent tables: clearing COW
     * over a fresh swap entry would resurrect a freed frame. */
    u64 fl;
    spin_lock_irqsave(&t->mm->pt_lock, &fl);
    for (struct vma *v = t->mm->vmas; v; v = v->next) {
        if (v->dev) continue; /* not COW'd, so nothing to undo */
        if (!v->file || !(v->flags & LNXRM_MAP_SHARED)) continue;
        for (u64 va = v->start; va < v->end; va += PAGE_SIZE) {
            u64 cp = vmm_user_pte(child_pml4, va);
            if (!cp || !(cp & PG_P) || !(cp & PG_COW)) continue;
            u64 pp = vmm_user_pte(parent_pml4, va);
            if (pp & PG_P)
                vmm_user_pte_write(parent_pml4, va, (pp | PG_W) & ~PG_COW);
            vmm_user_pte_write(child_pml4, va, (cp | PG_W) & ~PG_COW);
        }
    }
    spin_unlock_irqrestore(&t->mm->pt_lock, fl);
}
