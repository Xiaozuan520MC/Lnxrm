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

/* The task table: slot allocation, recycling and pid/generation lookup.
 * Split out of sched.c (Linux keeps the pid map in kernel/pid.c). */
#include <sys/sched.h>
#include <sys/percpu.h>
#include <sys/spinlock.h>
#include <console.h>
#include <cpu.h> /* jiffies */
#include <mm/mm.h>
#include <internal/sched_internal.h>

struct task task_table[NR_TASKS];
/* one monotonic generation handed out on every slot claim, guarded by
 * task_table_lock.  It is global rather than per-slot on purpose: two *live*
 * slots may both be on their first occupant (generation 1 each), and only a
 * value no other slot can hold makes a stale (pid, gen) reference unambiguous
 * even after pid_counter wraps. */
static u32 task_generation_counter;
/* Guards task_table allocation state (T_UNUSED <-> in-use). */
spinlock_t task_table_lock = SPINLOCK_INIT;
/* Diagnostic only: which LIVE task, if any, owns address-space root `pml4`.
 * The #PF report calls this when CR3 != current->mm->pml4: an owner means the
 * CPU is paging with another task's (still valid) tables, no owner means
 * the root was destroyed -- execve frees the old pml4 -- and its frame has
 * been recycled, so the CPU is walking garbage.  Walks the whole table on
 * purpose: this only runs from the exception path. */
