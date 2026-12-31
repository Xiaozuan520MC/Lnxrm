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
#include <sys/vfs.h>
#include <elf.h>
#include <mm/mm.h>
#include <console.h>
#include <cpu.h>
#include <internal/task_internal.h>

/* ---- execve, in pieces */

static long exec_copy_args(struct exec_args *a, const char *upath,
                           char *const uargv[], char *const uenvp[])
{
    if (copy_user_str(a->path, (u64)upath, sizeof(a->path)) < 0)
        return LNXRM_EFAULT;

    if (uargv) {
        if (!UCP((u64)uargv)) return LNXRM_EFAULT;
        for (int i = 0; i < EXEC_MAX_ARGS; i++) {
            const char *s;
            if (copy_from_user(&s, &uargv[i], sizeof(s)) < 0)
                return LNXRM_EFAULT;
            if (!s) break;
            if (copy_user_str(a->argv[i], (u64)s, sizeof(a->argv[i])) < 0)
                return LNXRM_EFAULT;
            a->argc++;
        }
    }

    if (uenvp) {
        if (!UCP((u64)uenvp)) return LNXRM_EFAULT;
        for (int i = 0; i < EXEC_MAX_ARGS; i++) {
            const char *s;
            if (copy_from_user(&s, &uenvp[i], sizeof(s)) < 0)
                return LNXRM_EFAULT;
            if (!s) break;
            if (copy_user_str(a->envp[i], (u64)s, sizeof(a->envp[i])) < 0)
                return LNXRM_EFAULT;
            a->envc++;
        }
    }
    return 0;
}

static long exec_read_image(const char *path, void **img_out, size_t *sz_out,
                            struct vfs_attr *attr_out)
{
    struct file *f = NULL;
    long err = vfs_open_file(path, O_RDONLY, 0, &f);
    if (err < 0) return err;

    struct vnode *vn = f->priv;
    struct vfs_attr a;
    memset(&a, 0, sizeof(a));
    if (vn) {
        a.type = vn->type;
        a.ino = vn->ino;
        a.dev = vn->dev;
        a.uid = vn->uid;
        a.gid = vn->gid;
        a.mode = vn->mode;
        a.size = vfs_file_size(f);
    }
    if (!vn || vn->type != V_REG ||
        (current && !cred_perm(&current->cred, a.uid, a.gid, a.mode,
                               CRED_MAY_EXEC))) {
        vfs_close_file(f);
        return LNXRM_EACCES;
    }

    size_t sz = vfs_file_size(f);
    void *img = kmalloc(ALIGN_UP(sz + 1, PAGE_SIZE));
    if (!img) {
        vfs_close_file(f);
        return LNXRM_ENOMEM;
    }
    if (vfs_read_file(f, img, sz) != (long)sz) {
        kfree(img);
        vfs_close_file(f);
        return LNXRM_EIO;
    }
    vfs_close_file(f);
    *img_out = img;
    *sz_out = sz;
    if (attr_out) *attr_out = a;
    return 0;
}

#include <sys/random.h>

/* ---- user-space ASLR v1 */
#define ASLR_STACK_RANGE 0x40000UL   /* 256 KiB, inside the 512 KiB grow floor */
#define ASLR_IMAGE_RANGE (1UL << 30) /* 1 GiB above USER_BASE */
#define ASLR_MMAP_RANGE  (1UL << 30) /* 1 GiB below MMAP_TOP */

static u64 aslr_offset(u64 range, u64 align)
{ return (get_random_u64() % (range / align)) * align; }

u64 exec_stack_top(void)
{ return USER_STACK_TOP - aslr_offset(ASLR_STACK_RANGE, PAGE_SIZE); }

u64 exec_mmap_top(void)
{ return MMAP_TOP - aslr_offset(ASLR_MMAP_RANGE, PAGE_SIZE); }

/* TEMP fix: record every PT_LOAD so exec_commit can publish real VMAs.
 * Without them the mm runs with an empty vma list: demand paging, COW
 * bookkeeping and swap-in all bail out on "no vma" and the task dies on
 * its first user write after a fork. */
