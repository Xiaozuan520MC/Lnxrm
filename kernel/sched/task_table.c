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
#include <sys/percpu.h>
#include <sys/spinlock.h>
#include <console.h>
#include <cpu.h> /* jiffies */
#include <mm/mm.h>
#include <internal/sched_internal.h>

struct task task_table[NR_TASKS];
static u32 task_generation_counter;
spinlock_t task_table_lock = SPINLOCK_INIT;
struct task *task_find_by_pml4(u64 pml4)
{
    if (!pml4) return NULL;
    for (int i = 0; i < NR_TASKS; i++) {
        struct task *t = &task_table[i];
        if (t->state != T_UNUSED && t->mm->pml4 == pml4) return t;
    }
    return NULL;
}
struct task *task_alloc_slot(void)
{
    for (;;) {
        u64 flags;
        struct task *t = NULL, *corpse = NULL;
        spin_lock_irqsave(&task_table_lock, &flags);
        for (int i = 1; i < NR_TASKS; i++) {
            if (task_table[i].state == T_UNUSED) {
                task_table[i].state = T_EMBRYO;
                task_table[i].pid = 0; /* drop the old pid NOW: until the
                  * caller assigns a fresh one, find_task(old_pid) must not
                  * match this half-built task. Every caller assigns its own
                  * pid right after alloc (fork/spawn/idle). */
                task_table[i].generation = ++task_generation_counter;
                task_table[i].parent_pid = 0;
                task_table[i].parent_gen = 0;
                task_table[i].con_next = NULL;
                task_table[i].rq_cpu = -1;
                task_table[i].rq_next = NULL;
                task_table[i].cpu_id = -1;
                task_table[i].last_cpu = 0;
                task_table[i].cpus_allowed = 0; /* any online CPU */
                task_table[i].user_fs = 0;
                task_table[i].user_gs = 0;
                task_table[i].signal_pending = 0;
                task_table[i].sig_blocked = 0;
                task_table[i].sig_saved_blocked = 0;
                task_table[i].sig_in_handler = false;
                task_table[i].no_signal_wake = false;
                memset(&task_table[i].saved_tf, 0, sizeof(task_table[i].saved_tf));
                task_table[i].sig_fault_rip = 0;
                task_table[i].cred.kind = CRED_USER;
                task_table[i].cred.uid = CRED_UID_USER;
                task_table[i].cred.ruid = CRED_UID_USER;
                task_table[i].cred.suid = CRED_UID_USER;
                task_table[i].cred.gid = CRED_UID_USER;
                task_table[i].cred.rgid = CRED_UID_USER;
                task_table[i].cred.sgid = CRED_UID_USER;
                task_table[i].cred.ngroups = 0;
                task_table[i].cred.umask = 022;
                task_table[i].ustack_lo = 0;
                task_table[i].tgid = 0;
                task_table[i].clear_child_tid = 0;
                task_table[i].mm = NULL;
                task_table[i].files = NULL;
                task_table[i].fs = NULL;
                task_table[i].sig = NULL;
                task_table[i].cmdline[0] = 0;
                task_table[i].exe[0] = 0;
                task_table[i].cmdline_len = 0;
                task_table[i].start_jiffies = jiffies;
                task_table[i].utime_ticks = 0;
                task_table[i].stime_ticks = 0;
                task_table[i].nvcsw = 0;
                task_table[i].nivcsw = 0;
                t = &task_table[i];
                break;
            }
        }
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