struct task *task_find_by_pml4(u64 pml4)
{
    if (!pml4) return NULL;
    for (int i = 0; i < NR_TASKS; i++) {
        struct task *t = &task_table[i];
        if (t->state != T_UNUSED && t->mm->pml4 == pml4) return t;
    }
    return NULL;
}
/* ---- task table helpers used by task.c ---- */
struct task *task_alloc_slot(void)
{
    for (;;) {
        u64 flags;
        struct task *t = NULL, *corpse = NULL;
        spin_lock_irqsave(&task_table_lock, &flags);
        for (int i = 1; i < NR_TASKS; i++) {
            if (task_table[i].state == T_UNUSED) {
                /* Claim immediately so a concurrent alloc cannot hand out
                 * the same slot. Caller may overwrite state to T_EMBRYO. */
                task_table[i].state = T_EMBRYO;
                task_table[i].pid = 0; /* drop the old pid NOW: until the
                  * caller assigns a fresh one, find_task(old_pid) must not
                  * match this half-built task. Every caller assigns its own
                  * pid right after alloc (fork/spawn/idle). */
                /* this claim is a NEW incarnation -- and none of the
                 * previous occupant's links may survive it.  parent is cleared
                 * here (not only where a caller remembers to set it) because
                 * kernel_spawn never assigned one: without this line a recycled
                 * slot would hand init the dead occupant's parent. */
                task_table[i].generation = ++task_generation_counter;
                task_table[i].parent_pid = 0;
                task_table[i].parent_gen = 0;
                task_table[i].con_next = NULL;
                task_table[i].rq_cpu = -1;
                task_table[i].rq_next = NULL;
                task_table[i].cpu_id = -1;
                task_table[i].last_cpu = 0;
                task_table[i].cpus_allowed = 0; /* any online CPU */
                /* and never the previous occupant's ring-3 segment
                 * bases -- switch_to() reinstalls them from here on every
                 * switch, so a recycled slot must start at "no base set". */
                task_table[i].user_fs = 0;
                task_table[i].user_gs = 0;
                /* Slots are reused without being cleared, so a recycled task
                 * must not inherit the previous occupant's signal state. */
                task_table[i].signal_pending = 0;
                task_table[i].sig_blocked = 0;
                task_table[i].sig_saved_blocked = 0;
                task_table[i].sig_in_handler = false;
                task_table[i].no_signal_wake = false;
                memset(&task_table[i].saved_tf, 0, sizeof(task_table[i].saved_tf));
                task_table[i].sig_fault_rip = 0;
                /* ...and never the previous occupant's working directory:
                 * every task starts at "/" (sys_chdir is the only writer
                 * of this field).  fs_alloc() below hands it a fresh one. */
                /* recycled slots start unprivileged. Callers that
                 * know better overwrite this at once (fork inherits, spawn
                 * is root, idle is kxld) -- but a slot must never hand a
                 * fresh task the previous occupant's tier. */
                task_table[i].cred.kind = CRED_USER;
                task_table[i].cred.uid = CRED_UID_USER;
                task_table[i].cred.ruid = CRED_UID_USER;
                task_table[i].cred.suid = CRED_UID_USER;
                task_table[i].cred.gid = CRED_UID_USER;
                task_table[i].cred.rgid = CRED_UID_USER;
                task_table[i].cred.sgid = CRED_UID_USER;
                task_table[i].cred.ngroups = 0;
                task_table[i].cred.umask = 022;
                /* and never the previous occupant's stack watermark --
                 * a stale non-zero value would let a fresh task "grow" a stack
                 * it never mapped.  0 means "no stack tracked", so every growth
                 * attempt declines until exec/spawn/fork sets it. */
                task_table[i].ustack_lo = 0;
                /* A fresh slot is its own thread group until fork/spawn says
                 * otherwise, and it was cloned with no clear-tid word. */
                task_table[i].tgid = 0;
                task_table[i].clear_child_tid = 0;
                /* ...nor its process resources.  task_free_slot() put them
                 * before the slot came back here, so this is the belt to that
                 * pair of braces: a fresh task owns nothing until fork/spawn
                 * allocates (or clone shares) something. */
                task_table[i].mm = NULL;
                task_table[i].files = NULL;
                task_table[i].fs = NULL;
                task_table[i].sig = NULL;
                /* /proc accounting: no image, no argv, no time.  The two
                 * text buffers are cleared because a recycled slot would
                 * otherwise report the previous occupant's command line. */
                task_table[i].cmdline[0] = 0;
                task_table[i].exe[0] = 0;
                task_table[i].cmdline_len = 0;
                task_table[i].start_jiffies = jiffies;
                task_table[i].utime_ticks = 0;
                task_table[i].stime_ticks = 0;
                task_table[i].nvcsw = 0;
                t = &task_table[i];
                break;
            }
        }
        /* Reclaiming an unreapable corpse is a SECOND pass, taken only when
         * the first one found no free slot.  Claiming it inside the first
         * scan would leave the slot marked T_EMBRYO forever whenever a
         * later index turns out to be free: the scan breaks out with `t`,
         * returns that slot, and the claimed corpse is never freed.  A
         * zombie carrying the no-adopter marker (0,0) can never be reaped
         * by any waiter, so under slot pressure one is reclaimed instead
         * of answering NULL.  Claim it inside the lock so a concurrent
         * alloc cannot free the same corpse twice.  cpu_id must already be
         * -1: a zombie that has not completed its final switch still owns
         * its kernel stack (switch_finish has not run on the CPU that took
         * over from it). */
        if (!t) {
            for (int i = 1; i < NR_TASKS; i++) {
                if (task_table[i].state == T_ZOMBIE &&
                    task_table[i].parent_pid == 0 &&
                    task_table[i].parent_gen == 0 &&
                    task_table[i].cpu_id == (u32)-1) {
                    task_table[i].state = T_EMBRYO;
                    corpse = &task_table[i];
                    break;
                }
            }
        }
        spin_unlock_irqrestore(&task_table_lock, flags);
        if (t) return t;
        if (!corpse) return NULL;
        kstack_free_off_cpu(corpse);
        corpse->kstack = NULL;
        /* An unreapable corpse (no adopter) is being reclaimed under slot
         * pressure: its resources go with it, by the same last-put rule a
         * reaped zombie follows. */
        mm_put(corpse->mm);
        corpse->mm = NULL;
        files_put(corpse->files);
        corpse->files = NULL;
        fs_put(corpse->fs);
        corpse->fs = NULL;
        sig_put(corpse->sig);
        corpse->sig = NULL;
        task_free_slot(corpse);
    }
}

