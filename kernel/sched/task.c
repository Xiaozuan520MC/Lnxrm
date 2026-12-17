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

/* Process management: pid allocation, fork/execve/exit/waitpid, the user
 * memory access helpers and /bin/init spawning. */
#include <sys/sched.h>
#include <io.h>
#include <sys/vfs.h>
#include <console.h>
#include <framebuffer.h>
#include <mm/mm.h>
#include <mm/pagefault.h>
#include <elf.h>
#include <cpu.h>
#include <sys/ps2.h>
#include <sys/spinlock.h>

/* The user-visible state numbering in <abi/lnxrm_abi.h> is what `ps`
 * hands out; it must stay identical to the kernel's enum. */
LNXRM_STATIC_ASSERT((int)LNXRM_TS_RUNNABLE == (int)T_RUNNABLE &&
                        (int)LNXRM_TS_RUNNING == (int)T_RUNNING &&
                        (int)LNXRM_TS_SLEEPING == (int)T_SLEEPING &&
                        (int)LNXRM_TS_ZOMBIE == (int)T_ZOMBIE &&
                        (int)LNXRM_TS_STOPPED == (int)T_STOPPED,
                    "lnxrm_task_state must match enum task_state");

extern void glue_first(void);
struct task *task_alloc_slot(void);
void task_free_slot(struct task *t);
void runqueue_add(struct task *);
void runqueue_remove(struct task *);

static u32 pid_counter;
static spinlock_t pid_lock = SPINLOCK_INIT;

u32 next_pid(void)
{
    u64 flags;
    spin_lock_irqsave(&pid_lock, &flags);
    u32 pid = ++pid_counter;
    spin_unlock_irqrestore(&pid_lock, flags);
    return pid;
}

/* Materialize a not-present user page exactly the way a real #PF would.
       *
 * The two gates below run BEFORE the copy, so a lazy page -- an mmap
 * region's first touch, a stack page below the watermark -- that the copy
 * itself would have faulted in must be faulted in here.  Without this,
 * read() into an untouched mmap buffer answers -EFAULT where Linux's
 * copy_to_user simply takes the #PF and carries on, which would leave
 * anonymous mmap usable only after the program has poked every page
 * itself.
       *
 * Nothing else changes: the fixers keep every rule (VMA prot, quota, the
 * stack guard, the RSP window), so a kernel address, a non-canonical one,
 * a hole in the window and a read-only page under a write all still fail
 * the gate.  err is the real not-present code (bit 1 set for a write) so
 * demand_page asks the VMA for the right permission; cs marks it CPL3 and
 * ussp stays 0, which is outside user space, so stack_grow's RSP window
 * is skipped -- this pointer was NAMED by the caller, not arrived at by a
 * running stack, and it is still confined to the stack window, the guard
 * and the quota. */
static bool user_page_in(u64 page, bool write)
{
    struct intr_frame f;
    memset(&f, 0, sizeof(f));
    f.cs = 3;
    f.err = write ? 2 : 0;
    return page_fault_try_fix(&f, page);
}

bool user_ptr_ok(u64 p, u64 n)
{
    if (!n || !vmm_is_user_range(p, p + n)) return false;
    u64 lo = p & ~4095ULL;
    u64 hi = (p + n - 1) & ~4095ULL;
    for (u64 pg = lo; pg <= hi; pg += 4096)
        if (!vmm_translate_in(current->mm->pml4, pg) && !user_page_in(pg, false))
            return false;
    return true;
}

bool user_ptr_writable(u64 p, u64 n)
{
    if (!n || !vmm_is_user_range(p, p + n)) return false;
    u64 lo = p & ~4095ULL;
    u64 hi = (p + n - 1) & ~4095ULL;
    for (u64 pg = lo; pg <= hi; pg += 4096) {
        /* a not-present page is materialized first (see user_page_in) --
         * then, and only then, is it worth asking whether it is writable */
        if (!vmm_translate_in(current->mm->pml4, pg) && !user_page_in(pg, true))
            return false;
        /* After fork every writable page is read-only ON BOTH SIDES
         * (PG_W clear, PG_COW set), so the writability check below would
         * reject a perfectly legitimate store into this task's own memory.
         * Resolve the copy first -- page_cow_break is a no-op for a page
         * that is not COW, so text/.rodata keep refusing exactly as they
         * always did.  One rule, at the one gate every kernel store path
         * already funnels through (copy_to_user, the signal frame push in
         * signal.c, the vfs writes): no caller has to remember COW. */
        if (!page_cow_break(current, pg)) return false;
        if (!vmm_writable_in(current->mm->pml4, pg)) return false;
    }
    return true;
}

#define UCP(p) ((p) ? user_ptr_ok((u64)(p), 8) : true)

