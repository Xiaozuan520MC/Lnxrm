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

/* VMA list -- see include/mm/vma.h for the contract.
 * Sorted singly-linked list, kmalloc'd nodes, one list per task, and every
 * node that names a file owns exactly one reference on it. */
#include <mm/vma.h>
#include <mm/mm.h>
#include <sys/sched.h>
#include <sys/vfs.h>

/* Give a node that will start at `new_start` the file identity of `src`,
 * with the byte offset moved to follow its own start -- a VMA split in
 * half must not leave both halves claiming the same file bytes -- and take
 * the reference every file-carrying node owes.  `new_start` is always
 * >= src->start (splits only ever move a start forward), so the offset
 * arithmetic cannot wrap. */
static void vma_file_inherit(struct vma *dst, const struct vma *src, u64 new_start)
{
    dst->flags = src->flags;
    dst->file_off = src->file_off + (new_start - src->start);
    dst->file = src->file;
    dst->dev = src->dev; /* device memory: no reference, dev is static */
    if (dst->file) __sync_fetch_and_add(&dst->file->refcnt, 1);
}

/* The node is going away: hand back the reference it held.  NULL-safe, so
 * every teardown path can call it unconditionally. */
static void vma_file_drop(const struct vma *v)
{
    if (v->file) vfs_close_file(v->file);
}

/* ---- list access ----
 *
 * Every reader and writer takes the owning mm's lock: threads share one
 * address space, and the #PF demand pager walks the same list from interrupt
 * context -- hence irqsave.  Callers that need MULTIPLE list operations to be
 * atomic (mmap's check-then-insert) rely on each primitive doing its own
 * check under the same lock; see vma_insert. */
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
    /* list is sorted: stop once the next VMA starts at or past the end */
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
        /* The fault runs with the lock dropped (it allocates frames and may
         * read a file), so the file must outlive the snapshot. */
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

    u64 fl;
    spin_lock_irqsave(&t->mm->lock, &fl);
    /* The overlap gate lives here too, not only in sys_mmap: two threads can
     * pass the syscall-level check concurrently, and an overlapping insert
     * would make routing and munmap ambiguous.  The loser gets EINVAL and
     * its file reference back via the caller's failure path. */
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

/* Replace [vs,ve) with at most one node -- the TAIL of an existing VMA
 * left after a range erased its head, or the HEAD left after a tail erase.
 * `t` and `v` are fixed; on allocation failure the caller has not touched
 * anything yet (the caller checks the return before unmapping pages), so
 * a failed re-cut leaves the original VMA intact -- including its file
 * reference, which is only ever taken once the node exists. */
static int vma_recut(struct task *t, struct vma *v, u64 vs, u64 ve)
{
    struct vma *n = kmalloc(sizeof(*n));
    if (!n) return LNXRM_ENOMEM;
    n->start = vs;
    n->end = ve;
    n->prot = v->prot;
    vma_file_inherit(n, v, vs);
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
            /* whole VMA swallowed */
            *link = v->next;
            vma_file_drop(v);
            kfree(v);
            continue; /* `link` already points at the next node */
        }
        if (v->start >= start) {
            /* range cuts off the HEAD: [start, end) hits v->start .. < v->end.
             * The survivor starts at `end`, so its file offset moves with it
             * BEFORE the start is rewritten (it is measured from the old one). */
            v->file_off += end - v->start;
            v->start = end;
            rc = 0;
            goto out;
        }
        if (v->end <= end) {
            /* range cuts off the TAIL: v ends inside the range.  The
             * survivor keeps v's own start, so its offset does not move. */
            v->end = start;
            link = &v->next;
            continue;
        }
        /* range punches a hole through the middle: shrink v to the head
         * [v->start, start) and add the surviving tail [end, v->end) */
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

