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
#include <sys/sched.h>
#include <sys/cred.h>
#include <sys/spinlock.h>
#include <mm/mm.h>
#include <mm/vma.h>
#include <mm/swapfile.h>
#include <console.h>
#include <uapi/lnxrm_abi.h>
#include <internal/syscall_internal.h>

static long sys_brk_locked(u64 newbrk);

static long sys_brk(u64 newbrk)
{
    if (!current->mm) return LNXRM_ENOMEM;
    /* mm->lock covers brk bookkeeping, pt_lock covers the table work inside:
     * kswapd's swap_out takes pt_lock, so the shrink/rollback loops must
     * hold it too.  Lock order mm->lock -> pt_lock, as everywhere. */
    u64 fl, pf;
    spin_lock_irqsave(&current->mm->lock, &fl);
    spin_lock_irqsave(&current->mm->pt_lock, &pf);
    long r = sys_brk_locked(newbrk);
    spin_unlock_irqrestore(&current->mm->pt_lock, pf);
    spin_unlock_irqrestore(&current->mm->lock, fl);
    return r;
}

static long sys_brk_locked(u64 newbrk)
{
    if (!newbrk) return (long)current->mm->brk_cur;
    if ((u64)newbrk < (u64)current->mm->brk_base || newbrk > MMAP_LO)
        return LNXRM_ENOMEM;
    u64 old = ALIGN_UP((u64)current->mm->brk_cur, PAGE_SIZE);
    u64 tgt = ALIGN_UP(newbrk, PAGE_SIZE);
    u64 have = vmm_count_user_pages(current->mm->pml4);
    if (tgt > old) {
        u64 quota = cred_mem_quota(&current->cred);
        if (quota && have + (tgt - old) / PAGE_SIZE > quota) return LNXRM_ENOMEM;

        u64 mapped = old;
        for (u64 va = old; va < tgt; va += PAGE_SIZE) {
            u64 pa = pmm_alloc();
            if (!pa) break;
            memset((void *)PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
            if (vmm_map_user(current->mm->pml4, va, pa, true, true, false) < 0) {
                pmm_free(pa);
                break;
            }
            mapped = va + PAGE_SIZE;
        }
        if (mapped != tgt) {
            for (u64 va = old; va < mapped; va += PAGE_SIZE) {
                u64 pa = vmm_unmap_user(current->mm->pml4, va);
                if (pa) {
                    struct page *mp = pmm_page(pa);
                    if (mp && (mp->flags & PG_anon)) lru_del(pa);
                    pmm_free(pa);
                }
            }
            return LNXRM_ENOMEM;
        }
        current->mm->mem_pages = have + (tgt - old) / PAGE_SIZE;
    } else {
        for (u64 va = tgt; va < old; va += PAGE_SIZE) {
            u64 pa = vmm_unmap_user(current->mm->pml4, va);
            if (pa) {
                struct page *mp = pmm_page(pa);
                if (mp && (mp->flags & PG_anon)) lru_del(pa);
                pmm_free(pa);
            }
        }
        current->mm->mem_pages = have - (old - tgt) / PAGE_SIZE;
    }
    current->mm->brk_cur = (void *)newbrk;
    if (current->mm->mem_pages > current->mm->mem_peak) current->mm->mem_peak = current->mm->mem_pages;
    return (long)current->mm->brk_cur;
}

/* ---- mmap / munmap and file mappings */
static long sys_mmap(u64 addr, u64 len, u64 prot, u64 flags, long fd, u64 offset)
{
    if (!len) return LNXRM_EINVAL;
    if (len > MMAP_TOP - MMAP_LO) return LNXRM_ENOMEM;

    if (flags & ~(u64)LNXRM_MAP_FLAGS) return LNXRM_EINVAL;
    if ((flags & LNXRM_MAP_SHARED) && (flags & LNXRM_MAP_PRIVATE))
        return LNXRM_EINVAL; /* pick one: they mean opposite things */
    if (!flags) flags = LNXRM_MAP_PRIVATE;  /* no opinion == private */
    if (offset & (PAGE_SIZE - 1)) return LNXRM_EINVAL;
    if (offset + len < offset) return LNXRM_EINVAL; /* offset + len wraps */
    if (fd < 0 && offset) return LNXRM_EINVAL;      /* nothing to be at an offset of */

    u64 size = ALIGN_UP(len, PAGE_SIZE);
    if (size > MMAP_TOP - MMAP_LO) return LNXRM_ENOMEM;

    int fixed = (flags & LNXRM_MAP_FIXED) != 0;
    if (fixed) {
        if (addr & (PAGE_SIZE - 1)) return LNXRM_EINVAL;
        if (addr < MMAP_LO || addr >= MMAP_TOP) return LNXRM_EINVAL;
        if (addr + size < addr || addr + size > MMAP_TOP) return LNXRM_EINVAL;
        if (vma_overlaps(current, addr, addr + size)) return LNXRM_EINVAL;
    } else if (addr != 0) {
        return LNXRM_EINVAL; /* kernel-chosen address only */
    }

    struct file *ff = NULL;
    struct dev *dmap = NULL;
    if (fd >= 0) {
        if (fd >= NR_FDS || !current->files->fds[fd]) return LNXRM_EBADF;
        ff = current->files->fds[fd];
        if (ff->is_dir) return LNXRM_EINVAL;
        struct dev *d = (struct dev *)ff->drv;
        if (d && d->ops->mmap) {
            if (!(flags & LNXRM_MAP_SHARED)) return LNXRM_EINVAL;
            if (prot & LNXRM_PROT_EXEC) return LNXRM_EINVAL;
            if ((ff->flags & (O_RDONLY | O_WRONLY | O_RDWR)) != O_RDWR)
                return LNXRM_EACCES;
            long r = d->ops->mmap(d, offset, size, (u32)flags);
            if (r < 0) return r;
            dmap = d;
        } else {
            struct vnode *vn = ff->priv;
            if (!vn || vn->type != V_REG) return LNXRM_EINVAL;
            int mode = ff->flags & (O_RDONLY | O_WRONLY | O_RDWR);
            if (mode != O_RDONLY && mode != O_RDWR) return LNXRM_EBADF;
            if ((flags & LNXRM_MAP_SHARED) && (prot & LNXRM_PROT_WRITE) &&
                mode != O_RDWR)
                return LNXRM_EACCES;
        }
        __sync_fetch_and_add(&ff->refcnt, 1); /* owned by the VMA from here */
    }

    u64 start;
    if (fixed) {
        start = addr;
    } else {
        u64 top = current->mm->mmap_top;
        if (!top || top > MMAP_TOP || top < MMAP_LO + size) top = MMAP_TOP;
        u64 best_hi = 0, prev_end = MMAP_LO;
        for (struct vma *v = current->mm->vmas; v; v = v->next) {
            u64 lo = prev_end > MMAP_LO ? prev_end : MMAP_LO;
            if (v->start > lo && v->start - lo >= size && v->start > best_hi)
                best_hi = v->start;
            prev_end = v->end;
        }
        {
            u64 lo = prev_end > MMAP_LO ? prev_end : MMAP_LO;
            if (top > lo && top - lo >= size && top > best_hi)
                best_hi = top;
        }
        if (!best_hi) {
            if (ff) vfs_close_file(ff); /* the mapping never happened */
            return LNXRM_ENOMEM;        /* no gap fits: address space full */
        }
        start = best_hi - size;
    }

    int rc = vma_insert(current, start, start + size, (u32)(prot & 0x7),
                        (u32)flags, offset, ff, dmap);
    if (rc < 0) {
        if (ff) vfs_close_file(ff); /* the insert never took the reference */
        return rc;
    }
    return (long)start;
}

static long sys_munmap(u64 addr, u64 len)
{
    if (addr & (PAGE_SIZE - 1)) return LNXRM_EINVAL;
    if (!len) return LNXRM_EINVAL;
    if (addr < MMAP_LO || addr >= MMAP_TOP) return LNXRM_EINVAL;

    u64 size = ALIGN_UP(len, PAGE_SIZE);
    if (size == 0 || addr + size < addr) return LNXRM_EINVAL; /* overflow */
    u64 end = addr + size > MMAP_TOP ? MMAP_TOP : addr + size;

    vma_writeback(current, current->mm->pml4, addr, end);

    int rc = vma_erase(current, addr, end);
    if (rc < 0) return rc;

    u64 ptf;
    spin_lock_irqsave(&current->mm->pt_lock, &ptf);
    for (u64 va = addr; va < end; va += PAGE_SIZE) {
        u64 raw = vmm_user_pte_raw(current->mm->pml4, va);
        if (swap_pte_is_entry(raw)) {
            swap_pte_release(raw);
            vmm_user_pte_store(current->mm->pml4, va, 0);
            continue;
        }
        u64 pte = vmm_user_pte(current->mm->pml4, va);
        u64 pa = vmm_unmap_user(current->mm->pml4, va);
        if (!pa) continue;
        if (!(pte & PG_DEV)) {
            struct page *mp = pmm_page(pa);
            if (mp && (mp->flags & PG_anon)) lru_del(pa); /* frame goes back to buddy */
            pmm_free(pa);
        }
        vmm_reclaim_empty_tables(current->mm->pml4, va);
    }
    current->mm->mem_pages = vmm_count_user_pages(current->mm->pml4);
    spin_unlock_irqrestore(&current->mm->pt_lock, ptf);
    tlb_shootdown_mm(current->mm, addr, end - addr);
    return 0;
}

/* ---- mprotect(addr, len, prot) (T-MPROTECT) */
static long sys_mprotect(u64 addr, u64 len, u64 prot)
{
    if (addr & (PAGE_SIZE - 1)) return LNXRM_EINVAL;
    if (!len) return LNXRM_EINVAL;
    u64 size = ALIGN_UP(len, PAGE_SIZE);
    if (!size) return LNXRM_EINVAL; /* len near 2^64: ALIGN_UP wrapped */
    u64 end = addr + size;
    if (end < addr || !vmm_is_user_range(addr, end)) return LNXRM_EINVAL;
    prot &= 0x7; /* forward-compatible: unknown bits mean nothing today */

    if (prot & LNXRM_PROT_EXEC) {
        for (u64 pg = addr; pg < end;) {
            struct vma *v = vma_find(current, pg);
            if (!v) { pg += PAGE_SIZE; continue; }
            if (v->dev) return LNXRM_EACCES;
            pg = v->end;
        }
    }

    for (u64 pg = addr; pg < end;) {
        struct vma *v = vma_find(current, pg);
        if (v) {
            pg = v->end < end ? v->end : end;
            continue;
        }
        if (!vmm_user_pte(current->mm->pml4, pg) &&
            !swap_pte_is_entry(vmm_user_pte_raw(current->mm->pml4, pg)))
            return LNXRM_ENOMEM; /* absent AND not evicted-to-swap */
        pg += PAGE_SIZE;
    }

    int rc = vma_protect(current, addr, end, (u32)prot);
    if (rc < 0) return rc;

    bool want_w = (prot & LNXRM_PROT_WRITE) != 0;
    bool want_x = (prot & LNXRM_PROT_EXEC) != 0;
    /* mm->lock -> pt_lock: the rewrite must exclude kswapd's swap_out (it
     * would otherwise resurrect a freed frame over a fresh swap entry), and
     * the shared-file test walks the vma list. */
    u64 ml, pf;
    spin_lock_irqsave(&current->mm->lock, &ml);
    spin_lock_irqsave(&current->mm->pt_lock, &pf);
    struct vma *vcur = current->mm->vmas;
    for (u64 pg = addr; pg < end; pg += PAGE_SIZE) {
        while (vcur && vcur->end <= pg) vcur = vcur->next;
        bool shared = vcur && vcur->start <= pg && vcur->file &&
                      (vcur->flags & LNXRM_MAP_SHARED) != 0;
        u64 pte = vmm_user_pte(current->mm->pml4, pg);
        if (!pte) continue; /* untouched: the VMA already carries the new prot */
        u64 pa = pte & PTE_PA_MASK;
        u64 fresh = pte;

        if (want_x) fresh &= ~PG_NX;
        else fresh |= PG_NX;

        if (want_w) {
            if (shared) {
                fresh = (fresh | PG_W) & ~PG_COW;
            } else if (fresh & PG_W) {
                if (!(fresh & PG_COW) && pmm_refcount(pa) > 1)
                    fresh = (fresh & ~PG_W) | PG_COW;
            } else if (!(fresh & PG_COW)) {
                if (pmm_refcount(pa) > 1) fresh |= PG_COW;
                else fresh |= PG_W;
            }
        } else {
            fresh &= ~(PG_W | PG_COW); /* revoke: see the header comment */
        }

        if (fresh != pte) vmm_user_pte_write(current->mm->pml4, pg, fresh);
    }
    spin_unlock_irqrestore(&current->mm->pt_lock, pf);
    spin_unlock_irqrestore(&current->mm->lock, ml);
    tlb_shootdown_mm(current->mm, addr, end - addr);
    return 0;
}
long h_brk(struct intr_frame *f, u64 a3) { return sys_brk(f->rdi); }
long h_mmap(struct intr_frame *f, u64 a3)
{
    return sys_mmap(f->rdi, f->rsi, a3, f->r10, (long)f->r8, f->r9);
}
long h_munmap(struct intr_frame *f, u64 a3) { return sys_munmap(f->rdi, f->rsi); }
long h_mprotect(struct intr_frame *f, u64 a3) { return sys_mprotect(f->rdi, f->rsi, a3); }
