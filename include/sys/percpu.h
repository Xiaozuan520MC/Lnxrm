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

/* Per-CPU data: accessed via GS segment base. */
#pragma once
#include <types.h>
#include <sys/spinlock.h>
#include <sys/sched.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Per-CPU stash of free frames (PCP).  A small lock-free cache that keeps
 * the common allocation orders off the global buddy lock.  Only the owning
 * CPU touches its own slots, always with interrupts off (see pmm.c), so no
 * cross-CPU synchronisation is needed; the per-order caps live in pmm.c. */
#define PCP_ORDERS 3  /* orders 0..2 */
#define PCACHE_N 32   /* widest stash; caps below it are smaller */

struct cpu_info {
    /* SYSCALL entry (arch/x86_64/boot/entry64.S) reaches these two with a GS-relative
     * load and nothing else, so they come FIRST: their offsets are pinned
     * by _Static_assert in percpu.c, and putting them ahead of every other
     * member keeps them at 0 and 8 no matter how wide struct task (which
     * this struct embeds) ever grows.  A field inserted above them would
     * silently point entry_SYSCALL_64 at the wrong word. */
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

    /* Note: idle context/stack live in the idle TASK (task_table), not
     * here; each run queue is guarded by its OWN rq_lock (sched.c). */

    volatile bool need_resched; /* per-CPU reschedule flag */

    /* lockdep-lite: how many spinlocks this CPU currently holds.  Zero is
     * the only legal value at schedule()/mutex_lock(): either would block
     * while a raw lock is held, which is the deadlock class this kernel
     * cannot recover from.  IRQ nesting simply adds to the count. */
    u32 spin_depth;
    u32 lock_pad;

    /* TLB shootdown mailbox.  A sender (serialised by tlb.c's global lock)
     * bumps tlb_req, sends IPI_VECTOR_TLB and waits for tlb_ack to match;
     * the handler flushes its current address space and publishes the ack. */
    volatile u32 tlb_req;
    volatile u32 tlb_ack;

    /* The task this CPU last switched AWAY from (finish_task_switch seam).
     * switch_to() parks it here before swtch(); whichever task the switch
     * lands in -- a resumed one returning from its own swtch(), or a fresh
     * one entering glue_first -- calls switch_finish() to clear its
     * cpu_id.  That is what tells a reaper the outgoing kernel stack is no
     * longer in use.  Only the owning CPU reads or writes this. */
    struct task *switch_prev;

    /* Timer ticks charged to this CPU, split by what was interrupted:
     * ring 3 (user), ring 0 outside idle (system), idle.  nice is constant
     * 0 in this scheduler.  /proc/stat sums these into its cpu lines. */
    u64 ticks[3];

    /* P0 scalability instrumentation: how often this CPU acquired a lock
     * without waiting (fast) and how often it had to spin/park (slow).
     * Plain increments -- only the owning CPU touches them. */
    u64 spin_fast;
    u64 spin_slow;
    u64 mutex_lock;
    u64 mutex_slow;

    /* Block requests this CPU issued (/proc/iostat).  Atomic: a reader on
     * another CPU aggregates them. */
    u64 blk_reads;
    u64 blk_writes;

    u64 pcache[PCP_ORDERS][PCACHE_N]; /* frame stash, one row per order */
    u8 pcache_n[PCP_ORDERS];          /* frames currently stashed */
};

#define CPU_TICK_USER 0
#define CPU_TICK_SYS  1
#define CPU_TICK_IDLE 2

/* GS-relative per-CPU struct. Size must be a power of 2 for easy addressing. */
#define CPU_DATA_SIZE 4096

/* Read/write the per-CPU pointer via GS. */
struct cpu_info *this_cpu_data(void);
/* Read-only views for aggregation (/proc/lockstat, /proc/stat). */
u32 smp_online_count(void);
struct cpu_info *cpu_info_at(u32 id);
void cpu_set_gs_base(u64 base);
void cpu_init_percpu(u32 cpu_id, u32 apic_id);

/* All CPU info (indexed by logical id). */
extern struct cpu_info cpu_table[MAX_CPUS];

#ifdef __cplusplus
}
#endif
