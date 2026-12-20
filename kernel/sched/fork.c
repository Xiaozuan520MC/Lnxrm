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

/* fork(2) and clone(48): the child's address space, resources and entry
 * frame.  Split out of task.c. */
#include <sys/sched.h>
#include <mm/mm.h>
#include <console.h>
#include <internal/task_internal.h>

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
    /* ...and its image description: the child runs the same program. */
    memcpy(ch->cmdline, current->cmdline, sizeof(ch->cmdline));
    memcpy(ch->exe, current->exe, sizeof(ch->exe));
    ch->cmdline_len = current->cmdline_len;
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
    ch->cpus_allowed = current->cpus_allowed;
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
    memcpy(ch->cmdline, current->cmdline, sizeof(ch->cmdline));
    memcpy(ch->exe, current->exe, sizeof(ch->exe));
    ch->cmdline_len = current->cmdline_len;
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
    ch->cpus_allowed = current->cpus_allowed;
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
int user_stack_map(u64 pml4, u64 stack_top)
{
    for (u64 va = stack_top - 0x4000; va < stack_top; va += PAGE_SIZE) {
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