/* ================= fork ================= */
int sys_fork(void)
{
    struct task *ch = task_alloc_slot();
    if (!ch) return LNXRM_EFAIL;

    ch->kstack = kstack_alloc();
    if (!ch->kstack) {
        task_free_slot(ch);
        return LNXRM_EFAIL;
    }
    ch->kstack_top = ch->kstack + KSTACK_SIZE;
    ch->pid = next_pid();
    ch->tgid = ch->pid; /* fork starts a new thread group: its own leader */
    strcpy(ch->name, current->name);
    /* record which *incarnation* of the parent this child was born to,
     * so the link resolves to that task and never to a later squatter that
     * happens to reuse the slot. */
    ch->parent_pid = current->pid;
    ch->parent_gen = current->generation;
    ch->cred = current->cred; /* fork inherits the parent's tier */
    strcpy(ch->fs->cwd, current->fs->cwd); /* cwd follows the process, like fds */
    /* The ring-3 segment bases follow too -- the child's address space is
     * a COW copy of the parent's, so a thread pointer the parent set still
     * points at a live page in the child, exactly like cwd and fds.  A
     * fresh slot starts both at 0 (task_alloc_slot), so this is the only
     * thing that ever gives a child a non-zero one. */
    ch->user_fs = current->user_fs;
    ch->user_gs = current->user_gs;
    ch->state = T_EMBRYO;
    /* The three process resources get a copy each: fork never shares,
     * clone is what shares.  mm_dup() builds the child's root and COWs
     * every page the parent had touched, so the child's account is measured
     * from its own tables rather than copied. */
    ch->mm = mm_dup(current->mm);
    if (!ch->mm) { /* no frame for the root -> fork fails, not panics */
        kstack_free(ch->kstack);
        task_free_slot(ch);
        return LNXRM_EFAIL;
    }
    ch->files = files_dup(current->files);
    if (!ch->files) {
        mm_put(ch->mm);
        ch->mm = NULL;
        kstack_free(ch->kstack);
        task_free_slot(ch);
        return LNXRM_EFAIL;
    }
    ch->fs = fs_dup(current->fs);
    if (!ch->fs) {
        files_put(ch->files);
        ch->files = NULL;
        mm_put(ch->mm);
        ch->mm = NULL;
        kstack_free(ch->kstack);
        task_free_slot(ch);
        return LNXRM_EFAIL;
    }
    /* The child claims the same mmap ranges.  Deep copy (one node
     * per range), NOT shared: the list is per-address-space bookkeeping, and
     * the PAGES behind it are already handled by dup_user_aspace -- shared
     * and write-protected for COW, demand-paged independently for ranges the
     * parent never touched.  A failed copy unwinds exactly like a failed
     * page-table dup: the frames are reference-counted, so destroying the
     * half-built child's tables drops its references and the parent keeps
     * every page it walked in with. */
    if (vma_dup(current, ch) < 0) {
        fs_put(ch->fs);
        ch->fs = NULL;
        files_put(ch->files);
        ch->files = NULL;
        mm_put(ch->mm);
        ch->mm = NULL;
        kstack_free(ch->kstack);
        task_free_slot(ch);
        return LNXRM_EFAIL;
    }
    /* Undo the copy-on-write conversion for MAP_SHARED ranges.
     * dup_user_aspace() write-protected every writable page it shared --
     * which is right for anonymous and private memory and wrong for a
     * shared file page, where the whole point is that both sides keep
     * writing ONE frame (and through it, the file).  Runs after both the
     * page-table dup and the VMA dup, because it needs the child's tables
     * to exist and the parent's list to say which ranges are shared.  It
     * cannot fail: it only rewrites flags on frames the dup already
     * reference-counted. */
    vma_fork_shared(current, current->mm->pml4, ch->mm->pml4);

    /* dup_user_aspace copied every stack page, so the child's stack
     * occupies the same window -- inherit the low-watermark too. */
    ch->ustack_lo = current->ustack_lo;
    ch->signal_pending = 0;
    /* Dispositions are PROCESS state: a forked child gets a private copy of
     * the caller's table (its own later sigaction must not reach back), and
     * a child forked *inside a handler* still inherits the masks and the
     * saved frame so it can sigreturn to the interrupted context.  A freshly
     * forked child has no pending signals of its own. */
    ch->sig = sig_dup(current->sig);
    if (!ch->sig) {
        fs_put(ch->fs);
        ch->fs = NULL;
        files_put(ch->files);
        ch->files = NULL;
        mm_put(ch->mm);
        ch->mm = NULL;
        kstack_free(ch->kstack);
        task_free_slot(ch);
        return LNXRM_EFAIL;
    }
    ch->sig_blocked = current->sig_blocked;
    ch->sig_saved_blocked = current->sig_saved_blocked;
    ch->sig_in_handler = current->sig_in_handler;
    ch->saved_tf = current->saved_tf;
    ch->sig_fault_rip = current->sig_fault_rip;

    /* fabricate the child's interrupt frame */
    struct intr_frame *tf = (struct intr_frame *)(ch->kstack_top - sizeof(struct intr_frame));
    memcpy(tf, current->tf, sizeof(*tf));
    tf->rax = 0;
    tf->rflags |= 0x200;
    ch->tf = tf;

    /* register save area */
    u64 *area = (u64 *)((char *)tf - 7 * 8);
    memset(area, 0, 6 * 8);
    area[6] = (u64)glue_first;
    ch->ctx.sp = (u64)area;

    ch->cpu_id = -1;
    ch->rq_cpu = -1;
    ch->rq_next = NULL;
    ch->state = T_RUNNABLE;
    runqueue_add(ch);
    return ch->pid;
}

