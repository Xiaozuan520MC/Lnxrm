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

#include <sys/spinlock.h>
#include <sys/sched.h>
#include <sys/percpu.h>
#include <console.h>

extern void ktlb_process_pending(void);

/* ---- spinlock: busy-wait mutual exclusion for SMP */
void spin_lock_irqsave(spinlock_t *l, u64 *flags)
{
    u64 fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl));
    *flags = fl;
    struct cpu_info *ci = this_cpu_data();
    if (__sync_lock_test_and_set(&l->locked, 1)) {
        u64 spins = 0;
        if (ci) {
            ci->spin_slow++;
            ci->wait_lock = (u64)l;
        }
        while (__sync_lock_test_and_set(&l->locked, 1)) {
            __asm__ volatile("pause");
            /* IF=0 spinner: drain a pending kernel-tlb broadcast so a peer
             * waiting for our ack inside a critical section cannot deadlock
             * against this spin (fork-storm fix, see tlb.c). */
            if (ci && (spins & 15) == 0) ktlb_process_pending();
            /* ~1-2 s of spinning: nobody will ever release this one */
            if (++spins == 40000000ULL && ci)
                console_raw_printf("[lock] cpu%u stuck on %#lx depth=%u", ci->id,
                                   (unsigned long)l, (unsigned)ci->spin_depth);
        }
        if (ci) ci->wait_lock = 0;
    } else if (ci) {
        ci->spin_fast++;
    }
    __sync_synchronize();
    if (ci) {
        ci->spin_depth++;
        ci->preempt_count++;
    }
}

void spin_unlock_irqrestore(spinlock_t *l, u64 flags)
{
    struct cpu_info *ci = this_cpu_data();
    if (ci && ci->spin_depth) ci->spin_depth--;
    if (ci && ci->preempt_count) ci->preempt_count--;
    __sync_synchronize();
    __sync_lock_release(&l->locked);
    __asm__ volatile("push %0; popfq" ::"r"(flags) : "memory");
}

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
    if (ci) {
        ci->spin_depth++;
        ci->preempt_count++;
    }
    return true;
}
