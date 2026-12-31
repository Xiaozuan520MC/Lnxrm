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

#include <sys/sched.h>
#include <mm/mm.h>
#include <mm/vma.h>
#include <mm/filepage.h>
#include <mm/pagecache.h>
#include <mm/pagefault.h>
#include <mm/swapfile.h>
#include <sys/vfs.h>
#include <sys/dev.h>
#include <console.h>

#define USTACK_MAX_GROW 0x80000ULL /* 512 KiB */

#define STACK_GROW_WINDOW 0x10000ULL /* 64 KiB */

LNXRM_STATIC_ASSERT(USER_STACK_TOP - MMAP_TOP == USTACK_MAX_GROW + STACK_GROW_WINDOW,
                    "STACK_GUARD must equal STACK_GROW_WINDOW: the mmap window "
                    "stops one guard below the stack floor");

LNXRM_STATIC_ASSERT(MMAP_LO >= USER_BASE,
                    "mmap window must lie inside [USER_BASE, MMAP_TOP)");
LNXRM_STATIC_ASSERT(MMAP_TOP <= USER_STACK_TOP - USTACK_MAX_GROW,
                    "mmap window must stop at or below the stack growth floor");

static bool stack_grow(struct intr_frame *f, u64 cr2)
{
    if (f->err & 1) return false;

    if (f->err & 0x10) return false;

    struct task *t = current;
    if (!t || t->ustack_lo == 0) return false; /* no tracked stack (idle/kernel) */

    if (cr2 < USER_BASE || cr2 >= USER_MAX_VMA) return false;

    u64 page = cr2 & ~4095ULL;
    if (page >= USER_STACK_TOP) return false;          /* not below the stack top */
    if (page < USER_STACK_TOP - USTACK_MAX_GROW) return false; /* too far: overflow/wild */
    if (page >= t->ustack_lo) return false;            /* already mapped (shouldn't fault) */

    u64 rsp = f->ussp;
    if ((f->cs & 3) == 3 && rsp >= USER_BASE && rsp < USER_MAX_VMA &&
        cr2 + STACK_GROW_WINDOW < rsp)
        return false;

    u64 npages = (t->ustack_lo - page) / PAGE_SIZE;

    u64 quota = cred_mem_quota(&t->cred);
    if (quota && t->mm->mem_pages + npages > quota) return false;

    u64 va = t->ustack_lo;
    while (va > page) {
        va -= PAGE_SIZE;
        u64 pa = pmm_alloc();
        if (!pa && mm_reclaim()) pa = pmm_alloc();
        if (!pa) {
            oom_kill_largest();
            return false;
        }
        memset((void *)PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
        if (vmm_map_user(t->mm->pml4, va, pa, true, true, false) < 0) {
            pmm_free(pa);
            return false;
        }
        t->ustack_lo = va;
        t->mm->mem_pages++;
    }
    if (t->mm->mem_pages > t->mm->mem_peak) t->mm->mem_peak = t->mm->mem_pages;
    return true;
}

/* ---- fixer: demand paging for mmap'd ranges */
static bool demand_page(struct intr_frame *f, u64 cr2)
{
    if (f->err & 1) return false; /* present fault: not a missing page */
    struct task *t = current;
    if (!t) return false;
    if (cr2 < USER_BASE || cr2 >= USER_MAX_VMA) return false;

    u64 page = cr2 & ~4095ULL;

    if (page >= MMAP_TOP && page < USER_STACK_TOP - USTACK_MAX_GROW) return false;

    struct vma snap;
    if (!vma_snapshot(t, page, &snap)) return false; /* no mmap claims it */
    struct vma *v = &snap;
    bool ok = false;

    if ((f->err & 2) && !(v->prot & LNXRM_PROT_WRITE)) goto out;
    if ((f->err & 0x10) && !(v->prot & LNXRM_PROT_EXEC)) goto out;

    if (vmm_user_pte(t->mm->pml4, page)) goto out; /* fast pre-check */

    u64 quota = cred_mem_quota(&t->cred);
    if (quota && t->mm->mem_pages + 1 > quota) goto out;

    u64 pa;
    bool dev_map = false;
    if (v->dev) {
        pa = v->dev->ops->mmap_pa(v->dev, v->file_off + (page - v->start));
        if (!pa) goto out;
        dev_map = true;
    } else if (v->file) {
        u64 off = v->file_off + (page - v->start);
        if (v->flags & LNXRM_MAP_SHARED) {
            pa = filepage_get(v->file, off);
            if (!pa && mm_reclaim()) pa = filepage_get(v->file, off);
            if (!pa) {
                if (!pmm_free_bytes()) oom_kill_largest();
                goto out;
            }
        } else {
            pa = filepage_get(v->file, off);
            if (!pa && mm_reclaim()) pa = filepage_get(v->file, off);
            if (!pa) {
                if (!pmm_free_bytes()) oom_kill_largest();
                goto out;
            }
        }
    } else {
        pa = pmm_alloc();
        if (!pa && mm_reclaim()) pa = pmm_alloc();
        if (!pa) {
            oom_kill_largest();
            goto out;
        }
        memset((void *)PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
    }
    bool want_w = (v->prot & LNXRM_PROT_WRITE) != 0;
    bool private_file = v->file && !(v->flags & LNXRM_MAP_SHARED);
    bool cow = private_file && want_w;
    bool write_map = dev_map ? want_w : (want_w && !private_file);

    /* Install under pt_lock: another CPU of a shared mm can fault the same
     * page, and kswapd's swap_out takes this lock for its PTE store. */
    u64 fl;
    spin_lock_irqsave(&t->mm->pt_lock, &fl);
    if (vmm_user_pte(t->mm->pml4, page)) { /* raced: someone else installed it */
        spin_unlock_irqrestore(&t->mm->pt_lock, fl);
        if (!v->dev && !v->file) pmm_free(pa); /* only the anon frame is ours */
        ok = true;
        goto out;
    }
    if (vmm_map_user(t->mm->pml4, page, pa, write_map, true,
                     (v->prot & LNXRM_PROT_EXEC) != 0) < 0) {
        spin_unlock_irqrestore(&t->mm->pt_lock, fl);
        if (!v->dev && !v->file) pmm_free(pa);
        goto out;
    }
    if (dev_map) {
        u64 pte = vmm_user_pte(t->mm->pml4, page);
        ok = vmm_user_pte_write(t->mm->pml4, page, pte | PG_DEV) == 0;
        spin_unlock_irqrestore(&t->mm->pt_lock, fl);
        goto out;
    }
    if (cow) {
        u64 pte = vmm_user_pte(t->mm->pml4, page);
        if (pte && vmm_user_pte_write(t->mm->pml4, page,
                                      (pte & ~(u64)PG_W) | PG_COW) < 0) {
            spin_unlock_irqrestore(&t->mm->pt_lock, fl);
            pmm_free(pa);
            goto out;
        }
    }
    spin_unlock_irqrestore(&t->mm->pt_lock, fl);
    t->mm->mem_pages++;
    if (t->mm->mem_pages > t->mm->mem_peak) t->mm->mem_peak = t->mm->mem_pages;
    if (v->file) {
        t->mm->maj_flt++;
        if ((v->flags & LNXRM_MAP_SHARED) && want_w) pagecache_mark_dirty(pa);
    } else {
        t->mm->min_flt++;
        struct page *mp = pmm_page(pa);
        if (mp) {
            mp->mapping = &t->mm->anon_vma;
            mp->index = (page - v->start) >> 12;
        }
        lru_add(pa, true);
    }
    vma_rmap_add(t->mm, page, pa);
    ok = true;
out:
    if (snap.file) vfs_close_file(snap.file);
    return ok;
}

/* ---- fixer: copy-on-write */
bool page_cow_break(struct task *t, u64 page)
{
    if (!t || !t->mm) return false;
    u64 lockf;
    spin_lock_irqsave(&t->mm->pt_lock, &lockf);
    u64 pte = vmm_user_pte_raw(t->mm->pml4, page);
    if (!(pte & PG_P)) {
        bool entry = swap_pte_is_entry(pte);
        spin_unlock_irqrestore(&t->mm->pt_lock, lockf);
        /* kswapd can store a swap entry between the fault and this lock;
         * bring the page back instead of failing the fix. */
        if (!entry) return false;
        int r = swap_in_page(t, page, true);
        if (r < 0) r = swap_in_page(t, page, true); /* oom kill freed frames */
        return r > 0;
    }
    if (!(pte & PG_COW)) {
        /* Already writable: the fault hit a stale TLB entry (possible under
         * PCID).  Drain it locally so the retried store succeeds. */
        vmm_user_pte_write(t->mm->pml4, page, pte);
        extern void vmm_switch_to_pcid(u64 root, u16 pcid);
        vmm_switch_to_pcid(t->mm->pml4, t->mm->pcid);
        spin_unlock_irqrestore(&t->mm->pt_lock, lockf);
        return true;
    }

    u64 npa = pmm_alloc();
    if (!npa && mm_reclaim()) npa = pmm_alloc();
    if (!npa) {
        kprintf("[cow] break oom pid=%u page=%#lx pte=%#lx\n", t->pid,
                (unsigned long)page, (unsigned long)pte);
        oom_kill_largest();
        spin_unlock_irqrestore(&t->mm->pt_lock, lockf);
        return false;
    }
    memcpy((void *)PHYS_TO_VIRT(npa), (void *)PHYS_TO_VIRT(pte & PTE_PA_MASK), PAGE_SIZE);
    u64 fresh = (pte & ~PTE_PA_MASK) | (npa & PTE_PA_MASK); /* same flags, new frame */
    fresh = (fresh | PG_W) & ~PG_COW;                       /* ours to write now */
    if (vmm_user_pte_write(t->mm->pml4, page, fresh) < 0) {
        kprintf("[cow] break pte-vanish pid=%u page=%#lx\n", t->pid,
                (unsigned long)page);
        pmm_free(npa); /* PTE vanished under us: keep the old mapping as-is */
        spin_unlock_irqrestore(&t->mm->pt_lock, lockf);
        return false;
    }
    spin_unlock_irqrestore(&t->mm->pt_lock, lockf);
    tlb_shootdown_mm(t->mm, page, PAGE_SIZE);
    pmm_free(pte & PTE_PA_MASK); /* our reference to the shared frame */
    return true;
}

static bool cow_fault(struct intr_frame *f, u64 cr2)
{
    if (!(f->err & 1)) return false; /* not-present: demand/stack handled it */
    if (!(f->err & 2)) return false;
    struct task *t = current;
    if (!t) return false;
    if (cr2 < USER_BASE || cr2 >= USER_MAX_VMA) return false;

    u64 page = cr2 & ~4095ULL;
    u64 fl;
    spin_lock_irqsave(&t->mm->pt_lock, &fl);
    u64 pte = vmm_user_pte_raw(t->mm->pml4, page);
    if (swap_pte_is_entry(pte)) { /* kswapd evicted it while we were faulting */
        spin_unlock_irqrestore(&t->mm->pt_lock, fl);
        return swap_in_page(t, page, true) > 0;
    }
    if (!(pte & PG_P)) {
        spin_unlock_irqrestore(&t->mm->pt_lock, fl);
        return false;
    }
    if (pte & PG_W) {
        vmm_user_pte_write(t->mm->pml4, page, pte); /* rewrite == invlpg */
        /* A stale TLB entry can also survive invlpg on some paths; a full
         * CR3 reload of the SAME tagged space drains it reliably (P1 keeps
         * the tag: only this pcid's non-global entries are dropped). */
        extern void vmm_switch_to_pcid(u64 root, u16 pcid);
        vmm_switch_to_pcid(t->mm->pml4, t->mm->pcid);
        spin_unlock_irqrestore(&t->mm->pt_lock, fl);
        return true;
    }
    bool cow = (pte & PG_COW) != 0;
    spin_unlock_irqrestore(&t->mm->pt_lock, fl);
    if (!cow) return false;
    return page_cow_break(t, page);
}

/* Userlands built for a kernel without XD mapped text read-only but not
 * executable.  Grant X to a read-only user page once, and only that: writable
 * pages stay non-executable, so W^X still holds where it matters. */
static bool exec_grant(struct intr_frame *f, u64 cr2)
{
    if ((f->err & 0x11) != 0x11) return false; /* present + instr-fetch only */
    if (cr2 < USER_BASE || cr2 >= USER_MAX_VMA) return false;
    struct task *t = current;
    if (!t || !t->mm) return false;

    u64 page = cr2 & ~4095ULL;
    u64 fl;
    spin_lock_irqsave(&t->mm->pt_lock, &fl);
    u64 pte = vmm_user_pte(t->mm->pml4, page);
    if ((pte & (PG_P | PG_U | PG_W | PG_NX | PG_COW | PG_DEV)) !=
        (PG_P | PG_U | PG_NX)) {
        spin_unlock_irqrestore(&t->mm->pt_lock, fl);
        return false; /* absent, supervisor, writable, COW, MMIO, or already X */
    }

    /* With PCID off every switch reloads CR3, so a stale XD entry can only sit
     * on a CPU running this mm right now.  If one does, refuse: it would kill
     * the task on its next fetch, and shooting it down here would re-enable
     * interrupts inside the fault handler. */
    if (__atomic_load_n(&t->mm->active_cpus, __ATOMIC_ACQUIRE) &
        ~(1ULL << this_cpu_data()->id)) {
        spin_unlock_irqrestore(&t->mm->pt_lock, fl);
        return false;
    }

    bool ok = vmm_user_pte_write(t->mm->pml4, page, pte & ~PG_NX) == 0;
    spin_unlock_irqrestore(&t->mm->pt_lock, fl);
    if (!ok) return false;
    extern bool diag;
    static u32 grants;
    u32 n = __atomic_add_fetch(&grants, 1, __ATOMIC_RELAXED);
    if (diag && (n <= 8 || !(n % 64)))
        kprintf("[pf] exec grant #%u pid=%u va=%#lx pte=%#lx (read-only, XD set)\n",
                n, t->pid, page, pte);
    return true;
}

bool page_fault_try_fix(struct intr_frame *f, u64 cr2)
{
    if (!(f->err & 1) && cr2 >= USER_BASE && cr2 < USER_MAX_VMA &&
        swap_in_page(current, cr2 & ~4095ULL, true) > 0)
        return true;
    if (demand_page(f, cr2)) return true;
    if (stack_grow(f, cr2)) return true;
    if (cow_fault(f, cr2)) return true;
    return exec_grant(f, cr2);
}
