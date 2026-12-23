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
#include <console.h>
#include <internal/task_internal.h>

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
    ch->parent_pid = current->pid;
    ch->parent_gen = current->generation;
    ch->cred = current->cred; /* fork inherits the parent's tier */
    memcpy(ch->cmdline, current->cmdline, sizeof(ch->cmdline));
    memcpy(ch->exe, current->exe, sizeof(ch->exe));
    ch->cmdline_len = current->cmdline_len;
    strcpy(ch->fs->cwd, current->fs->cwd); /* cwd follows the process, like fds */
    ch->user_fs = current->user_fs;
    ch->user_gs = current->user_gs;
    ch->state = T_EMBRYO;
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
    vma_fork_shared(current, current->mm->pml4, ch->mm->pml4);

    ch->ustack_lo = current->ustack_lo;
    ch->signal_pending = 0;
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

    struct intr_frame *tf = (struct intr_frame *)(ch->kstack_top - sizeof(struct intr_frame));
    memcpy(tf, current->tf, sizeof(*tf));
    tf->rax = 0;
    tf->rflags |= 0x200;
    ch->tf = tf;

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

    if (!share_vm) {
        if (vma_dup(current, ch) < 0) goto fail_fs;
        vma_fork_shared(current, current->mm->pml4, ch->mm->pml4);
        ch->ustack_lo = current->ustack_lo;
    } else {
        ch->ustack_lo = 0;
    }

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
