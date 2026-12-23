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
#include <sys/ps2.h>
#include <console.h>
#include <cpu.h> /* console_waiter_disarm */
#include <framebuffer.h> /* fb_disown */
#include <internal/task_internal.h>

void sys_exit(int code)
{
    console_waiter_disarm(current);

    futex_cleanup(current);

    fb_disown(current->pid);

    bool last_thread = true;
    int ti = 0;
    for (struct task *t = task_iter(&ti); t; t = task_iter(&ti))
        if (t != current && t->tgid == current->tgid && t->state != T_ZOMBIE) {
            last_thread = false;
            break;
        }

    if (current->clear_child_tid) {
        u32 zero = 0;
        copy_to_user((void *)current->clear_child_tid, &zero, sizeof(zero));
        futex_wake_word(current->mm, current->clear_child_tid);
        current->clear_child_tid = 0;
    }

    if (last_thread && current->mm) vma_writeback(current, current->mm->pml4, 0, MMAP_TOP);

    files_put(current->files);
    current->files = NULL;
    sig_put(current->sig);
    current->sig = NULL;

    ps2_task_exit(current);

    struct task *init_t = find_task(1);
    if (!init_t || init_t == current || init_t->state == T_ZOMBIE) init_t = NULL;
    int i = 0;
    for (struct task *t = task_iter(&i); t; t = task_iter(&i))
        if (t != current && t->parent_pid == current->pid &&
            t->parent_gen == current->generation) {
            t->parent_pid = init_t ? init_t->pid : 0;
            t->parent_gen = init_t ? init_t->generation : 0;
        }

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
    if (ustatus && !user_ptr_ok((u64)ustatus, sizeof(int))) return LNXRM_EFAULT;
    for (;;) {
        bool have_kids = false;
        int i = 0;
        for (struct task *t = task_iter(&i); t; t = task_iter(&i)) {
            if (t == current || t->parent_pid != current->pid ||
                t->parent_gen != current->generation) continue;
            have_kids = true;
            if (wpid > 0 && t->pid != (u32)wpid) continue;
            if (t->state == T_ZOMBIE) {
                int code = t->exit_code;
                if (ustatus) copy_to_user(ustatus, &code, sizeof(code));
                u32 pid = t->pid;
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