/* ================= clone ================= */

/* clone(48): fork's sibling, and the reason the resource split exists.
 *
 * The flags decide what the child OWNS and what it SHARES:
 *
 *   CLONE_VM       another thread in the same address space (refcount++),
 *                  instead of a COW copy of it.  Without it this behaves
 *                  like fork() but starts the child on `stack`.
 *   CLONE_FILES    the same descriptor table (refcount++).
 *   CLONE_FS       the same cwd.
 *   CLONE_THREAD   joins the caller's thread group: no waitpid, no SIGCHLD,
 *                  tgid inherited.  Requires VM and SIGHAND, as on Linux --
 *                  a "thread" in its own address space is a process.
 *   CLONE_SETTLS   installs `tls` as the child's %fs base.
 *   CLONE_PARENT_SETTID / CLONE_CHILD_SETTID  report the child's tid at the
 *                  given user addresses (validated before anything is built).
 *   CLONE_CHILD_CLEARTID  record where to zero the tid and wake the futex
 *                  on exit.
 *
 * The child resumes at the instruction after the syscall with rax = 0 and
 * rsp = stack, exactly like fork but on a caller-provided stack.  Its kernel
 * stack is its own: two threads run in ring 0 at the same time.
 *
 * Failure ordering is fork's: every step is undone before the next one runs,
 * so a failed clone costs no frame and publishes nothing. */