/* Re-protect [start, end): count the re-cuts first, allocate every node
 * they need, and only then write a single prot -- so ENOMEM leaves the list
 * byte-for-byte as it was (the same all-or-nothing rule as vma_erase's
 * split).  Per intersecting VMA the shapes are: fully covered (0 new
 * nodes), head taken (1), tail taken (1), punched through the middle (2).
 * A new node inherits the file identity with its own start, which is what
 * keeps a split range's byte offsets right and its file reference counted
 * once per node. */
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
            /* punched through: [v->start,start) old, [start,end) new,
             * [end,v->end) old -- two nodes out of the pre-charged pool,
             * which the count pass above guaranteed (same traversal). */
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
            /* range takes the HEAD: v becomes [v->start, end) with the new
             * prot (its own start, so its file offset stays put), the old
             * tail survives as [end, v->end) */
            struct vma *tail = pool; pool = pool->next;
            tail->start = end; tail->end = v->end; tail->prot = old;
            vma_file_inherit(tail, v, tail->start);
            tail->next = v->next;
            v->end = end;
            v->prot = prot;
            v->next = tail;
            link = &tail->next;
        } else {
            /* range takes the TAIL: v keeps [v->start, start) with the old
             * prot, the covered part becomes [start, v->end) */
            struct vma *part = pool; pool = pool->next;
            part->start = start; part->end = v->end; part->prot = prot;
            vma_file_inherit(part, v, part->start);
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

    /* dst is a brand-new address space (nobody else can see it yet), but the
     * SOURCE list is live: another thread may be mmap'ing.  Take src's lock
     * for the walk; dst needs none. */
    u64 fl = 0;
    bool locked = src->mm && src->mm != dst->mm;
    if (locked) spin_lock_irqsave(&src->mm->lock, &fl);

    struct vma **link = &dst->mm->vmas;
    for (const struct vma *s = src->mm->vmas; s; s = s->next) {
        /* Device memory is the mapping process's own: the child has not
         * claimed the device, so it must not inherit the window either. */
        if (s->dev) continue;
        struct vma *n = kmalloc(sizeof(*n));
        if (!n) {
            if (locked) spin_unlock_irqrestore(&src->mm->lock, fl);
            vma_free_all(dst);
            return LNXRM_ENOMEM;
        }
        *n = *s;
        n->next = NULL;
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

/* ---- MAP_SHARED write-back (kernel/mm/filepage.h has the frame side of this) -- */
u64 vma_writeback(struct task *t, u64 pml4, u64 lo, u64 hi)
{
    if (!t || !pml4 || lo >= hi) return 0;
    u64 npages = 0;

    for (struct vma *v = t->mm->vmas; v; v = v->next) {
        if (v->start >= hi) break;        /* sorted: nothing past the range */
        if (v->end <= lo) continue;       /* stops before the range */
        if (v->dev) continue;             /* device memory: nothing to write back */
        if (!v->file || !(v->flags & LNXRM_MAP_SHARED)) continue;

        u64 from = v->start > lo ? v->start : lo;
        u64 to = v->end < hi ? v->end : hi;
        /* The file may not reach the end of the range: a mapping is
         * rounded up to whole pages, so its last page is usually PARTIAL,
         * and writing the whole frame would grow the file by up to 4095
         * bytes of zeros nobody ever asked for.  The size is read fresh
         * from the filesystem -- vfs_file_size()'s open-time snapshot would
         * still say 0 for a file this process created and wrote, and every
         * page of it would then be skipped as "past the end". */
        u64 fsz = vfs_file_size_now(v->file);

        for (u64 va = from; va < to; va += PAGE_SIZE) {
            u64 pte = vmm_user_pte(pml4, va);
            if (!pte || !(pte & PG_P)) continue; /* never faulted in */
            if (!(pte & PG_D)) continue;         /* read, never written: no I/O */

            u64 off = v->file_off + (va - v->start);
            if (off >= fsz) continue;            /* the file ends before this page */
            size_t n = PAGE_SIZE;
            if (off + n > fsz) n = (size_t)(fsz - off);

            u64 pa = pte & PTE_PA_MASK;
            long r = vfs_pwrite(v->file, (const void *)PHYS_TO_VIRT(pa), n, off);
            if (r != (long)n) continue; /* short or failed: PG_D stays set for the next attempt */

            /* Clear the dirty bit only now: the bytes are on their way, and
             * a page left dirty by a failed write must be retried rather
             * than be believed clean at the next exit. */
            vmm_user_pte_write(pml4, va, pte & ~PG_D);
            npages++;
        }
    }
    return npages;
}

/* ---- fork: keep MAP_SHARED frames shared (see vma.h) ---- */
void vma_fork_shared(struct task *t, u64 parent_pml4, u64 child_pml4)
{
    if (!t || !parent_pml4 || !child_pml4) return;

    for (struct vma *v = t->mm->vmas; v; v = v->next) {
        if (v->dev) continue; /* not COW'd, so nothing to undo */
        if (!v->file || !(v->flags & LNXRM_MAP_SHARED)) continue;
        for (u64 va = v->start; va < v->end; va += PAGE_SIZE) {
            /* Only pages that exist can have been converted: an untouched
             * page faults in later through the demand pager, which asks the
             * filepage cache for THE frame and never sees a COW mark. */
            u64 cp = vmm_user_pte(child_pml4, va);
            if (!cp || !(cp & PG_P) || !(cp & PG_COW)) continue;
            u64 pp = vmm_user_pte(parent_pml4, va);
            /* Restore each side from its OWN PTE so NX, dirty and any other
             * flag ride along untouched; only W comes back and COW goes. */
            if (pp & PG_P)
                vmm_user_pte_write(parent_pml4, va, (pp | PG_W) & ~PG_COW);
            vmm_user_pte_write(child_pml4, va, (cp | PG_W) & ~PG_COW);
            /* No pmm_ref here: dup_user_aspace() already took the child's
             * reference to this very frame before it converted it. */
        }
    }
}
