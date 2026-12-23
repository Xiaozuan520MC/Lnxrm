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

#include <sys/kthread.h>
#include <sys/sched.h>
#include <console.h>
#include <mm/mm.h>

extern void glue_first_kernel(void);

struct kthread {
    struct task *task;
    void (*fn)(void *);
    void *arg;
    volatile int stop;   /* kthread_stop() asked for the thread to finish */
    volatile int exited; /* the trampoline is past fn(): `k` may be freed */
    char name[TASK_NAME_LEN];
};

void kthread_entry(void) __attribute__((noreturn));
void kthread_entry(void)
{
    struct task *me = current;
    struct kthread *k = me ? (struct kthread *)me->kthread : NULL;

    __asm__ volatile("sti" ::: "memory");
    if (k) {
        k->fn(k->arg);
        me->kthread = NULL;
        k->exited = 1;
    }
    sys_exit(0);
}

struct kthread *kthread_run(void (*fn)(void *), void *arg, const char *name)
{
    if (!fn) return NULL;

    struct kthread *k = kmalloc(sizeof(*k));
    if (!k) return NULL;
    memset(k, 0, sizeof(*k));
    k->fn = fn;
    k->arg = arg;
    if (name) {
        for (u32 i = 0; i < TASK_NAME_LEN - 1 && name[i]; i++) k->name[i] = name[i];
    }

    struct task *t = task_alloc_slot();
    if (!t) {
        kfree(k);
        return NULL;
    }
    char *ks = kstack_alloc();
    if (!ks) {
        task_free_slot(t);
        kfree(k);
        return NULL;
    }

    t->kstack = ks;
    t->kstack_top = ks + KSTACK_SIZE;
    t->pid = next_pid();
    t->tgid = t->pid; /* its own thread group: nothing can wait for it */
    t->parent_pid = 0;
    t->parent_gen = 0;
    for (u32 i = 0; i < TASK_NAME_LEN; i++) t->name[i] = k->name[i];
    /* Kernel threads hold no user memory: kxld is the tier that says so. */
    t->cred.kind = CRED_KXLD;
    t->cred.uid = CRED_UID_PRIV;
    t->cred.ruid = CRED_UID_PRIV;
    t->cred.suid = CRED_UID_PRIV;
    t->cred.umask = 022;
    kthread_resources(t);
    t->kthread = k;
    t->state = T_RUNNABLE;
    t->cpu_id = (u32)-1;
    t->rq_cpu = -1;
    t->signal_pending = 0;
    t->sig_blocked = 0;
    t->ustack_lo = 0;

    u64 *sp = (u64 *)t->kstack_top;
    *--sp = (u64)(uptr)&glue_first_kernel;
    for (int i = 0; i < 6; i++) *--sp = 0;
    t->ctx.sp = (u64)(uptr)sp;

    k->task = t;
    runqueue_add(t);
    return k;
}

void kthread_stop(struct kthread *k)
{
    if (!k) return;
    k->stop = 1;
    if (k->task) sched_wake_task(k->task);

    for (int i = 0; i < 5000 && !k->exited; i++) sys_nanosleep(1000000, NULL);
    if (!k->exited) {
        kprintf("[kthread] %s did not stop\n", k->name);
        return;
    }
    kfree(k);
}

bool kthread_should_stop(void)
{
    struct kthread *k = current ? (struct kthread *)current->kthread : NULL;
    return k && k->stop;
}
