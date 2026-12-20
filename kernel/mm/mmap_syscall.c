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

/* brk/mmap/munmap/mprotect: the address-space syscalls.  Split out of
 * kernel/syscall.c so the mm implementation sits next to mm/ and only the
 * ABI shell stays in the dispatcher's file. */
#include <sys/vfs.h>
#include <sys/dev.h>
#include <sys/sched.h>
#include <sys/cred.h>
#include <sys/spinlock.h>
#include <mm/mm.h>
#include <mm/vma.h>
#include <console.h>
#include <uapi/lnxrm_abi.h>
#include <internal/syscall_internal.h>

static long sys_brk_locked(u64 newbrk);

/* brk changes the heap window and the account; two threads may call it at
 * once, so the whole read-modify-write runs under the mm lock (the same one
 * the #PF path takes when it charges a page). */
static long sys_brk(u64 newbrk)
{
    if (!current->mm) return LNXRM_ENOMEM;
    u64 fl;
    spin_lock_irqsave(&current->mm->lock, &fl);
    long r = sys_brk_locked(newbrk);
    spin_unlock_irqrestore(&current->mm->lock, fl);
    return r;
}

static long sys_brk_locked(u64 newbrk)
{
    if (!newbrk) return (long)current->mm->brk_cur;
    /* Ceiling = MMAP_LO, the bottom of the anonymous mmap window (types.h).
     * The stack floor (MMAP_TOP) is above MMAP_LO with the mmap window
     * between them, so heap, mmap and stack can never claim the same pages. */
    if ((u64)newbrk < (u64)current->mm->brk_base || newbrk > MMAP_LO)
        return LNXRM_ENOMEM;
    u64 old = ALIGN_UP((u64)current->mm->brk_cur, PAGE_SIZE);
    u64 tgt = ALIGN_UP(newbrk, PAGE_SIZE);
    /* what the process costs today, counted rather than assumed --
     * the same walk ps uses, so the quota and the report cannot be two
     * different numbers.  Taken once, before the space changes, it also
     * gives the exact post-brk total (delta known, rest unchanged). */
    u64 have = vmm_count_user_pages(current->mm->pml4);
    if (tgt > old) {
        /* refuse BEFORE taking a frame. A plain user may hold
         * CRED_USER_MEM_QUOTA_PAGES of address space in total -- image,
         * stack, restorer and heap -- and that ceiling is the only thing
         * standing between one process and a machine with no reclaim and
         * no OOM killer.  Shrinking is never refused (below). */
        u64 quota = cred_mem_quota(&current->cred);
        if (quota && have + (tgt - old) / PAGE_SIZE > quota) return LNXRM_ENOMEM;

        /* growth can run out of frames *or* out of the page tables
         * that reach `va`.  Either way brk_cur has not moved yet, so the
         * pages mapped so far would be invisible to a later shrink (which
         * only walks [brk_cur, old)) -- unmap them again before reporting
         * ENOMEM, or every failed attempt leaks the whole partial growth. */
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
                if (pa) pmm_free(pa);
            }
            return LNXRM_ENOMEM;
        }
        current->mm->mem_pages = have + (tgt - old) / PAGE_SIZE;
    } else {
        for (u64 va = tgt; va < old; va += PAGE_SIZE) {
            u64 pa = vmm_unmap_user(current->mm->pml4, va);
            if (pa) pmm_free(pa);
        }
        current->mm->mem_pages = have - (old - tgt) / PAGE_SIZE;
    }
    current->mm->brk_cur = (void *)newbrk;
    if (current->mm->mem_pages > current->mm->mem_peak) current->mm->mem_peak = current->mm->mem_pages;
    return (long)current->mm->brk_cur;
}

