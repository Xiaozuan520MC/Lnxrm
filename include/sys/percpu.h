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

#pragma once
#include <types.h>
#include <sys/spinlock.h>
#include <sys/sched.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PCP_ORDERS 3  /* orders 0..2 */
#define PCACHE_N 32   /* widest stash; caps below it are smaller */

struct cpu_info {
    u64 entry_stack_top; /* top of the ring3->ring0 entry stack; always the
                          * value tss_set_rsp0() just gave TSS.rsp0, so a
                          * `syscall` builds its frame exactly where the
                          * `int 0x80` gate would have.  0 until the first
                          * switch_to(), which is also when ring 3 first
                          * becomes reachable. */
    u64 entry_scratch;   /* SYSCALL-entry scratch: the user RSP, parked here
                          * across the stack switch (SYSCALL saves nothing
                          * and every GPR is already spoken for by the
                          * frame).  Same idea as Linux's TSS.sp2. */

    u32 id;       /* logical CPU id */
    u32 apic_id;  /* APIC ID */
    bool started; /* true once AP is online */
    bool bsp;     /* true for the bootstrap processor */

    struct task *_current; /* current running task on this CPU */
    struct task *idle;     /* this CPU's idle task (never on a runqueue) */
    struct task runq_head; /* per-CPU run queue sentinel */
    spinlock_t rq_lock;    /* protects THIS queue; no global runqueue lock */
    u32 nr_running;        /* queued tasks (atomic, advisory reads) */


    volatile bool need_resched; /* per-CPU reschedule flag */

    u32 spin_depth;
    u32 lock_pad;

    u32 preempt_count;
    u32 preempt_pad;

    u64 wait_lock; /* address of the lock this CPU is spinning on, 0 if none */

    volatile u32 tlb_req;
    volatile u32 tlb_ack;

    struct task *switch_prev;

    u64 ticks[3];

    u64 spin_fast;
    u64 spin_slow;
    u64 mutex_lock;
    u64 mutex_slow;

    u64 blk_reads;
    u64 blk_writes;

    u64 preempt_deferred;
    u64 preempt_kernel;

    u64 pcache[PCP_ORDERS][PCACHE_N]; /* frame stash, one row per order */
    u8 pcache_n[PCP_ORDERS];          /* frames currently stashed */
};

#define CPU_TICK_USER 0
#define CPU_TICK_SYS  1
#define CPU_TICK_IDLE 2

/* GS-relative per-CPU struct. Size must be a power of 2 for easy addressing. */
#define CPU_DATA_SIZE 4096

struct cpu_info *this_cpu_data(void);

/* ---- preemption control */
static inline void preempt_disable(void)
{
    struct cpu_info *ci = this_cpu_data();
    if (ci) ci->preempt_count++;
}

static inline void preempt_enable(void)
{
    struct cpu_info *ci = this_cpu_data();
    if (ci && ci->preempt_count) ci->preempt_count--;
}

static inline bool preemptible(void)
{
    struct cpu_info *ci = this_cpu_data();
    return !ci || !ci->preempt_count;
}

/* Read-only views for aggregation (/proc/lockstat, /proc/stat). */
u32 smp_online_count(void);
struct cpu_info *cpu_info_at(u32 id);
void cpu_set_gs_base(u64 base);
void cpu_init_percpu(u32 cpu_id, u32 apic_id);

extern struct cpu_info cpu_table[MAX_CPUS];

#ifdef __cplusplus
}
#endif