static u32 elf_collect_loads(const void *img, size_t sz, u64 bias,
                             struct exec_seg *out, u32 cap)
{
    const Elf64_Ehdr *eh = img;
    if (!eh->e_phnum || !eh->e_phoff ||
        eh->e_phoff + (u64)eh->e_phnum * eh->e_phentsize > sz)
        return 0;
    const Elf64_Phdr *ph = (const void *)((const u8 *)img + eh->e_phoff);
    u32 n = 0;
    for (u16 i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD || !ph[i].p_memsz) continue;
        if (n >= cap) break;
        u64 va = bias + ph[i].p_vaddr;
        u64 end = ALIGN_UP(va + ph[i].p_memsz, PAGE_SIZE);
        va = va & ~0xfffULL;
        u32 prot = 0;
        if (ph[i].p_flags & PF_R) prot |= LNXRM_PROT_READ;
        if (ph[i].p_flags & PF_W) prot |= LNXRM_PROT_WRITE;
        if (ph[i].p_flags & PF_X) prot |= LNXRM_PROT_EXEC;
        out[n].va = va;
        out[n].memsz = end - va;
        out[n].prot = prot;
        n++;
    }
    return n;
}

long exec_load_images(u64 pml4, const char *path, struct exec_images *out)
{
    void *img = NULL, *iimg = NULL;
    size_t sz = 0, isz = 0;
    long err = 0;
    u64 cursor = USER_BASE + aslr_offset(ASLR_IMAGE_RANGE, PAGE_SIZE);
    u64 pbias = 0, plo = 0, phi = 0;
    u64 ibias = 0, ilo = 0, ihi = 0;
    u64 entry = 0, brk = 0, ientry = 0, ibrk = 0;
    int ptype = 0, itype = 0;

    if ((err = exec_read_image(path, &img, &sz, &out->attr)) < 0) return err;

    char ipath[128];
    int interp = elf_interp_path(img, sz, ipath, sizeof ipath);
    if (interp < 0) {
        err = LNXRM_ENOEXEC;
        goto fail;
    }
    if (interp && (err = exec_read_image(ipath, &iimg, &isz, NULL)) < 0) goto fail;

    ptype = elf_place(img, sz, &cursor, &pbias, &plo, &phi);
    if (ptype < 0) {
        err = LNXRM_ENOEXEC;
        goto fail;
    }
    if (iimg) {
        itype = elf_place(iimg, isz, &cursor, &ibias, &ilo, &ihi);
        if (itype < 0) {
            err = LNXRM_ENOEXEC;
            goto fail;
        }
        if (pbias + plo < ibias + ihi && ibias + ilo < pbias + phi) {
            err = LNXRM_ENOEXEC;
            goto fail;
        }
    }

    entry = (ptype == ET_DYN) ? elf_load_dyn(pml4, img, sz, pbias, &brk)
                              : elf_load(pml4, img, sz, &brk);
    if (!entry) {
        err = LNXRM_ENOEXEC;
        goto fail;
    }

    memset(&out->ph, 0, sizeof out->ph);
    elf_get_phdrs(img, sz, &out->ph);
    out->nsegs = elf_collect_loads(img, sz, pbias, out->segs, 12u);
    kfree(img);
    img = NULL;

    if (iimg) {
        ientry = (itype == ET_DYN) ? elf_load_dyn(pml4, iimg, isz, ibias, &ibrk)
                                   : elf_load(pml4, iimg, isz, &ibrk);
        out->nsegs += elf_collect_loads(iimg, isz, ibias,
                                        out->segs + out->nsegs,
                                        (u32)(12u - out->nsegs));
        kfree(iimg);
        iimg = NULL;
        if (!ientry) {
            err = LNXRM_ENOEXEC;
            goto fail;
        }
        if (ibrk > brk) brk = ibrk;
    }

    out->entry = entry;
    out->start = ientry ? ientry : entry;
    out->brk = brk;
    out->pbias = pbias;
    out->ibias = ibias;
    return 0;

fail:
    if (img) kfree(img);
    if (iimg) kfree(iimg);
    return err;
}

