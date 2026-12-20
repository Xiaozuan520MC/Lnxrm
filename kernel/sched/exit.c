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

/* exit and wait: the last thread out, zombie reaping and the status the
 * parent receives.  Split out of task.c. */
#include <sys/sched.h>
#include <sys/ps2.h>
#include <console.h>
#include <cpu.h> /* console_waiter_disarm */
#include <framebuffer.h> /* fb_disown */
#include <internal/task_internal.h>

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