void task_free_slot(struct task *t)
{
    if (!t) return;
    u64 flags;
    spin_lock_irqsave(&task_table_lock, &flags);
    /* Belt-and-suspenders: never free a task still linked on a queue. */
    if (t->rq_cpu != -1) {
        spin_unlock_irqrestore(&task_table_lock, flags);
        runqueue_remove(t);
        spin_lock_irqsave(&task_table_lock, &flags);
    }
    t->state = T_UNUSED;
    t->cpu_id = -1;
    t->rq_cpu = -1;
    t->rq_next = NULL;
    /* leave the table with no parent link naming the incarnation just
     * released.  sys_exit reparents orphans to init *before* a task can turn
     * into a zombie, so this normally finds nothing -- which is the point:
     * it turns "every caller remembered to reparent first" into a property of
     * the free itself.  A child found here would resolve its parent to NULL,
     * be invisible to init's waitpid, and its zombie would never be reaped. */
    struct task *init_t = NULL;
    for (int i = 0; i < NR_TASKS; i++)
        if (task_table[i].state != T_UNUSED && task_table[i].pid == 1)
            init_t = &task_table[i];
    for (int i = 0; i < NR_TASKS; i++) {
        struct task *c = &task_table[i];
        if (c == t || c->state == T_UNUSED) continue;
        if (c->parent_pid == t->pid && c->parent_gen == t->generation) {
            c->parent_pid = init_t ? init_t->pid : 0;
            c->parent_gen = init_t ? init_t->generation : 0;
        }
    }
    /* The process resources were put by the caller (reap / alloc) before the
     * slot came back: an mm or a descriptor table left here would be one
     * nobody owns.  Drop the pointers so a stale one can never be dereferenced
     * by the next occupant before fork/spawn installs its own. */
    t->mm = NULL;
    t->files = NULL;
    t->fs = NULL;
    t->sig = NULL;
    spin_unlock_irqrestore(&task_table_lock, flags);
}

struct task *find_task(u32 pid)
{
    u64 flags;
    struct task *t = NULL;
    /* Scan under the table lock: without it a concurrent
     * task_free_slot/task_alloc_slot can swap the slot mid-read (we
     * would observe pid from one occupant and state from the next).
     * The returned pointer is still racy afterwards — callers go
     * through send_signal's state recheck (kernel/sched/signal.c). */
    spin_lock_irqsave(&task_table_lock, &flags);
    for (int i = 0; i < NR_TASKS; i++) {
        if (task_table[i].state != T_UNUSED && task_table[i].pid == pid) {
            t = &task_table[i];
            break;
        }
    }
    spin_unlock_irqrestore(&task_table_lock, flags);
    return t;
}

/* the lookup a stale reference performs. find_task answers "whoever
 * holds this pid now", which is what kill()/waitpid() from user space mean; a
 * reference taken *against one incarnation* must also see that incarnation's
 * generation, or a recycled slot answers in someone else's name. */
struct task *find_task_gen(u32 pid, u32 gen)
{
    u64 flags;
    struct task *t = NULL;
    spin_lock_irqsave(&task_table_lock, &flags);
    for (int i = 0; i < NR_TASKS; i++) {
        if (task_table[i].state != T_UNUSED && task_table[i].pid == pid &&
            task_table[i].generation == gen) {
            t = &task_table[i];
            break;
        }
    }
    spin_unlock_irqrestore(&task_table_lock, flags);
    return t;
}

struct task *task_parent(struct task *t)
{
    if (!t || !t->parent_pid) return NULL;
    /* NULL when the slot was freed (state T_UNUSED) or claimed by a later
     * incarnation (generation differs) -- both mean "no parent to speak of"
     * rather than "a stranger wearing the old pid". */
    return find_task_gen(t->parent_pid, t->parent_gen);
}

struct task *task_iter(int *i)
{
    while (*i < NR_TASKS) {
        struct task *t = &task_table[(*i)++];
        if (t->state != T_UNUSED) return t;
    }
    return NULL;
}
