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

/* The scheduler's boot side and its idle context: sched_init(),
 * sched_create_idle() and idle_loop().  Split out of sched.c. */
#include <sys/sched.h>
#include <sys/percpu.h>
#include <sys/spinlock.h>
#include <console.h>
#include <cpu.h>
#include <mm/mm.h>
#include <fs/disk.h>
#include <internal/sched_internal.h>

/* Every idle task parks on the kernel master table and owns no user memory,
 * so they all share this one mm.  It is never put: an idle is never reaped,
 * and the master page table is not an mm_put()'s to destroy (pml4 == 0 means
 * exactly that to mm_put).  pml4 is filled in at sched_init time. */
static struct mm_struct kernel_mm;

/* The kernel's own execution contexts are tasks too.  KTEST runs the whole
 * self-test suite on the BSP idle before the first user process exists, and
 * those cases use descriptors, the cwd and signal dispositions like any other
 * code -- so an idle carries a static set of the same resources, handed out
 * once here and never put (an idle never exits).  Otherwise current->files
 * would be NULL for the one context that cannot fork one. */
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

    /* init BSP per-cpu data */
    struct cpu_info *bsp = this_cpu_data();
    bsp->id = 0;
    bsp->bsp = true;
    bsp->started = true;
    bsp->need_resched = false;

    /* set up idle task (pid 0) in task_table */
    struct task *idle = &task_table[0];
    idle->pid = 0;
    strcpy(idle->name, "idle");
    idle->state = T_RUNNING;
    idle->cpu_id = 0;
    idle->rq_cpu = -1;
    /* Idle must map the kernel PML4: switch_to() compares the incoming
     * mm->pml4 against the live CR3 whenever it changes tasks, and a zero CR3
     * would triple-fault the moment we park on idle. */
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
    /* idle guards kernel integrity -- highest tier, and it never
     * makes a syscall (syscall_entry BUG_ONs on kxld). */
    idle->cred.kind = CRED_KXLD;
    idle->cred.uid = CRED_UID_PRIV;
    idle->cred.ruid = CRED_UID_PRIV;
    idle->cred.suid = CRED_UID_PRIV;
    idle->cred.umask = 022;

    /* BSP current = idle; expose it to preferred_cpu()/AP bring-up. */
    bsp->idle = idle;
    bsp->_current = idle;

    /* set GS base for BSP */
    cpu_set_gs_base((u64)bsp);

    kprintf("[sched] task table %d slots, BSP idle ready\n", NR_TASKS);
}

/* Create a fresh idle task for the given CPU. Never enqueued. */
struct task *sched_create_idle(int cpu_id)
{
    u64 flags;
    struct task *t = NULL;
    spin_lock_irqsave(&task_table_lock, &flags);
    /* index 0 is the BSP idle; AP idles start at 1 */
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
        /* "apN" — short enough for TASK_NAME_LEN */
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
    /* and no segment bases either.  This slot was claimed straight
     * straight from the table rather than through task_alloc_slot(), so it
     * may be carrying a dead occupant's -- and switch_to() installs whichever
     * pair it finds on every switch to an idle task.  An idle never returns
     * to ring 3, but the MSRs it parks there must still be this task's own
     * (which is to say: none). */
    t->user_fs = 0;
    t->user_gs = 0;
    t->kstack = NULL;
    t->kstack_top = NULL;
    /* Same justification as BSP idle: switch_to may load this as CR3.  The
     * shared kernel mm already carries the master table (sched_init), and the
     * shared kernel resource set keeps descriptor/cwd/signal state valid if
     * an AP ever runs kernel code that wants them. */
    t->mm = &kernel_mm;
    t->files = &kernel_files;
    t->fs = &kernel_fs;
    t->sig = &kernel_sig;
    t->ctx.sp = 0; /* filled by first swtch() away from this idle */
    /* every per-CPU idle is kxld, the kernel-protecting tier. */
    t->cred.kind = CRED_KXLD;
    t->cred.uid = CRED_UID_PRIV;
    t->cred.ruid = CRED_UID_PRIV;
    t->cred.suid = CRED_UID_PRIV;
    t->cred.umask = 022;
    return t;
}
/* Entered from start_kernel on the BSP (and, after the first switch
 * away, whenever the BSP idle is scheduled back in). Never returns.
 *
 * the idle loop is also where the timer's armed block-cache writeback
 * runs.  It has to happen in a context with interrupts enabled, and this is
 * the one the kernel always returns to; the tick itself only sets a flag, so
 * no device transfer is ever started from an IRQ handler. */
void idle_loop(void)
{
    for (;;) {
        blk_cache_kick();
        /* Nothing queued here: take one from the busiest peer before
         * parking, so an idle CPU drains a backlog instead of sleeping
         * through it. */
        sched_pull_one();
        schedule();
        __asm__ volatile("sti; hlt");
    }
}
