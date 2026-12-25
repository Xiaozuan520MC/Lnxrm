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

#include <mm/rmap.h>
#include <mm/pagecache.h>
#include <mm/mm.h>
#include <sys/sched.h>
#include <sys/spinlock.h>
#include <console.h>

#define RMAP_MAX_HITS 8

static spinlock_t rmap_lock = SPINLOCK_INIT;

void rmap_add(u64 pa, struct vma *v)
{
    struct page *p = pmm_page(pa);
    if (!p || !v || !v->mm) return;

    __atomic_add_fetch(&p->mapcount, 1, __ATOMIC_RELAXED);
    if (v->file) {
        struct address_space *as = (struct address_space *)p->mapping;
        if (as && !v->as) pagecache_i_mmap_add(as, v);
        return;
    }

    u64 flags;
    spin_lock_irqsave(&rmap_lock, &flags);
    if (!v->anon_vma) {
        struct anon_vma *av = &v->mm->anon_vma;
        v->anon_vma = av;
        v->av_next = av->vmas;
        av->vmas = v;
        av->nr++;
    }
    spin_unlock_irqrestore(&rmap_lock, flags);
}

void rmap_detach(struct vma *v)
{
    if (!v) return;
    u64 flags;
    spin_lock_irqsave(&rmap_lock, &flags);
    if (v->anon_vma) {
        struct anon_vma *av = v->anon_vma;
        struct vma **pp = &av->vmas;
        while (*pp && *pp != v) pp = &(*pp)->av_next;
        if (*pp == v) *pp = v->av_next;
        if (av->nr) av->nr--;
        v->anon_vma = NULL;
        v->av_next = NULL;
    }
    spin_unlock_irqrestore(&rmap_lock, flags);
    pagecache_i_mmap_del(v);
}

int rmap_find_one(u64 pa, struct mm_struct **mm_out, u64 *va_out)
{
    struct page *p = pmm_page(pa);
    if (!p || !p->mapping) return 0; /* swapper-only: the caller knows it is anon */
    u64 index = p->index;
    int found = 0;
    u64 flags;
    spin_lock_irqsave(&rmap_lock, &flags);
    struct anon_vma *av = (struct anon_vma *)p->mapping;
    for (struct vma *v = av->vmas; v; v = v->av_next) {
        if (!v->mm) continue;
        u64 va = v->start + (index << 12);
        if (va < v->start || va >= v->end) continue;
        /* The mm must outlive the walk: take the reference while the vma is
         * still provably linked, under the same lock mm_put detaches in. */
        __sync_fetch_and_add(&v->mm->refcnt, 1);
        *mm_out = v->mm;
        *va_out = va;
        found = 1;
        break;
    }
    spin_unlock_irqrestore(&rmap_lock, flags);
    return found;
}

u32 rmap_unmap_page(u64 pa)
{
    struct page *p = pmm_page(pa);
    if (!p || !p->mapping) return 0;
    u64 index = p->index;

    struct hit {
        struct mm_struct *mm;
        u64 va;
    } hits[RMAP_MAX_HITS];
    u32 n = 0;

    if (p->flags & PG_anon) {
        u64 flags;
        spin_lock_irqsave(&rmap_lock, &flags);
        struct anon_vma *av = (struct anon_vma *)p->mapping;
        for (struct vma *v = av->vmas; v && n < RMAP_MAX_HITS; v = v->av_next) {
            if (!v->mm) continue;
            u64 va = v->start + (index << 12);
            if (va < v->start || va >= v->end) continue;
            __sync_fetch_and_add(&v->mm->refcnt, 1); /* pin the mm for the hit loop */
            hits[n].mm = v->mm;
            hits[n].va = va;
            n++;
        }
        spin_unlock_irqrestore(&rmap_lock, flags);
    } else {
        struct vma *snap[RMAP_MAX_HITS];
        u32 got = pagecache_i_mmap_collect((struct address_space *)p->mapping,
                                           snap, RMAP_MAX_HITS);
        for (u32 i = 0; i < got; i++) {
            struct vma *v = snap[i];
            if (!v->mm) continue;
            u64 byte = index << 12;
            if (byte < v->file_off) continue;
            u64 va = v->start + (byte - v->file_off);
            if (va < v->start || va >= v->end) continue;
            hits[n].mm = v->mm;
            hits[n].va = va;
            n++;
        }
    }

    u32 gone = 0;
    for (u32 i = 0; i < n; i++) {
        struct mm_struct *mm = hits[i].mm;
        if (!mm) continue;
        u64 ptf;
        spin_lock_irqsave(&mm->pt_lock, &ptf);
        u64 got = vmm_unmap_user(mm->pml4, hits[i].va);
        spin_unlock_irqrestore(&mm->pt_lock, ptf);
        if (got == pa) {
            tlb_shootdown_mm(mm, hits[i].va, PAGE_SIZE);
            pmm_free(pa);
            gone++;
        }
        mm_put(mm); /* the collection pinned it */
    }
    return gone;
}