/* ---- mmap / munmap and file mappings ----
 *
 * mmap is the six-argument Linux shape: mmap(addr, len, prot, flags, fd,
 * offset).  The dispatcher's ABI is exactly that shape, so all six arrive
 * in rdi, rsi, rdx, r10, r8, r9 and h_mmap reads them straight out of the
 * frame -- no new register plumbing was needed.  `addr` must still be 0:
 * the kernel picks the address top-down in [MMAP_LO, MMAP_TOP) and
 * answering EINVAL for anything else is honest where honouring a hint it
 * would then ignore is not.  prot is the LNXRM_PROT_* mask; unknown bits
 * are masked off so a later flag stays forward-compatible instead of
 * breaking old callers.
 *
 * fd < 0 means "no file": an anonymous mapping, whose flags word is
 * normalised to MAP_PRIVATE (both names mean the same thing for a range
 * with no file behind it).  fd >= 0 must name a regular file opened for
 * reading, and a MAP_SHARED range that will be written must additionally
 * have been opened for writing -- otherwise the write-back at unmap would
 * be refused by the very descriptor it is writing through.
 *
 * Nothing is mapped here.  sys_mmap records one VMA (kernel/mm/vma.c) and the
 * first touch of each page goes through the #PF dispatch
 * (page_fault.c demand_page), which meters the frame against
 * cred_mem_quota() -- a file-backed page exactly like an anonymous one, so
 * mapping a 100 MiB file costs nothing until it is read and cannot be used
 * to sidestep the 64 MiB cap.  An untouched range therefore costs one
 * kmalloc node -- which is what lets the window be 64 GiB without
 * pretending to own 16 million frames it will never get. */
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

    /* MAP_FIXED makes addr a demand instead of a hint: it must be
     * page-aligned, inside the window, and free -- a range that covers an
     * existing VMA is refused rather than unmapped first (Linux tears the
     * old mapping down; nothing here maps over live memory on purpose, and
     * a loader that collides has a bug worth surfacing).  Without the flag
     * addr stays what it always was: a hint this kernel has never taken,
     * so a non-zero one is still EINVAL rather than a silently ignored
     * request. */
    int fixed = (flags & LNXRM_MAP_FIXED) != 0;
    if (fixed) {
        if (addr & (PAGE_SIZE - 1)) return LNXRM_EINVAL;
        if (addr < MMAP_LO || addr >= MMAP_TOP) return LNXRM_EINVAL;
        if (addr + size < addr || addr + size > MMAP_TOP) return LNXRM_EINVAL;
        if (vma_overlaps(current, addr, addr + size)) return LNXRM_EINVAL;
    } else if (addr != 0) {
        return LNXRM_EINVAL; /* kernel-chosen address only */
    }

    /* The file half, checked BEFORE an address is chosen: every reason to
     * say no is knowable from the descriptor alone, and a refusal must not
     * have cost a VMA node. */
    struct file *ff = NULL;
    struct dev *dmap = NULL;
    if (fd >= 0) {
        if (fd >= NR_FDS || !current->files->fds[fd]) return LNXRM_EBADF;
        ff = current->files->fds[fd];
        if (ff->is_dir) return LNXRM_EINVAL;
        /* A device descriptor carries the device itself (`drv`), not a
         * vnode copy -- see file_alloc().  Only a device whose ops table has
         * an mmap door can turn into device memory; every other fd is the
         * regular-file path below. */
        struct dev *d = (struct dev *)ff->drv;
        if (d && d->ops->mmap) {
            /* Device memory.  There is nothing to read into a frame and
             * nothing to write back: the pages ARE the device's, so only a
             * shared, non-executable mapping makes sense, and the
             * descriptor must be writable because writing the mapping is
             * the whole point.  The hook validates the range and claims the
             * device; the descriptor reference below keeps the open count
             * -- and with it the claim -- alive until the last VMA goes. */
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
            /* Every mapping READS its file -- that is what fills a page -- so
             * O_WRONLY is not enough, exactly as read() on it would fail. */
            if (mode != O_RDONLY && mode != O_RDWR) return LNXRM_EBADF;
            /* ...and a shared range with PROT_WRITE will be written back
             * through this same descriptor, so it must be open for writing. */
            if ((flags & LNXRM_MAP_SHARED) && (prot & LNXRM_PROT_WRITE) &&
                mode != O_RDWR)
                return LNXRM_EACCES;
        }
        __sync_fetch_and_add(&ff->refcnt, 1); /* owned by the VMA from here */
    }

    /* Top-down placement: scan every gap in [MMAP_LO, MMAP_TOP) and take
     * the HIGHEST one that fits (mmap habit: grow down from the top, so
     * regions cluster below the stack floor and the low heap stays
     * contiguous for brk).  Each gap is [prev end, next start); page
     * alignment of both bounds makes `gap_hi - size` page-aligned too.
     * MAP_FIXED skips the search entirely: the address was validated
     * above, so the only thing left to prove is that it is still free --
     * which vma_insert does not do for us, hence the check up front. */
    u64 start;
    if (fixed) {
        start = addr;
    } else {
        /* ASLR: the first mapping of a process starts at its randomized
         * ceiling, not at a fixed MMAP_TOP.  A task that never exec'd (the
         * idle, a fresh kernel-spawned task before its image) has 0 and
         * keeps the compile-time top. */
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

/* munmap(addr, len): drop [addr, ALIGN_UP(len)) from the VMA list and unmap
 * whatever pages happen to be present there.  POSIX-shaped: a range that
 * only PARTLY overlaps mapping is fine (the overlap is unmapped, the rest
 * of the VMA survives -- vma_erase cuts and splits), while a range that
 * intersects nothing answers EINVAL so a bad pointer is loud instead of a
 * silent no-op.  Shared (COW) frames survive their reference count: each
 * pmm_free here drops one owner, and the frame dies only with the last. */
static long sys_munmap(u64 addr, u64 len)
{
    if (addr & (PAGE_SIZE - 1)) return LNXRM_EINVAL;
    if (!len) return LNXRM_EINVAL;
    if (addr < MMAP_LO || addr >= MMAP_TOP) return LNXRM_EINVAL;

    u64 size = ALIGN_UP(len, PAGE_SIZE);
    if (size == 0 || addr + size < addr) return LNXRM_EINVAL; /* overflow */
    u64 end = addr + size > MMAP_TOP ? MMAP_TOP : addr + size;

    /* Shared pages in this range belong to the FILE, so they have to reach
     * it before the mapping -- and with it the VMA's file reference -- goes
     * away.  Runs first on purpose: if vma_erase() then answers EINVAL
     * (nothing intersects), no page was touched and no byte was written,
     * and if it answers ENOMEM the write-back that already happened was
     * merely early, never wrong (it only ever copies a page onto itself). */
    vma_writeback(current, current->mm->pml4, addr, end);

    /* Range first: if nothing intersects, no page may be unmapped either.
     * vma_erase also guarantees it changed nothing when the split node
     * could not be allocated (ENOMEM), so the page loop below only ever
     * runs against a range the list has already conceded. */
    int rc = vma_erase(current, addr, end);
    if (rc < 0) return rc;

    for (u64 va = addr; va < end; va += PAGE_SIZE) {
        /* Read the flags BEFORE the entry goes: a PG_DEV page is the device's
         * own frame (the framebuffer back surface), not one this address space
         * ever owned -- unmapping drops the PTE and nothing else.  Handing it
         * to pmm_free() is how the buddy ended up with frames the console was
         * still drawing into. */
        u64 pte = vmm_user_pte(current->mm->pml4, va);
        u64 pa = vmm_unmap_user(current->mm->pml4, va);
        if (!pa) continue;
        if (!(pte & PG_DEV)) pmm_free(pa);
        /* the frame may have been the last in its 2 MiB region: hand the
         * now-empty tables back too, or every mmap into a fresh region
         * permanently costs two frames (t_mmap's buddy-exact teardown
         * fails by exactly that on the first run). */
        vmm_reclaim_empty_tables(current->mm->pml4, va);
    }
    /* Re-count rather than decrement: the page tables are the authority
     * (same rule as exec/fork/brk), so an unmapped count can never drift
     * from what ps will later report.  munmap is not a hot path. */
    current->mm->mem_pages = vmm_count_user_pages(current->mm->pml4);
    /* Threads of this process may be running this mm on other CPUs; their
     * TLB entries for the range must be gone before the frames are reused. */
    tlb_shootdown_mm(current->mm, addr, end - addr);
    return 0;
}

/* ---- mprotect(addr, len, prot) (T-MPROTECT) ----
 *
 * Re-protect [addr, ALIGN_UP(len)) over ANY user range, mmap'd or not --
 * that reach is the point: flip a JIT region RW->RX, make .text writable
 * to patch it, seal a stack buffer.  Per page:
 *   - present            -> the PTE changes now (W and NX, below);
 *   - not present but claimed by a VMA -> only the VMA changes, and the
 *     demand pager will map the page with the new prot on first touch;
 *   - neither            -> ENOMEM (a hole: there is nothing to protect),
 *     reported before a single bit is touched.
 *
 * Granting W never allocates.  A frame another owner also holds is MARKED
 * PG_COW instead of copied -- the copy happens on the next write through
 * the existing COW fixer -- so the only allocation in this syscall is the
 * VMA split nodes, and vma_protect charges for those up front (ENOMEM
 * therefore always means "nothing changed").  Revoking W clears PG_COW
 * with it: a COW page left marked would be broken writable by the very
 * next write fault, silently undoing the revoke.
 *
 * Note the read side: x86 has no read-disable without PKU, so PROT_NONE
 * degrades to "no write, no execute" exactly as it does at mmap time. */
static long sys_mprotect(u64 addr, u64 len, u64 prot)
{
    if (addr & (PAGE_SIZE - 1)) return LNXRM_EINVAL;
    if (!len) return LNXRM_EINVAL;
    u64 size = ALIGN_UP(len, PAGE_SIZE);
    if (!size) return LNXRM_EINVAL; /* len near 2^64: ALIGN_UP wrapped */
    u64 end = addr + size;
    if (end < addr || !vmm_is_user_range(addr, end)) return LNXRM_EINVAL;
    prot &= 0x7; /* forward-compatible: unknown bits mean nothing today */

    /* Device memory is data the process writes into a surface it claimed;
     * it is never a code page, so asking for EXEC over one is refused
     * rather than silently mapped NX. */
    if (prot & LNXRM_PROT_EXEC) {
        for (u64 pg = addr; pg < end;) {
            struct vma *v = vma_find(current, pg);
            if (!v) { pg += PAGE_SIZE; continue; }
            if (v->dev) return LNXRM_EACCES;
            pg = v->end;
        }
    }

    /* Coverage first, changes second.  Walk in strides: a page inside a VMA
     * is covered whatever its state (untouched is fine -- the VMA will speak
     * for it), so jump to that VMA's end; a page outside one must be
     * present outright, or the range has a hole in it. */
    for (u64 pg = addr; pg < end;) {
        struct vma *v = vma_find(current, pg);
        if (v) {
            pg = v->end < end ? v->end : end;
            continue;
        }
        if (!vmm_user_pte(current->mm->pml4, pg)) return LNXRM_ENOMEM;
        pg += PAGE_SIZE;
    }

    /* VMAs first: vma_protect is all-or-nothing, and once it returns 0 the
     * PTE pass below cannot fail (it only rewrites leaves it just read). */
    int rc = vma_protect(current, addr, end, (u32)prot);
    if (rc < 0) return rc;

    bool want_w = (prot & LNXRM_PROT_WRITE) != 0;
    bool want_x = (prot & LNXRM_PROT_EXEC) != 0;
    for (u64 pg = addr; pg < end; pg += PAGE_SIZE) {
        u64 pte = vmm_user_pte(current->mm->pml4, pg);
        if (!pte) continue; /* untouched: the VMA already carries the new prot */
        u64 pa = pte & PTE_PA_MASK;
        u64 fresh = pte;

        if (want_x) fresh &= ~PG_NX;
        else fresh |= PG_NX;

        /* A MAP_SHARED file page is THE frame every mapping of that file
         * offset uses, so the reference count above is not a reason to hold
         * write back from it: pmm_refcount() > 1 here means "somebody else
         * maps this same file page", which is precisely the case where
         * making it copy-on-write would be wrong (this process would then
         * write a private copy that neither the other mapping nor the file
         * ever sees).  It gets W outright, and never PG_COW -- so nothing
         * later can mistake it for a page owed a private copy. */
        struct vma *v = vma_find(current, pg);
        bool shared = v && v->file && (v->flags & LNXRM_MAP_SHARED);

        if (want_w) {
            if (shared) {
                fresh = (fresh | PG_W) & ~PG_COW;
            } else if (fresh & PG_W) {
                /* W with another owner should be impossible -- fork clears
                 * it on both sides -- but if it ever appears, demote to COW
                 * rather than leave two spaces writing one frame. */
                if (!(fresh & PG_COW) && pmm_refcount(pa) > 1)
                    fresh = (fresh & ~PG_W) | PG_COW;
            } else if (!(fresh & PG_COW)) {
                /* Read-only today: give it W outright if this is the only
                 * owner, else mark PG_COW and let the write fault copy. */
                if (pmm_refcount(pa) > 1) fresh |= PG_COW;
                else fresh |= PG_W;
            }
            /* !W + PG_COW: already promised a private copy on write; the
             * VMA now says W too, so nothing here needs to change. */
        } else {
            fresh &= ~(PG_W | PG_COW); /* revoke: see the header comment */
        }

        if (fresh == pte) continue;
        if (vmm_user_pte_write(current->mm->pml4, pg, fresh) < 0)
            return LNXRM_EFAIL; /* leaf vanished under us: impossible alone */
    }
    /* Permission changes are visible to every CPU running this address
     * space, not just to the one that called mprotect. */
    tlb_shootdown_mm(current->mm, addr, end - addr);
    return 0;
}
long h_brk(struct intr_frame *f, u64 a3) { return sys_brk(f->rdi); }
/* mmap is the one row wider than a three-argument call: rdi, rsi and a3
 * (= rdx) are the first three exactly as every other call has them, and
 * flags/fd/offset ride in r10, r8 and r9 -- the last three registers of
 * the same Linux layout the entry stubs save.  Nothing new is plumbed --
 * the frame has always carried them. */
long h_mmap(struct intr_frame *f, u64 a3)
{
    return sys_mmap(f->rdi, f->rsi, a3, f->r10, (long)f->r8, f->r9);
}
long h_munmap(struct intr_frame *f, u64 a3) { return sys_munmap(f->rdi, f->rsi); }
long h_mprotect(struct intr_frame *f, u64 a3) { return sys_mprotect(f->rdi, f->rsi, a3); }
