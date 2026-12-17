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

/* The out-of-memory killer.
 *
 * No reclaim, no swap: when a #PF has no frame to give, the only way back is
 * to SIGKILL the process holding the most user pages -- the faulting task is
 * rarely the one that emptied the pool.  It dies through the normal exit path
 * and its frames return when it is reaped.
 *
 * Deliberately not: triggering on failures that can be answered (brk's
 * ENOMEM, kmalloc's NULL and unbuildable page tables stay returns,
 * ); killing twice for one shortage (a kill latches until
 * oom_frame_granted() sees a frame handed out); or touching idle/init, a
 * kxld task, an embryo/zombie or an already-killed victim.
 *
 * Selection is a pure function of the task table (oom_select_victim()), so
 * ktest pins the heuristic without allocating; oom_kill_largest() chooses,
 * announces, SIGKILLs and latches. */
#include <sys/sched.h>
#include <mm/mm.h>
#include <console.h>

/* Set by a kill, cleared when a frame is granted again.  Relaxed atomics:
 * the worst race is one extra or one missing kill on another CPU, never a
 * torn read, and both callers run with the same intent either way. */
static bool oom_killed;

void oom_frame_granted(void)
{
    __atomic_store_n(&oom_killed, false, __ATOMIC_RELAXED);
}

/* Would killing `t` hand frames back?  Every "no" is a task the system
 * cannot afford to lose or one that would lose nothing. */
static bool oom_killable(const struct task *t)
{
    if (t->pid <= 1) return false;                 /* idle (0) and init (1) */
    if (t->cred.kind == CRED_KXLD) return false;   /* kernel threads */
    if (t->state == T_EMBRYO || t->state == T_ZOMBIE) return false;
    if (t->signal_pending & (1ULL << SIGKILL)) return false; /* already dying */
    /* A task with no address space (a half-built slot, or a kernel context
     * that never got one) would free nothing; t->mm is checked before the
     * dereference because the ktest fakes and the slot recycler can leave it
     * NULL for an instant. */
    if (!t->mm || t->mm->mem_pages == 0) return false; /* nothing to reclaim */
    return true;
}

/* The victim: whoever holds the most user pages.  Ties go to the first slot
 * the scan meets, so the choice is a function of the table and never of
 * timing.  `current` is a candidate like any other -- if the faulting task
 * is the hog, it is exactly the task that should die, and SIGKILL only makes
 * the death its own fault was already going to deliver uncatchable. */
struct task *oom_select_victim(void)
{
    struct task *best = NULL;
    int i = 0;
    for (struct task *t = task_iter(&i); t; t = task_iter(&i)) {
        if (!oom_killable(t)) continue;
        if (!best || t->mm->mem_pages > best->mm->mem_pages) best = t;
    }
    return best;
}

/* The trigger, called where a user fault could not get a frame.  Returns
 * true when a victim was signalled (the caller still refuses the fault: the
 * frames are not back yet), false when nothing could be done about it.
 *
 * The scan and the signal are not one critical section: between them the
 * victim may exit and its slot be recycled, which is exactly the window
 * sys_kill() already has (send_signal() rechecks T_UNUSED, and a slot
 * recycled in between takes the signal -- the price of not holding the
 * task-table lock across a wakeup that may enqueue). */
bool oom_kill_largest(void)
{
    if (__atomic_load_n(&oom_killed, __ATOMIC_RELAXED)) return false;

    struct task *v = oom_select_victim();
    if (!v) return false;

    __atomic_store_n(&oom_killed, true, __ATOMIC_RELAXED);
    kprintf("[oom] frame allocation failed: killing pid %u (%s), %lu pages\n",
            (unsigned)v->pid, v->name, v->mm->mem_pages);
    send_signal(v, SIGKILL);
    return true;
}