int sys_clone(u64 flags, u64 stack, u64 ptid, u64 ctid, u64 tls)
{
    const u64 supported = LNXRM_CLONE_VM | LNXRM_CLONE_FS | LNXRM_CLONE_FILES |
                          LNXRM_CLONE_SIGHAND | LNXRM_CLONE_THREAD |
                          LNXRM_CLONE_SETTLS | LNXRM_CLONE_PARENT_SETTID |
                          LNXRM_CLONE_CHILD_CLEARTID | LNXRM_CLONE_CHILD_SETTID;
    if (flags & ~supported) return LNXRM_EINVAL;
    bool thread = (flags & LNXRM_CLONE_THREAD) != 0;
    bool share_vm = (flags & LNXRM_CLONE_VM) != 0;
    if (thread && (!share_vm || !(flags & LNXRM_CLONE_SIGHAND))) return LNXRM_EINVAL;
    if (stack && (stack < USER_BASE || stack >= USER_STACK_TOP)) return LNXRM_EINVAL;
    /* The tid words are written into the parent before the child can run;
     * a bad pointer must fail the call, not be discovered mid-fork.  Only
     * "is it user memory that is mapped" is checked here -- copy_to_user
     * re-checks writability at the store, and a COW word (the caller's own
     * stack or .bss right after a fork) must not be refused. */
    if ((flags & LNXRM_CLONE_PARENT_SETTID) && !user_ptr_ok(ptid, 4))
        return LNXRM_EFAULT;
    if ((flags & LNXRM_CLONE_CHILD_SETTID) && !user_ptr_ok(ctid, 4))
        return LNXRM_EFAULT;

    struct task *ch = task_alloc_slot();
    if (!ch) return LNXRM_EFAIL;

    ch->kstack = kstack_alloc();
    if (!ch->kstack) {
        task_free_slot(ch);
        return LNXRM_EFAIL;
    }
    ch->kstack_top = ch->kstack + KSTACK_SIZE;
    ch->pid = next_pid();
    ch->tgid = thread ? current->tgid : ch->pid;
    strcpy(ch->name, current->name);
    ch->cred = current->cred;
    /* TLS: a new thread inherits the caller's base unless CLONE_SETTLS hands
     * it one -- the same rule Linux applies (copy_thread copies the parent's
     * descriptor and the flag overrides it). */
    ch->user_fs = (flags & LNXRM_CLONE_SETTLS) ? tls : current->user_fs;
    ch->user_gs = current->user_gs;
    ch->state = T_EMBRYO;

    if (share_vm) {
        ch->mm = current->mm;
        __sync_fetch_and_add(&ch->mm->refcnt, 1);
    } else {
        ch->mm = mm_dup(current->mm);
        if (!ch->mm) goto fail;
    }

    if (flags & LNXRM_CLONE_FILES) {
        ch->files = current->files;
        __sync_fetch_and_add(&ch->files->refcnt, 1);
    } else {
        ch->files = files_dup(current->files);
        if (!ch->files) goto fail_mm;
    }

    if (flags & LNXRM_CLONE_FS) {
        ch->fs = current->fs;
        __sync_fetch_and_add(&ch->fs->refcnt, 1);
    } else {
        ch->fs = fs_dup(current->fs);
        if (!ch->fs) goto fail_files;
    }

    /* Only a NEW address space has a VMA list to copy; a thread shares the
     * caller's list and therefore the caller's ranges verbatim. */
    if (!share_vm) {
        if (vma_dup(current, ch) < 0) goto fail_fs;
        vma_fork_shared(current, current->mm->pml4, ch->mm->pml4);
        ch->ustack_lo = current->ustack_lo;
    } else {
        /* A thread's stack is not the process stack window: the caller hands
         * one over and it is mapped already, so the lazy-growth machinery
         * must not treat a fault below it as a stack to grow. */
        ch->ustack_lo = 0;
    }

    /* Dispositions: CLONE_SIGHAND means the new thread answers the SAME
     * table (one sigaction is seen by every thread), otherwise it gets a
     * private copy exactly like a fork.  The per-thread halves are always
     * copied: a thread starts with no pending signal and the caller's
     * blocked mask. */
    if (flags & LNXRM_CLONE_SIGHAND) {
        ch->sig = current->sig;
        __sync_fetch_and_add(&ch->sig->refcnt, 1);
    } else {
        ch->sig = sig_dup(current->sig);
        if (!ch->sig) goto fail_fs;
    }
    ch->sig_blocked = current->sig_blocked;
    ch->sig_saved_blocked = current->sig_saved_blocked;
    ch->sig_in_handler = current->sig_in_handler;
    ch->saved_tf = current->saved_tf;
    ch->sig_fault_rip = current->sig_fault_rip;
    ch->signal_pending = 0;

    if (thread) {
        /* A thread is not a child: nothing may wait for it and its exit must
         * not raise SIGCHLD in the leader. */
        ch->parent_pid = 0;
        ch->parent_gen = 0;
    } else {
        ch->parent_pid = current->pid;
        ch->parent_gen = current->generation;
    }
    ch->clear_child_tid =
        (flags & LNXRM_CLONE_CHILD_CLEARTID) ? ctid : 0;

    struct intr_frame *tf = (struct intr_frame *)(ch->kstack_top - sizeof(struct intr_frame));
    memcpy(tf, current->tf, sizeof(*tf));
    tf->rax = 0;
    if (stack) tf->ussp = stack;
    tf->rflags |= 0x200;
    ch->tf = tf;

    u64 *area = (u64 *)((char *)tf - 7 * 8);
    memset(area, 0, 6 * 8);
    area[6] = (u64)glue_first;
    ch->ctx.sp = (u64)area;

    if (flags & LNXRM_CLONE_PARENT_SETTID) copy_to_user((void *)ptid, &ch->pid, 4);
    if (flags & LNXRM_CLONE_CHILD_SETTID) copy_to_user((void *)ctid, &ch->pid, 4);

    ch->cpu_id = -1;
    ch->rq_cpu = -1;
    ch->rq_next = NULL;
    ch->state = T_RUNNABLE;
    runqueue_add(ch);
    return ch->pid;

fail_fs:
    fs_put(ch->fs);
    ch->fs = NULL;
fail_files:
    files_put(ch->files);
    ch->files = NULL;
fail_mm:
    mm_put(ch->mm);
    ch->mm = NULL;
fail:
    kstack_free(ch->kstack);
    ch->kstack = NULL;
    task_free_slot(ch);
    return LNXRM_EFAIL;
}

/* ================= execve ================= */

/* Map the fresh user stack -- 16 KiB below USER_STACK_TOP -- plus the
 * sigreturn restorer into `pml4`.  Returns 0, or LNXRM_ENOMEM; on failure
 * every frame it did map stays in `pml4`, which is harmless because both
 * callers answer by destroying that address space.  What they free after
 * that differs (image; image + kernel stack + slot), so the unwind stays
 * at each call site. */
