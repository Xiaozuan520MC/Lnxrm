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

/* spinlock: busy-wait mutual exclusion for SMP.  Split out of sched.c
 * (Linux keeps this in kernel/locking/).  The irqsave variant is the
 * default: these locks can be taken from interrupt context. */
#include <sys/spinlock.h>
#include <sys/sched.h>
#include <sys/percpu.h>

/* ---- spinlock: busy-wait mutual exclusion for SMP ------------------------
 * Lives here rather than in a file of its own because this kernel's spinlocks
 * exist *for* the scheduler -- the per-CPU run queue locks are the reason
 * they have to be irqsave at all -- and a twenty-line primitive did not
 * merit a translation unit.  Reference: Linux kernel/locking/spinlock.c.
 *
 * The irqsave variant is the default: these locks can be taken from
 * interrupt context (handlers print, the tick calls the scheduler), so a
 * lock held with interrupts on would self-deadlock when the same CPU
 * re-enters it from an IRQ.  Sleepable FS mutation locks are `struct mutex`
 * (kernel/sched/wait.c) and never spin.  Static initialization goes through
 * SPINLOCK_INIT. */
void spin_lock_irqsave(spinlock_t *l, u64 *flags)
{
    u64 fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl));
    *flags = fl;
    struct cpu_info *ci = this_cpu_data();
    if (__sync_lock_test_and_set(&l->locked, 1)) {
        /* Contended: one counter bump, then spin with PAUSE so the
         * hyperthread does not starve the lock holder's store. */
        if (ci) ci->spin_slow++;
        while (__sync_lock_test_and_set(&l->locked, 1))
            __asm__ volatile("pause");
    } else if (ci) {
        ci->spin_fast++;
    }
    __sync_synchronize();
    /* spin_depth is the only witness schedule()/mutex_lock() have that a
     * raw lock is held.  A NULL per-CPU pointer means the GS base is not
     * installed yet (early boot); nothing there can schedule. */
    if (ci) ci->spin_depth++;
}

void spin_unlock_irqrestore(spinlock_t *l, u64 flags)
{
    struct cpu_info *ci = this_cpu_data();
    if (ci && ci->spin_depth) ci->spin_depth--;
    __sync_synchronize();
    __sync_lock_release(&l->locked);
    __asm__ volatile("push %0; popfq" ::"r"(flags) : "memory");
}

/* (panic side door): a panic that fires while holding this very lock
 * must still be able to reach `hlt`, so the panic path acquires without
 * ever waiting.  On denial interrupts are restored and nothing changes. */
bool spin_trylock_irqsave(spinlock_t *l, u64 *flags)
{
    u64 fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl));
    *flags = fl;
    if (__sync_lock_test_and_set(&l->locked, 1)) {
        __asm__ volatile("push %0; popfq" ::"r"(fl) : "memory");
        return false;
    }
    __sync_synchronize();
    struct cpu_info *ci = this_cpu_data();
    if (ci) ci->spin_depth++;
    return true;
}
