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

/* execve(2): copy the caller's arguments, read and map the images, commit
 * the new address space, build the initial stack.  Split out of task.c. */
#include <sys/sched.h>
#include <sys/vfs.h>
#include <elf.h>
#include <mm/mm.h>
#include <console.h>
#include <cpu.h>
#include <internal/task_internal.h>

      /* ---- execve, in pieces ----
       *
       * execve is a pipeline: copy what the caller handed over, read the image,
       * build a new address space, load into it, commit, lay out the stack.
       * Splitting it at the stage boundaries leaves sys_execve() as the ordering,
       * and the one cleanup rule it still needs is "free img, destroy new_pml4",
       * both of which live in the caller.
       *
       * POSIX says exec failure RETURNS to the caller: nothing below may exit on
       * a failed stage (this sys_exit(-8)'d once, after CR3 had already been
       * switched, leaving current->mm->pml4 pointing at a destroyed pml4). */

      /* Path, argv and envp strings may straddle unmapped pages: copy them
       * through the per-byte validated helper instead of reading user memory
       * raw.
       *
       * A NULL argv/envp stays legal (userland/sh.c execs with envp NULL); a
       * NON-NULL but unreachable array, a bad entry pointer or a bad entry
       * string is refused rather than silently dropped or truncated -- the
       * image would otherwise run with argc 0 while the caller was told
       * nothing.  envp is copied for real so the new image's stack carries it
       * (crt0 publishes it as `environ`). */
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

/* The image, whole, in a buffer the caller frees.  Every failure path
 * here closes what it opened and hands nothing back half-built.
 *
 * Execute permission is checked here, against the very vnode the bytes
 * come from: a program must be runnable before it is loaded, and the
 * set-user-ID bits are recorded alongside so exec can hand the image's
 * owner the caller's effective id.  `attr_out` may be NULL for the
 * interpreter, whose own set-id bits do not apply. */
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

/* Read `path`, read the interpreter it names (if any), prove the two
 * cannot collide, and map both into `pml4`.  Returns 0 or a negative
 * LNXRM_E*.  On failure every buffer is freed and only pages already
 * mapped into `pml4` remain -- `pml4` belongs to the caller, which is what
 * makes the cleanup on both sides of this identical: destroy it.
       *
 * Deliberately NO vmm_switch_to() in here: elf_load*() map and fill every
 * frame through the high-half alias against an explicit `pml4` root, so
 * this works under ANY address space (see elf.c).  Switching CR3 this
 * early would open a window in which CR3 was the new root while
 * current->mm->pml4 still named the old one -- the exact state the #PF report
 * calls (*MISMATCH*).  The switch belongs to the caller's point of no
 * return, not here.
       *
 * sys_execve() and kernel_spawn() both come through here so the placement
 * rule, the overlap proof and the auxiliary vector can never drift apart
 * between the two ways a program gets started. */
#include <sys/random.h>

/* ---- user-space ASLR v1 -------------------------------------------------
 *
 * Three independent offsets, each inside the window the rest of the kernel
 * already enforces: the stack top stays inside USTACK_MAX_GROW of the floor,
 * the image bias stays far below MMAP_LO (brk grows upward into that
 * space), and the mmap ceiling moves down inside its 64 GiB window.  The
 * point is to break fixed-address exploits, not to be a CSPRNG. */
#define ASLR_STACK_RANGE 0x40000UL   /* 256 KiB, inside the 512 KiB grow floor */
#define ASLR_IMAGE_RANGE (1UL << 30) /* 1 GiB above USER_BASE */
#define ASLR_MMAP_RANGE  (1UL << 30) /* 1 GiB below MMAP_TOP */

static u64 aslr_offset(u64 range, u64 align)
{ return (get_random_u64() % (range / align)) * align; }

u64 exec_stack_top(void)
{ return USER_STACK_TOP - aslr_offset(ASLR_STACK_RANGE, PAGE_SIZE); }