static int user_stack_map(u64 pml4)
{
    for (u64 va = USER_STACK_TOP - 0x4000; va < USER_STACK_TOP; va += PAGE_SIZE) {
        u64 pa = pmm_alloc();
        if (!pa) return LNXRM_ENOMEM;
        memset((void *)PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
        if (vmm_map_user(pml4, va, pa, true, true, false) < 0) {
            pmm_free(pa); /* never reached a PTE: hand it straight back */
            return LNXRM_ENOMEM;
        }
    }
    return signal_map_restorer(pml4);
}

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
#define EXEC_MAX_ARGS 16
#define EXEC_ARG_LEN  64

struct exec_args {
    char path[128];
    char argv[EXEC_MAX_ARGS][EXEC_ARG_LEN];
    char envp[EXEC_MAX_ARGS][EXEC_ARG_LEN];
    int argc;
    int envc;
};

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
 * here closes what it opened and hands nothing back half-built. */
static long exec_read_image(const char *path, void **img_out, size_t *sz_out)
{
    struct file *f = NULL;
    long err = vfs_open_file(path, O_RDONLY, &f);
    if (err < 0) return err;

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
    return 0;
}

/* What exec_load_images() learned about the images it mapped. */
struct exec_images {
    u64 entry;           /* AT_ENTRY: the program's entry, bias applied */
    u64 start;           /* where ring 3 begins: the interpreter's entry,
                          * or `entry` when there is no interpreter */
    u64 brk;             /* first free byte past BOTH images */
    u64 pbias;           /* program load bias (0 for an ET_EXEC program) */
    u64 ibias;           /* interpreter load bias, 0 when there is none */
    struct elf_phdrs ph; /* the program's header table, in LINK addresses */
};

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
static long exec_load_images(u64 pml4, const char *path, struct exec_images *out)
{
    void *img = NULL, *iimg = NULL;
    size_t sz = 0, isz = 0;
    long err = 0;
    u64 cursor = USER_BASE;
    u64 pbias = 0, plo = 0, phi = 0;
    u64 ibias = 0, ilo = 0, ihi = 0;
    u64 entry = 0, brk = 0, ientry = 0, ibrk = 0;
    int ptype = 0, itype = 0;

    if ((err = exec_read_image(path, &img, &sz)) < 0) return err;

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
    if (interp && (err = exec_read_image(ipath, &iimg, &isz)) < 0) goto fail;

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
static void exec_commit(const struct exec_args *a, u64 new_pml4, u64 brk_end)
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
    current->ustack_lo = USER_STACK_TOP - 0x4000;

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

/* Auxiliary vector entries execve publishes after envp, as (type, value)
 * pairs terminated by AT_NULL.  The kernel fills these from what it learned
 * while loading the image -- nothing here is computed for its own sake.
 * AT_BASE reports the interpreter's load bias: 0 when there is none (a
 * static image) or the interpreter is an ET_EXEC linked at absolute
 * addresses, and the bias elf_place() chose otherwise.  It is the one
 * number in here the kernel knows and the program cannot work out for
 * itself -- see userland/ldso. */
struct exec_auxv {
    u64 phdr;   /* AT_PHDR: where the program header table was mapped */
    u64 phent;  /* AT_PHENT */
    u64 phnum;  /* AT_PHNUM */
    u64 entry;  /* AT_ENTRY: where execution resumes once linked */
    u64 base;   /* AT_BASE: the interpreter's load bias */
};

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
static u64 exec_build_stack(int argc, char (*argv)[EXEC_ARG_LEN], int envc,
                            char (*envp)[EXEC_ARG_LEN], const struct exec_auxv *aux)
{
    u64 sp = USER_STACK_TOP;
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

    /* map a fresh user stack (16 KiB) below USER_STACK_TOP */
    if (user_stack_map(new_pml4) < 0) {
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

    exec_commit(&a, new_pml4, im.brk);
    /* AT_PHDR is the program's header table at the address it was actually
     * mapped to: elf_get_phdrs() reports link addresses, so the program's
     * own load bias has to be added (an ET_EXEC program has bias 0, which
     * makes this a no-op for it). */
    struct exec_auxv auxv = {im.ph.vaddr + im.pbias, im.ph.entsize, im.ph.count,
                             im.entry, im.ibias};
    u64 sp = exec_build_stack(a.argc, a.argv, a.envc, a.envp, &auxv);

    struct intr_frame *f2 = current->tf;
    f2->rip = im.start;
    f2->ussp = sp;
    f2->cs = 0x28 | 3;
    f2->usss = 0x20 | 3;
    f2->rflags = 0x202;
    return 0;
}

/* ================= exit / wait ================= */
void sys_exit(int code)
{
    /* Drop the single console-read waiter slot if it still points at us.
     * Without this a killed `cat` leaves con_waiter aimed at a freed
     * task slot, and a later reuse of that slot lets input_push()
     * runqueue_add() a task that was never sleeping. */
    console_waiter_disarm(current);

    /* A thread parked in futex_wait must leave its queue before the slot can
     * be reused: the waker would otherwise link a stranger onto a runqueue. */
    futex_cleanup(current);

    /* hand the surface back along with everything else. A
     * holder that outlived itself would leave the screen owned by a pid
     * that no longer exists: nobody could ever draw again, and the next
     * drawing program would be refused with nothing to appeal to.  This
     * is the single release point -- the syscall itself, SIGKILL, a
     * terminating signal and a fault with no handler all end in
     * sys_exit, and pids are handed out by a counter that never reuses
     * them. */
    fb_disown(current->pid);

    /* Thread bookkeeping.  A thread is not a child: its slot must not be
     * waitable and its exit must not turn the leader's address space off
     * while the others are still running.  "Last one out" is decided by
     * scanning the group for a live sibling, not by a count -- a leader's
     * zombie slot is already out and must not count as alive. */
    bool last_thread = true;
    int ti = 0;
    for (struct task *t = task_iter(&ti); t; t = task_iter(&ti))
        if (t != current && t->tgid == current->tgid && t->state != T_ZOMBIE) {
            last_thread = false;
            break;
        }

    /* CLONE_CHILD_CLEARTID: zero the tid word the joiners watch.  Doing it
     * before the slot dies means a joiner that wakes sees 0, never a stale
     * tid belonging to a recycled task. */
    if (current->clear_child_tid) {
        u32 zero = 0;
        copy_to_user((void *)current->clear_child_tid, &zero, sizeof(zero));
        /* Zero first, then wake: a joiner that re-reads the word under its
         * bucket lock before parking sees 0 and answers EAGAIN instead of
         * sleeping forever, and one that parks before this line is found by
         * the wake.  Either order of the two events is caught. */
        futex_wake_word(current->mm, current->clear_child_tid);
        current->clear_child_tid = 0;
    }

    /* MAP_SHARED pages this process dirtied are the FILE's bytes: put them
     * back before anything they need can go away.  Only the last thread of
     * the group may do this -- the others are still running in the address
     * space and their own stores must be written back when THEY leave.  The
     * address space itself is destroyed when the last reference is dropped
     * (reap, or the reclaim of an ownerless corpse).
     * Every other way a process dies -- a signal, a fault with no handler,
     * SIGKILL -- ends in this function, so this one line covers them all. */
    if (last_thread && current->mm) vma_writeback(current, current->mm->pml4, 0, MMAP_TOP);

    /* Close what this task owned and drop its reference.  files_put() is the
     * only place that closes a shared table, and it does so on the LAST put:
     * a thread leaving must not slam the descriptors its siblings are using. */
    files_put(current->files);
    current->files = NULL;
    sig_put(current->sig);
    current->sig = NULL;

    /* A dying ring3 PS/2 driver hands its device back to the kernel
     * fallback.  This runs AFTER the descriptor close above so the
     * restore path's pending bytes are decoded by the kernel, not pushed
     * into a ring whose only reader is this zombie. */
    ps2_task_exit(current);

    /* Reparent children to init (pid 1).  A dying init cannot adopt
     * itself and a zombie cannot raise children either: in both cases the
     * link becomes the no-adopter marker (0,0), which task_alloc_slot
     * reclaims on demand. */
    struct task *init_t = find_task(1);
    if (!init_t || init_t == current || init_t->state == T_ZOMBIE) init_t = NULL;
    int i = 0;
    for (struct task *t = task_iter(&i); t; t = task_iter(&i))
        if (t != current && t->parent_pid == current->pid &&
            t->parent_gen == current->generation) {
            t->parent_pid = init_t ? init_t->pid : 0;
            t->parent_gen = init_t ? init_t->generation : 0;
        }

    /* send SIGCHLD to parent.  Resolve it once so the signal and the wake
     * below act on the same task even if the slot moves in between. */
    struct task *pp = task_parent(current);
    if (pp) send_signal(pp, SIGCHLD);

    current->exit_code = code;
    current->state = T_ZOMBIE;
    runqueue_remove(current);
    if (pp && pp->state == T_SLEEPING && pp->pid != 0) {
        pp->state = T_RUNNABLE;
        runqueue_add(pp);
    }
    schedule();
    for (;;) __asm__ volatile("hlt");
}

int sys_waitpid(int wpid, int *ustatus, int opts)
{
    /* Refuse a bad status pointer BEFORE anything is reaped: skipping it
     * silently would consume the zombie, return the pid as success, and
     * leave the caller's untouched status word reading as a garbage exit
     * code.  One threaded task owns its address space, so once this
     * check passes nothing can unmap before the copy below. */
    if (ustatus && !user_ptr_ok((u64)ustatus, sizeof(int))) return LNXRM_EFAULT;
    for (;;) {
        bool have_kids = false;
        int i = 0;
        for (struct task *t = task_iter(&i); t; t = task_iter(&i)) {
            /* "is t my child" is an incarnation match, not a pointer
             * compare -- a recycled slot must not look like my offspring. */
            if (t == current || t->parent_pid != current->pid ||
                t->parent_gen != current->generation) continue;
            have_kids = true;
            if (wpid > 0 && t->pid != (u32)wpid) continue;
            if (t->state == T_ZOMBIE) {
                int code = t->exit_code;
                if (ustatus) copy_to_user(ustatus, &code, sizeof(code));
                u32 pid = t->pid;
                /* The zombie is being reaped: this is the last reference the
                 * address space, the descriptor table and the cwd have, so
                 * the puts below are what actually destroy them.  Its kernel
                 * stack is released only once switch_finish() has confirmed
                 * it is off CPU (it switched away inside sys_exit). */
                kstack_free_off_cpu(t);
                t->kstack = NULL;
                mm_put(t->mm);
                t->mm = NULL;
                files_put(t->files);
                t->files = NULL;
                fs_put(t->fs);
                t->fs = NULL;
                sig_put(t->sig);
                t->sig = NULL;
                task_free_slot(t);
                return pid;
            }
        }
        if (!have_kids) return LNXRM_ECHILD;
        if (opts & 1) return 0;
        current->state = T_SLEEPING;
        current->sleep_until = ~0ULL;
        runqueue_remove(current);
        schedule();
    }
}

/* ================= user<->kernel copies ================= */
int copy_user_str(char *kdst, u64 usrc, size_t max)
{
    if (!max) return LNXRM_EFAIL;
    /* One SMAP window around the whole scan (the inner copy_from_user
     * windows nest: each saves AC=1 and restores it).  Saves a
     * pushfq/stac/popfq per byte on the common path. */
    u64 ac = smap_enter();
    int rc = 0;
    bool done = false;
    for (size_t i = 0; i < max; i++) {
        char c;
        if (copy_from_user(&c, (const void *)(usrc + i), 1) < 0) {
            kdst[0] = 0;
            rc = LNXRM_EFAIL;
            break;
        }
        kdst[i] = c;
        if (!c) {
            done = true;
            break;
        }
    }
    if (rc == 0 && !done) kdst[max - 1] = 0;
    smap_leave(ac);
    return rc;
}

int copy_from_user(void *kdst, const void *usrc, size_t n)
{
    if (!user_ptr_ok((u64)usrc, n)) return LNXRM_EFAIL;
    /* SMAP: a ring-0 load from a U/S=1 page needs AC=1 (STAC).  Without
     * the window every copy would #PF the moment cpu_protect_init ran. */
    u64 ac = smap_enter();
    memcpy(kdst, usrc, n);
    smap_leave(ac);
    return 0;
}

int copy_to_user(void *udst, const void *ksrc, size_t n)
{
    /* Every destination page must be mapped WRITABLE: with CR0.WP on a
     * ring-0 store to a read-only user page faults, and there is no #PF
     * fixup table to recover from it.  Refusing here matches POSIX (a
     * read() into a text/.rodata page answers -EFAULT) and, unlike the
     * pre-WP behaviour, no longer overwrites the process's read-only
     * segments behind its back.  SMAP then needs the AC window for the
     * store itself (a *load* likewise for copy_from_user above). */
    if (!user_ptr_writable((u64)udst, n)) return LNXRM_EFAIL;
    u64 ac = smap_enter();
    memcpy(udst, ksrc, n);
    smap_leave(ac);
    return 0;
}

/* ================= first user process ================= */
int kernel_spawn(const char *path)
{
    struct task *t = task_alloc_slot();
    if (!t) return LNXRM_EFAIL;

    t->kstack = kstack_alloc();
    if (!t->kstack) {
        task_free_slot(t);
        return LNXRM_EFAIL;
    }
    t->kstack_top = t->kstack + KSTACK_SIZE;
    t->pid = next_pid();
    t->tgid = t->pid; /* a spawned program is its own thread group */
    strncpy(t->name, path, TASK_NAME_LEN - 1);
    /* what kernel_spawn starts (init) runs as root. */
    t->cred.kind = CRED_ROOT;
    t->cred.uid = CRED_UID_PRIV;
    t->state = T_EMBRYO;
    t->mm = mm_alloc();
    t->files = files_alloc();
    t->fs = fs_alloc();
    t->sig = sig_alloc();
    if (!t->mm || !t->files || !t->fs || !t->sig) goto fail_res;
    t->mm->pml4 = vmm_new_user_aspace();
    if (!t->mm->pml4) goto fail_res;

    if (user_stack_map(t->mm->pml4) < 0) goto fail_res;

    /* Read both images, place them and map them -- the same helper
     * sys_execve() uses, so init and every execve'd program get the same
     * placement rule, the same overlap proof and the same auxiliary
     * vector.  elf_load*() fills frames through the high-half alias and an
     * explicit `t->mm->pml4` root, so CR3 need not point there yet -- and must
     * not: this runs as the idle task, whose own root is
     * master_pml4_phys(), so switching here would hold
     * CR3 != current->mm->pml4 across the whole load.  The switch moves down to
     * the first direct user-VA store. */
    struct exec_images im;
    memset(&im, 0, sizeof im);
    long ierr = exec_load_images(t->mm->pml4, path, &im);
    if (ierr < 0) {
        files_put(t->files);
        t->files = NULL;
        fs_put(t->fs);
        t->fs = NULL;
        sig_put(t->sig);
        t->sig = NULL;
        mm_put(t->mm);
        t->mm = NULL;
        kstack_free(t->kstack);
        task_free_slot(t);
        return ierr;
    }
    t->mm->brk_base = (void *)im.brk;

    /* Initial user stack: path string + argc/argv/NULL + auxv.  Direct
     * user-VA stores, so they need their own SMAP window -- and CR3 has
     * to name the new address space while they run.  The auxv describes
     * the MODULE, so it carries the module's own bias in AT_PHDR and the
     * interpreter's in AT_BASE. */
    vmm_switch_to(t->mm->pml4);
    u64 sp = USER_STACK_TOP - 256;
    u64 ac_sp = smap_enter();
    strcpy((char *)sp, path);
    u64 argp[2] = {sp, 0};
    /* argc + argv[0] + NULL + envp NULL + auxv 6 pairs + AT_NULL pair = 18 words */
    u64 ap = sp - 18 * 8;
    ((u64 *)ap)[0] = 1;            /* argc */
    ((u64 *)ap)[1] = argp[0];      /* argv[0] */
    ((u64 *)ap)[2] = 0;            /* argv[1] NULL */
    ((u64 *)ap)[3] = 0;            /* envp NULL */
    ((u64 *)ap)[4] = LNXRM_AT_PHDR;
    ((u64 *)ap)[5] = im.ph.vaddr + im.pbias;
    ((u64 *)ap)[6] = LNXRM_AT_PHENT;
    ((u64 *)ap)[7] = im.ph.entsize;
    ((u64 *)ap)[8] = LNXRM_AT_PHNUM;
    ((u64 *)ap)[9] = im.ph.count;
    ((u64 *)ap)[10] = LNXRM_AT_PAGESZ;
    ((u64 *)ap)[11] = PAGE_SIZE;
    ((u64 *)ap)[12] = LNXRM_AT_ENTRY;
    ((u64 *)ap)[13] = im.entry;
    ((u64 *)ap)[14] = LNXRM_AT_BASE;
    ((u64 *)ap)[15] = im.ibias;
    ((u64 *)ap)[16] = LNXRM_AT_NULL;
    ((u64 *)ap)[17] = 0;
    smap_leave(ac_sp);

    vmm_switch_to(master_pml4_phys());
    t->mm->brk_base = (void *)ALIGN_UP((uptr)t->mm->brk_base, PAGE_SIZE);
    t->mm->brk_cur = t->mm->brk_base;
    /* init's stack is the same 16 KiB window; record its low-watermark. */
    t->ustack_lo = USER_STACK_TOP - 0x4000;
    /* the spawn twin of sys_execve's refresh -- stack, restorer and
     * image, counted from the tables rather than added up by hand. */
    t->mm->mem_pages = vmm_count_user_pages(t->mm->pml4);
    t->mm->mem_peak = t->mm->mem_pages;

    struct intr_frame *tf = (struct intr_frame *)(t->kstack_top - sizeof(struct intr_frame));
    memset(tf, 0, sizeof(*tf));
    tf->rip = im.start;
    tf->ussp = ap;
    tf->cs = 0x28 | 3;
    tf->usss = 0x20 | 3;
    tf->rflags = 0x202;
    t->tf = tf;

    u64 *area = (u64 *)((char *)tf - 7 * 8);
    memset(area, 0, 6 * 8);
    area[6] = (u64)glue_first;
    t->ctx.sp = (u64)area;

    t->cpu_id = -1;
    t->rq_cpu = -1;
    t->rq_next = NULL;
    t->state = T_RUNNABLE;
    runqueue_add(t);
    kprintf("[task] spawned pid=%u (%s) entry=%#lx sp=%#lx\n", t->pid, path, im.start, ap);
    return t->pid;

fail_res:
    /* Whatever part of the quartet exists is dropped; each put is the same
     * last-reference rule the rest of the lifetime follows. */
    if (t->sig) {
        sig_put(t->sig);
        t->sig = NULL;
    }
    if (t->files) {
        files_put(t->files);
        t->files = NULL;
    }
    if (t->fs) {
        fs_put(t->fs);
        t->fs = NULL;
    }
    if (t->mm) {
        mm_put(t->mm);
        t->mm = NULL;
    }
    kstack_free(t->kstack);
    task_free_slot(t);
    return LNXRM_ENOMEM;
}

/* Snapshot the task table into a caller-owned buffer.  `max` caps how many
 * records are written; the return value is the number written (0 is a
 * legitimate answer for an empty table), never a fake success. */
long sys_ps(struct lnxrm_ps_entry *ubuf, int max)
{
    int i = 0;
    int n = 0;

    if (max < 0) return LNXRM_EINVAL;
    if (max > NR_TASKS) max = NR_TASKS;
    if (max && !ubuf) return LNXRM_EFAULT;

    for (struct task *t = task_iter(&i); t && n < max; t = task_iter(&i)) {
        struct lnxrm_ps_entry e;

        if (t->state == T_UNUSED || t->state == T_EMBRYO) continue;
        memset(&e, 0, sizeof(e));
        e.pid = (int32_t)t->pid;
        e.ppid = (int32_t)t->parent_pid; /* pid half of the link */
        e.cpu = (int32_t)t->cpu_id;
        e.state = (int32_t)t->state;
        e.kind = (int32_t)t->cred.kind;
        e.uid = (int32_t)t->cred.uid;
        /* what this task's user space costs. Read without the task
         * lock -- the counters are plain u64s, so a snapshot taken while
         * the owner is mid-brk is at worst one page out of date. */
        e.mem_kib = (int32_t)(t->mm->mem_pages * (PAGE_SIZE / 1024));
        e.peak_kib = (int32_t)(t->mm->mem_peak * (PAGE_SIZE / 1024));
        strncpy(e.name, t->name, sizeof(e.name) - 1);
        if (copy_to_user(ubuf + n, &e, sizeof(e)) < 0) return LNXRM_EFAULT;
        n++;
    }
    return n;
}