static void exec_commit(const struct exec_args *a, u64 new_pml4, u64 new_uroot,
                        u64 brk_end, u64 stack_top, const struct exec_images *images)
{
    u64 old_pml4 = current->mm->pml4;
    u64 old_uroot = current->mm->uroot;

    vma_writeback(current, old_pml4, 0, MMAP_TOP); /* per-page pt_lock + pinned I/O */

    { /* P1: same-mm same-pcid switch -- mov cr3 flushes this pcid's
       * non-global entries, exactly the exec rebuild wants. */
        extern void vmm_switch_to_pcid(u64 root, u16 pcid);
        vmm_switch_to_pcid(new_pml4, current->mm->pcid);
    }
    current->mm->pml4 = new_pml4;
    /* P2 KPTI: move to the new user CR3 (uroot was allocated after the new
     * image was loaded, so re-sync the subtree anchor here). */
    current->mm->uroot = new_uroot;
    vmm_uroot_sync(current->mm);
    vmm_destroy_user_aspace(current->mm, old_pml4); /* != mm->pml4: keeps uroot */
    if (old_uroot) pmm_free(old_uroot);
    /* P2: the per-cpu CR3 slots still name the just-freed old roots -- the
     * next ring3 door must not load them.  Also drops this pcid's stale
     * user-tag entries (the old image's translations), which no switch will
     * flush: exec reuses the same pcid and never leaves the cpu. */
    pti_refresh_current(current);
    if (g_pcid_on && current->mm->uroot) {
        extern void invpcid_single_context(u64 pcid);
        invpcid_single_context(((u64)current->mm->pcid & 0x3FF) | 0x800);
    }

    vma_free_all(current);
    /* TEMP fix: the old list is gone -- publish the loaded segments so the
     * mm actually has vmas (demand/COW/swap need them). */
    for (u32 i = 0; i < images->nsegs; i++) {
        const struct exec_seg *s = &images->segs[i];
        if (vma_insert(current, s->va, s->va + s->memsz, s->prot,
                       LNXRM_MAP_PRIVATE, 0, NULL, NULL) < 0)
            kprintf("[exec] vma insert failed seg=%u va=%#lx\n", i, s->va);
    }
    current->mm->brk_base = (void *)ALIGN_UP(brk_end, PAGE_SIZE);
    current->mm->brk_cur = current->mm->brk_base;

    current->ustack_lo = stack_top - 0x4000;
    current->mm->mmap_top = exec_mmap_top();

    current->mm->mem_pages = vmm_count_user_pages(current->mm->pml4);
    current->mm->mem_peak = current->mm->mem_pages;

    current->user_fs = 0;
    current->user_gs = 0;
    wrmsr(MSR_IA32_FS_BASE, 0);
    wrmsr(MSR_IA32_KERNEL_GS_BASE, 0);

    for (int i = 0; i < NR_FDS; i++)
        if (current->files->fds[i] && (current->files->fds[i]->flags & O_CLOEXEC))
            sys_close(i);

    strncpy(current->name, a->path, TASK_NAME_LEN - 1);
    memset(current->exe, 0, sizeof(current->exe));
    strncpy(current->exe, a->path, sizeof(current->exe) - 1);
    size_t off = 0;
    for (int i = 0; i < a->argc && off + 1 < sizeof(current->cmdline); i++) {
        size_t l = strlen(a->argv[i]);
        size_t room = sizeof(current->cmdline) - 1 - off;
        if (l > room) l = room;
        memcpy(current->cmdline + off, a->argv[i], l);
        off += l;
        current->cmdline[off++] = 0;
    }
    if (!off) current->cmdline[off++] = 0;
    current->cmdline_len = (u32)off;

    current->signal_pending = 0;
    current->sig_blocked = 0;
    current->sig_saved_blocked = 0;
    current->sig_in_handler = false;
    current->sig_fault_rip = 0;
    memset(current->sig->handlers, 0, sizeof(current->sig->handlers));
    memset(current->sig->masks, 0, sizeof(current->sig->masks));
    current->sig->pending = 0;
}

