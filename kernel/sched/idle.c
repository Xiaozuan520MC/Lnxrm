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
#include <sys/kthread.h>
#include <console.h>
#include <cpu.h>
#include <mm/mm.h>
#include <fs/disk.h>
#include <internal/sched_internal.h>

static struct mm_struct kernel_mm;

static struct files_struct kernel_files;
static struct fs_struct kernel_fs;
static struct sighand kernel_sig;
void sched_init(void)
{
    u64 flags;
    spin_lock_irqsave(&task_table_lock, &flags);
    memset(task_table, 0, sizeof(task_table));
    for (int i = 0; i < NR_TASKS; i++) {
        task_table[i].rq_cpu = -1; /* memset would leave 0 == "CPU 0"! */
        task_table[i].cpu_id = -1;
    }
    spin_unlock_irqrestore(&task_table_lock, flags);

    struct cpu_info *bsp = this_cpu_data();
    bsp->id = 0;
    bsp->bsp = true;
    bsp->started = true;
    bsp->need_resched = false;

    struct task *idle = &task_table[0];
    idle->pid = 0;
    strcpy(idle->name, "idle");
    idle->state = T_RUNNING;
    idle->cpu_id = 0;
    idle->rq_cpu = -1;
    kernel_mm.refcnt = 1;
    kernel_mm.pml4 = master_pml4_phys();
    idle->mm = &kernel_mm;
    /* the kernel's own resource set: never put, never reaped (see above). */
    kernel_files.refcnt = 1;
    kernel_fs.refcnt = 1;
    strcpy(kernel_fs.cwd, "/");
    kernel_sig.refcnt = 1;
    idle->files = &kernel_files;
    idle->fs = &kernel_fs;
    idle->sig = &kernel_sig;
    idle->cred.kind = CRED_KXLD;
    idle->cred.uid = CRED_UID_PRIV;
    idle->cred.ruid = CRED_UID_PRIV;
    idle->cred.suid = CRED_UID_PRIV;
    idle->cred.umask = 022;

    bsp->idle = idle;
    bsp->_current = idle;

    cpu_set_gs_base((u64)bsp);

    kprintf("[sched] task table %d slots, BSP idle ready\n", NR_TASKS);
}

void kthread_resources(struct task *t)
{
    __atomic_add_fetch(&kernel_mm.refcnt, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&kernel_files.refcnt, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&kernel_fs.refcnt, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&kernel_sig.refcnt, 1, __ATOMIC_RELAXED);
    t->mm = &kernel_mm;
    t->files = &kernel_files;
    t->fs = &kernel_fs;
    t->sig = &kernel_sig;
}

struct mm_struct *kernel_mm_ptr(void)
{ return &kernel_mm; }

/* Create a fresh idle task for the given CPU. Never enqueued. */struct task *sched_create_idle(int cpu_id)
{
    u64 flags;
    struct task *t = NULL;
    spin_lock_irqsave(&task_table_lock, &flags);
    for (int i = (cpu_id == 0 ? 0 : 1); i < NR_TASKS; i++) {
        if (task_table[i].state == T_UNUSED) {
            task_table[i].state = T_EMBRYO;
            t = &task_table[i];
            break;
        }
    }
    spin_unlock_irqrestore(&task_table_lock, flags);
    if (!t) return NULL;

    t->pid = 0;
    if (cpu_id == 0)
        strcpy(t->name, "idle");
    else {
        t->name[0] = 'a';
        t->name[1] = 'p';
        t->name[2] = (char)('0' + cpu_id);
        t->name[3] = 0;
    }
    t->state = T_RUNNING;
    t->cpu_id = cpu_id;
    t->rq_cpu = -1;
    t->rq_next = NULL;
    t->con_next = NULL;
    t->parent_pid = 0; /* an idle task has no parent */
    t->parent_gen = 0;
    t->user_fs = 0;
    t->user_gs = 0;
    t->kstack = NULL;
    t->kstack_top = NULL;
    t->mm = &kernel_mm;
    t->files = &kernel_files;
    t->fs = &kernel_fs;
    t->sig = &kernel_sig;
    t->ctx.sp = 0; /* filled by first swtch() away from this idle */
    t->cred.kind = CRED_KXLD;
    t->cred.uid = CRED_UID_PRIV;
    t->cred.ruid = CRED_UID_PRIV;
    t->cred.suid = CRED_UID_PRIV;
    t->cred.umask = 022;
    return t;
}
void idle_loop(void)
{
    for (;;) {
        reclaim_threads_start();
        blk_cache_kick();
        sched_pull_one();
        schedule();
        __asm__ volatile("sti; hlt");
    }
}