u64 exec_mmap_top(void)
{ return MMAP_TOP - aslr_offset(ASLR_MMAP_RANGE, PAGE_SIZE); }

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

    /* PT_INTERP names the program's dynamic linker.  It is read here,
     * before any new mapping exists, so an unreadable interpreter is a
     * plain error return instead of a half-built address space to unwind.
     * A static image takes none of these branches and behaves exactly as
     * it did before interpreters existed. */
    char ipath[128];
    int interp = elf_interp_path(img, sz, ipath, sizeof ipath);
    if (interp < 0) {
        err = LNXRM_ENOEXEC;
        goto fail;
    }
    if (interp && (err = exec_read_image(ipath, &iimg, &isz, NULL)) < 0) goto fail;

    /* Both images are in hand, which is the cheap place to prove they fit:
     * elf_load*() reuses a page that is already mapped rather than failing,
     * so overlapping spans would have their bytes silently merged instead
     * of one image being refused.  elf_place() assigns each image a load
     * bias from one running cursor, so the spans below are bias + link
     * span -- for an ET_EXEC image the bias is 0 and the link span already
     * is where it lands. */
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

    /* The auxiliary vector describes the PROGRAM, so it is gathered while
     * its image is still allocated.  elf_load*() has just accepted this
     * image, and elf_get_phdrs() checks a strict subset of what they
     * checked, so a failure here is not reachable -- the zeroed struct
     * keeps the published values honest if that ever stops being true. */
    memset(&out->ph, 0, sizeof out->ph);
    elf_get_phdrs(img, sz, &out->ph);
    kfree(img);
    img = NULL;

    /* Execution starts at the interpreter when there is one: it links the
     * program and then jumps to AT_ENTRY.  brk must clear BOTH images, so
     * the higher of the two wins. */
    if (iimg) {
        ientry = (itype == ET_DYN) ? elf_load_dyn(pml4, iimg, isz, ibias, &ibrk)
                                   : elf_load(pml4, iimg, isz, &ibrk);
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

/* The point of no return, in one place: the new address space is adopted,
 * the old one goes away, and everything that describes "this process" --
 * heap, stack watermark, accounting, open files, name, signal state --
 * starts describing the new image instead.  It runs only after elf_load
 * has succeeded, which is what makes a FAILED execve roll back cleanly
 * above and leave the caller's address space, vma list and signal
 * dispositions untouched. */
static void exec_commit(const struct exec_args *a, u64 new_pml4, u64 brk_end,
                        u64 stack_top)
{
    /* A process keeps its mm object across exec -- what changes is its
     * contents -- so the old root is read from (and replaced in) the mm,
     * which also means the reference count never moves here. */
    u64 old_pml4 = current->mm->pml4;

    /* MAP_SHARED pages the old image dirtied belong to their files, so they
     * are written back while the old root -- and therefore the frames --
     * still exist.  This is deliberately the FIRST thing here: everything
     * below it either destroys that root or drops the VMA list that names
     * the files, and both would take the write-back's evidence with them.
     * It runs only on the success path, so a failed execve leaves the
     * caller's shared pages exactly where they were (still dirty, still
     * the caller's to write back at its own exit). */
    vma_writeback(current, old_pml4, 0, MMAP_TOP);

    /* The point of no return, in two adjacent steps: load the new root,
     * then publish it.  Nothing between them can schedule (this is ring 0
     * and the task is not idle), and switch_to() re-checks the live CR3, so
     * the two can never disagree across a context switch.  CR3 goes first
     * because vmm_destroy_user_aspace(old_pml4) below must never run while
     * the CPU is still paging through the table it is about to free. */
    vmm_switch_to(new_pml4);
    current->mm->pml4 = new_pml4;
    vmm_destroy_user_aspace(old_pml4);

    /* The new image starts with NO mmap ranges -- the old list
     * described the address space just destroyed, and keeping it would make
     * the demand pager map the new image's address space at the old
     * image's addresses (with the old protection).  Runs after the point of
     * no return for the same reason ustack_lo is set there: a FAILED
     * execve rolls back above and must leave the caller's list intact. */
    vma_free_all(current);
    current->mm->brk_base = (void *)ALIGN_UP(brk_end, PAGE_SIZE);
    current->mm->brk_cur = current->mm->brk_base;

    /* the new image's stack was mapped 16 KiB below USER_STACK_TOP
     * above; record its low-watermark so a deep recursion can grow it.  Set
     * after the point of no return, so a failed execve (which rolls back to
     * the old aspace) never leaves a stale watermark. */
    current->ustack_lo = stack_top - 0x4000;
    /* A new image starts with a new mmap ceiling too: the old one described
     * an address space that no longer exists. */
    current->mm->mmap_top = exec_mmap_top();

    /* a new image starts a new account (and a new peak). Counted
     * from the page tables, so it covers the stack loop, the sigreturn
     * restorer and whatever elf_load mapped, however many pages that turns
     * out to be -- nobody has to remember to add them up. */
    current->mm->mem_pages = vmm_count_user_pages(current->mm->pml4);
    current->mm->mem_peak = current->mm->mem_pages;

    /* a new image starts with no segment bases.  Both inherited values
     * pointed into the address space execve just threw away, and nothing in
     * the new one has installed a replacement yet -- keeping them would
     * hand the image's first arch_prctl(ARCH_GET_FS) (and its first
     * %fs-relative access) a pointer into freed pages.  The MSRs are
     * written along with the struct fields because this task is the current
     * one on this CPU right now: IA32_FS_BASE is where ring 3 reads FS
     * from, and IA32_KERNEL_GS_BASE is what SWAPGS will hand ring 3. */
    current->user_fs = 0;
    current->user_gs = 0;
    wrmsr(MSR_IA32_FS_BASE, 0);
    wrmsr(MSR_IA32_KERNEL_GS_BASE, 0);

        /* Close O_CLOEXEC descriptors. */
    for (int i = 0; i < NR_FDS; i++)
        if (current->files->fds[i] && (current->files->fds[i]->flags & O_CLOEXEC))
            sys_close(i);

    strncpy(current->name, a->path, TASK_NAME_LEN - 1);
    /* /proc/<pid>/exe and cmdline describe the new image.  The command line
     * is the argv block exactly as Linux reports it: NUL separated, each
     * argument including its own terminator.  Truncated at the buffer end
     * rather than dropped -- a too-long argv still names the program. */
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

    /* execve replaces the process image, so it also replaces the signal
     * disposition: handlers, masks and any live handler frame go back to
     * the defaults (POSIX). */
    current->signal_pending = 0;
    current->sig_blocked = 0;
    current->sig_saved_blocked = 0;
    current->sig_in_handler = false;
    current->sig_fault_rip = 0;
    memset(current->sig->handlers, 0, sizeof(current->sig->handlers));
    memset(current->sig->masks, 0, sizeof(current->sig->masks));
    current->sig->pending = 0;
}

/* User stack per the SysV AMD64 process-entry layout:
 *   [strings]
 *   argc | argv[0..argc-1] | NULL | envp[0..envc-1] | NULL | auxv pairs
 * rsp is 16-byte aligned at entry, as the ABI requires.  Returns the rsp
 * the new image starts from.
       *
 * Takes argc/argv/envc/envp rather than the whole `struct exec_args` so
 * kernel_spawn() can build init's one-argument frame without putting two
 * kilobytes of argument scratch on the 16 KiB boot stack -- it never read
 * `path`, so nothing is lost by narrowing the interface. */
u64 exec_build_stack(int argc, char (*argv)[EXEC_ARG_LEN], int envc,
                            char (*envp)[EXEC_ARG_LEN], const struct exec_auxv *aux,
                            u64 stack_top)
{
    u64 sp = stack_top;
    u64 argv_ptrs[EXEC_MAX_ARGS + 1];
    u64 envp_ptrs[EXEC_MAX_ARGS + 1];

    /* Whole argv/envp/auxv build is one SMAP window: every store below goes
     * through a user VA (U/S=1), and this runs after cpu_init() so CR4.SMAP
     * is already on.  No blocking call inside, so the window cannot leak
     * across a schedule(). */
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

    /* argc + argv + NULL + envp + NULL + auxv + AT_NULL.  Six entries plus
     * the terminator make seven pairs, so fourteen words.  Only keys
     * something actually reads are written: PHDR/PHENT/PHNUM locate the
     * program's header table for the dynamic linker, PAGESZ tells it the
     * page size instead of making it assume one, ENTRY is where it jumps
     * when the link is done, and BASE is where the kernel put the loader
     * itself. */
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

    /* exec REPLACES the address space of the whole group, so it may only run
     * while this task owns it alone: swapping the page tables under a sibling
     * thread would leave it executing another image's code.  Linux answers
     * EAGAIN here; so do we. */
    if (current->mm && current->mm->refcnt > 1) return LNXRM_EAGAIN;

    long err = exec_copy_args(&a, upath, uargv, uenvp);
    if (err < 0) return err;

    u64 new_pml4 = vmm_new_user_aspace();
    if (!new_pml4) return LNXRM_ENOMEM;

    /* map a fresh user stack (16 KiB) below a randomized top */
    u64 stack_top = exec_stack_top();
    if (user_stack_map(new_pml4, stack_top) < 0) {
        vmm_destroy_user_aspace(new_pml4);
        return LNXRM_ENOMEM;
    }

    /* Read both images, place them and map them.  Deliberately NO
     * vmm_switch_to() in here: elf_load*() maps and fills every frame
     * through the high-half alias and an explicit `pml4` root, so it works
     * under ANY address space (see elf.c).  Switching CR3 this early opened
     * a window in which CR3 was the new root while current->mm->pml4 still
     * named the old one -- the exact state the #PF report calls
     * (*MISMATCH*).  The switch happens at the point of no return, two
     * instructions before current->mm->pml4 is published.
       *
     * On failure the caller's address space was never left, so there is
     * nothing to switch back to -- POSIX says exec failure returns to the
     * caller -- and the only cleanup is destroying what was built here. */
    struct exec_images im;
    memset(&im, 0, sizeof im);
    if ((err = exec_load_images(new_pml4, a.path, &im)) < 0) {
        vmm_destroy_user_aspace(new_pml4);
        return err;
    }

    exec_commit(&a, new_pml4, im.brk, stack_top);

    /* Set-user/group-ID: the image was proven executable and the commit
     * already happened, so this is the same one-way door Linux has --
     * the new ids are in force before the first user instruction. */
    cred_exec(&current->cred, &im.attr);
    /* AT_PHDR is the program's header table at the address it was actually
     * mapped to: elf_get_phdrs() reports link addresses, so the program's
     * own load bias has to be added (an ET_EXEC program has bias 0, which
     * makes this a no-op for it). */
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