u64 exec_build_stack(int argc, char (*argv)[EXEC_ARG_LEN], int envc,
                            char (*envp)[EXEC_ARG_LEN], const struct exec_auxv *aux,
                            u64 stack_top)
{
    u64 sp = stack_top;
    u64 argv_ptrs[EXEC_MAX_ARGS + 1];
    u64 envp_ptrs[EXEC_MAX_ARGS + 1];

    u64 ac_smap = smap_enter();

    sp -= 64;
    *(u64 *)sp = 0;

    for (int i = envc - 1; i >= 0; i--) {
        size_t len = strlen(envp[i]) + 1;
        sp -= len;
        memcpy((void *)sp, envp[i], len);
        envp_ptrs[i] = sp;
    }
    for (int i = argc - 1; i >= 0; i--) {
        size_t len = strlen(argv[i]) + 1;
        sp -= len;
        memcpy((void *)sp, argv[i], len);
        argv_ptrs[i] = sp;
    }

    u64 slots = 1 + (u64)argc + 1 + (u64)envc + 1 + 2 * 7;
    u64 bytes = slots * 8;
    u64 pad = (16 - (bytes & 15)) & 15;

    sp &= ~15UL;
    sp -= bytes + pad;
    u64 *p = (u64 *)sp;
    *p++ = (u64)argc;
    for (int i = 0; i < argc; i++) *p++ = argv_ptrs[i];
    *p++ = 0;
    for (int i = 0; i < envc; i++) *p++ = envp_ptrs[i];
    *p++ = 0;
    *p++ = LNXRM_AT_PHDR;
    *p++ = aux->phdr;
    *p++ = LNXRM_AT_PHENT;
    *p++ = aux->phent;
    *p++ = LNXRM_AT_PHNUM;
    *p++ = aux->phnum;
    *p++ = LNXRM_AT_PAGESZ;
    *p++ = PAGE_SIZE;
    *p++ = LNXRM_AT_ENTRY;
    *p++ = aux->entry;
    *p++ = LNXRM_AT_BASE;
    *p++ = aux->base;
    *p++ = LNXRM_AT_NULL;
    *p++ = 0;

    smap_leave(ac_smap);
    return sp;
}

long sys_execve(const char *upath, char *const uargv[], char *const uenvp[])
{
    struct exec_args a;
    memset(&a, 0, sizeof a);

    if (current->mm && current->mm->refcnt > 1) return LNXRM_EAGAIN;

    long err = exec_copy_args(&a, upath, uargv, uenvp);
    if (err < 0) return err;

    u64 new_pml4 = vmm_new_user_aspace();
    if (!new_pml4) return LNXRM_ENOMEM;
    u64 new_uroot = 0;
    { /* P2 KPTI: user-only CR3 root for the new image */
        extern bool g_pti_on;
        new_uroot = g_pti_on ? vmm_new_uroot(new_pml4) : 0;
        if (g_pti_on && !new_uroot) {
            vmm_destroy_user_aspace(current->mm, new_pml4);
            return LNXRM_ENOMEM;
        }
    }

    u64 stack_top = exec_stack_top();
    if (user_stack_map(new_pml4, stack_top) < 0) {
        vmm_destroy_user_aspace(current->mm, new_pml4);
        if (new_uroot) pmm_free(new_uroot);
        return LNXRM_ENOMEM;
    }

    struct exec_images im;
    memset(&im, 0, sizeof im);
    if ((err = exec_load_images(new_pml4, a.path, &im)) < 0) {
        vmm_destroy_user_aspace(current->mm, new_pml4);
        if (new_uroot) pmm_free(new_uroot);
        return err;
    }

    exec_commit(&a, new_pml4, new_uroot, im.brk, stack_top, &im);

    cred_exec(&current->cred, &im.attr);
    struct exec_auxv auxv = {im.ph.vaddr + im.pbias, im.ph.entsize, im.ph.count,
                             im.entry, im.ibias};
    u64 sp = exec_build_stack(a.argc, a.argv, a.envc, a.envp, &auxv, stack_top);

    struct intr_frame *f2 = current->tf;
    f2->rip = im.start;
    f2->ussp = sp;
    f2->cs = 0x28 | 3;
    f2->usss = 0x20 | 3;
    f2->rflags = 0x202;
    return 0;
}
