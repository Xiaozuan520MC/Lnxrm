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
#include <sys/kthread.h>
#include <mm/mm.h>
#include <console.h>

static bool oom_killed;

void oom_frame_granted(void)
{
    __atomic_store_n(&oom_killed, false, __ATOMIC_RELAXED);
}

static bool oom_killable(const struct task *t)
{
    if (t->pid <= 1) return false;                 /* idle (0) and init (1) */
    if (t->cred.kind == CRED_KXLD) return false;   /* kernel threads */
    if (t->mm == kernel_mm_ptr()) return false;
    if (t->state == T_EMBRYO || t->state == T_ZOMBIE) return false;
    if (t->signal_pending & (1ULL << SIGKILL)) return false; /* already dying */
    if (!t->mm || t->mm->mem_pages == 0) return false; /* nothing to reclaim */
    return true;
}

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

bool oom_kill_largest(void)
{
    if (__atomic_load_n(&oom_killed, __ATOMIC_RELAXED)) return false;

    struct task *v = oom_select_victim();
    if (!v) return false;

    __atomic_store_n(&oom_killed, true, __ATOMIC_RELAXED);
    kprintf("[oom] frame allocation failed: killing pid %u (%s), %lu pages\n",
            (unsigned)v->pid, v->name, v->mm->mem_pages);
    extern bool diag;
    if (diag)
        kprintf("[oom] free=%lu KiB buddy0=%lu anon=%u file=%u\n",
                (unsigned long)(pmm_free_bytes() / 1024),
                (unsigned long)pmm_order_free(0),
                (unsigned)lru_anon_pages(), (unsigned)lru_file_pages());
    send_signal(v, SIGKILL);
    return true;
}
