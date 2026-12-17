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

/* Late self-tests: task-table bookkeeping.
 *
 * They run after sched_init() and before the first real process is spawned,
 * while the only occupied slot is the BSP idle task -- so slot claims and
 * recycling can be checked without racing a scheduler that is already
 * switching processes. */
#include <sys/ktest.h>
#include <sys/sched.h>
#include <sys/percpu.h>
#include <cpu.h> /* console_waiter_arm/disarm, input_push/pop */
#include <mm/mm.h>     /* vmm_new_user_aspace: a fabricated zombie must own a real aspace */

static void test_current_is_bsp_idle(void)
{
    struct task *cur = current;
    K_ASSERT(cur != NULL);
    K_EXPECT_EQ(cur->pid, 0); /* pid 0 is the idle task, no user process yet */
    K_EXPECT(cur->state == T_RUNNING || cur->state == T_RUNNABLE);
    K_EXPECT_EQ(cur->rq_cpu, (u64)-1); /* idle is never put on a runqueue */
    K_EXPECT(find_task(cur->pid) == cur); /* and it is findable by its pid */
}

static void test_slot_claim_and_recycle(void)
{
    struct task *a = task_alloc_slot();
    K_ASSERT(a != NULL);
    K_EXPECT_EQ(a->state, T_EMBRYO);
    K_EXPECT_EQ(a->rq_cpu, -1);
    /* cpu_id is a u32 that stores -1 for "not running anywhere" */
    K_EXPECT_EQ(a->cpu_id, (u32)-1);

    /* poison the signal state the way a live task would have it */
    a->signal_pending = 0xdeadbeefUL;
    a->sig_blocked = 0xdeadbeefUL;

    /* "claim immediately": a second alloc must never hand out the slot
     * that is still being filled in */
    struct task *b = task_alloc_slot();
    K_ASSERT(b != NULL);
    K_EXPECT(b != a);
    K_EXPECT_EQ(b->state, T_EMBRYO);

    task_free_slot(a);
    task_free_slot(b);
    K_EXPECT_EQ(a->state, T_UNUSED);
    K_EXPECT_EQ(b->state, T_UNUSED);

    /* a recycled slot must not inherit the previous owner's signals */
    struct task *c = task_alloc_slot();
    K_ASSERT(c != NULL);
    K_EXPECT_EQ(c->signal_pending, 0);
    K_EXPECT_EQ(c->sig_blocked, 0);
    K_EXPECT_EQ(c->sig_saved_blocked, 0);
    K_EXPECT_EQ(c->state, T_EMBRYO);
    task_free_slot(c);
}

static void test_find_task_misses_unused_pids(void)
{
    K_EXPECT(find_task(12345) == NULL);
    K_EXPECT(find_task(0x7ffffff0) == NULL);
}

static void test_task_table_wellformed(void)
{
    int seen = 0;
    int i = 0;
    for (struct task *t = task_iter(&i); t; t = task_iter(&i)) {
        /* only states the scheduler knows about */
        K_EXPECT(t->state >= T_UNUSED && t->state <= T_STOPPED);
        /* cpu_id is either "not running anywhere" (the u32 that holds -1)
         * or a valid CPU index */
        K_EXPECT((int)t->cpu_id == -1 || t->cpu_id < (u32)MAX_CPUS);
        seen++;
    }
    K_EXPECT(seen >= 1);       /* at least the BSP idle task */
    K_EXPECT(seen < NR_TASKS); /* and it did not swallow the whole table */
}

/* The scheduler's run queue is a FIFO: tail insertion, head pickup --
 * round-robin, not LIFO (closed ). This test pins the
 * contract documented in sched.c so a change to the placement policy has
 * to update the comment AND this test together. */
static void test_runqueue_is_fifo_round_robin(void)
{
    struct cpu_info *cpu = this_cpu_data();
    struct task *a = task_alloc_slot();
    struct task *b = task_alloc_slot();
    K_ASSERT(a && b);
    a->state = T_RUNNABLE;
    b->state = T_RUNNABLE;

    /* Snapshot the queue as it stands (ktest LATE runs with IF=0 and one
     * CPU, but the walk keeps the assertions positional instead of
     * assuming an empty queue). */
    struct task *before[NR_TASKS];
    int n_before = 0;
    for (struct task *t = cpu->runq_head.rq_next;
         t != &cpu->runq_head && n_before < NR_TASKS; t = t->rq_next)
        before[n_before++] = t;

    /* FIFO: a was enqueued first, so a sits ahead of b; b is the tail. */
    runqueue_add_local(a);
    runqueue_add_local(b);
    struct task *after[NR_TASKS + 2];
    int n_after = 0;
    for (struct task *t = cpu->runq_head.rq_next;
         t != &cpu->runq_head && n_after < NR_TASKS + 2; t = t->rq_next)
        after[n_after++] = t;
    K_EXPECT_EQ(n_after, n_before + 2);
    K_EXPECT_EQ(after[n_before], a);           /* first in -> first out */
    K_EXPECT_EQ(after[n_before + 1], b);       /* last in -> tail */
    K_EXPECT_EQ(b->rq_next, &cpu->runq_head); /* b closes the list */
    K_EXPECT_EQ(a->rq_cpu, (int)cpu->id);

    /* adding an already-queued task must be a no-op (no duplicate node) */
    runqueue_add_local(b);
    int n_dup = 0;
    for (struct task *t = cpu->runq_head.rq_next;
         t != &cpu->runq_head && n_dup < NR_TASKS + 2; t = t->rq_next)
        n_dup++;
    K_EXPECT_EQ(n_dup, n_before + 2);

    /* removal restores the "not queued" invariant and the queue behind it */
    runqueue_remove(a);
    K_EXPECT_EQ(a->rq_cpu, -1);
    K_EXPECT(a->rq_next == NULL);
    runqueue_remove(b);
    K_EXPECT_EQ(b->rq_cpu, -1);
    K_EXPECT_EQ(cpu->runq_head.rq_next,
                n_before ? before[0] : &cpu->runq_head); /* queue restored */

    task_free_slot(a);
    task_free_slot(b);
}

/* (pid, generation) names exactly one *incarnation*. pid alone is
 * unique only while pid_counter has not wrapped; the generation is what makes
 * a stale reference miss instead of answering in a stranger's name. */
static void test_generation_names_one_incarnation(void)
{
    struct task *a = task_alloc_slot();
    K_ASSERT(a != NULL);
    a->pid = 4242;
    u32 g = a->generation;
    K_EXPECT(g != 0);

    /* an exact (pid, gen) reference finds the live incarnation */
    K_EXPECT_EQ(find_task_gen(4242, g), a);
    K_EXPECT_EQ(find_task(4242), a);      /* pid-only: whoever holds it now */

    /* dead: neither lookup may answer */
    task_free_slot(a);
    K_EXPECT(find_task(4242) == NULL);
    K_EXPECT(find_task_gen(4242, g) == NULL);

    /* a fresh claim is a NEW incarnation -- generations never repeat (the
     * counter is monotonic), so even a wrap handing out 4242 again leaves the
     * old reference missing while the new one resolves. */
    struct task *b = task_alloc_slot();
    K_ASSERT(b != NULL);
    K_EXPECT(b->generation != g);
    b->pid = 4242;                        /* simulate pid_counter wrapping */
    K_EXPECT(find_task_gen(4242, g) == NULL);         /* stale ref: miss */
    K_EXPECT_EQ(find_task_gen(4242, b->generation), b); /* live ref: hit */
    K_EXPECT_EQ(find_task(4242), b);     /* pid-only now sees the new holder */
    task_free_slot(b);
}

/* the parent link names an incarnation, never a slot. Freeing
 * the parent must leave no child able to resolve it -- least of all to a later
 * occupant of the same slot wearing the same pid. */
static void test_parent_link_dies_with_incarnation(void)
{
    struct task *p = task_alloc_slot();
    struct task *c = task_alloc_slot();
    K_ASSERT(p && c);
    p->pid = 7001;
    c->pid = 7002;
    c->parent_pid = p->pid;               /* wired the way fork wires it */
    c->parent_gen = p->generation;
    K_EXPECT_EQ(task_parent(c), p);

    /* Free the parent. The free-time sweep must leave the child
     * pointing at nothing.  (No pid-1 task exists yet at KTEST_LATE, so
     * "reparent to init" lands on the no-parent case.) */
    u32 dead_gen = p->generation;
    task_free_slot(p);
    K_EXPECT(task_parent(c) == NULL);

    /* Recycle the slot with the SAME pid -- a pid_counter wrap.  The child
     * must not adopt the stranger: only the generation can tell them apart. */
    struct task *p2 = task_alloc_slot();
    K_ASSERT(p2 != NULL);
    p2->pid = 7001;                       /* same pid, new generation */
    K_EXPECT(p2->generation != dead_gen);
    c->parent_pid = 7001;                 /* point at the pid... */
    c->parent_gen = dead_gen;             /* ...of the DEAD incarnation */
    K_EXPECT(task_parent(c) == NULL);     /* the generation is what rejects it */
    c->parent_gen = p2->generation;       /* now: the live incarnation */
    K_EXPECT_EQ(task_parent(c), p2);

    task_free_slot(p2);
    task_free_slot(c);
}

/* one input byte wakes *every* blocked console reader: a second arm() must
 * not displace the first, and no waiter may be left to recover only on its
 * 1-jiffy timeout. */
static void test_multi_console_waiters_all_woken(void)
{
    struct task *a = task_alloc_slot();
    struct task *b = task_alloc_slot();
    K_ASSERT(a && b);
    a->pid = 8001;
    b->pid = 8002;
    a->state = T_SLEEPING;
    b->state = T_SLEEPING;

    console_waiter_arm(a);
    console_waiter_arm(b);   /* must NOT displace a */

    input_push('x');         /* a single byte */

    /* both readers wake; neither is left waiting on its timeout */
    K_EXPECT_EQ(a->state, T_RUNNABLE);
    K_EXPECT_EQ(b->state, T_RUNNABLE);

    /* cleanup: disarm is a no-op (input_push emptied the list), task_free_slot
     * unlinks them from the runqueue input_push just put them on, and the byte
     * is drained so it cannot leak into a later test. */
    console_waiter_disarm(a);
    console_waiter_disarm(b);
    task_free_slot(a);
    task_free_slot(b);
    K_EXPECT_EQ(input_pop(), (int)'x');
}

/* a zombie wearing the no-adopter marker (parent 0,0) has no waiter
 * left in the whole system, so task_alloc_slot must reclaim it under slot
 * pressure instead of answering NULL -- while a zombie whose parent link
 * still names a pid is its parent's to reap, never the kernel's. */
static void test_slot_pressure_reclaims_ownerless_zombie(void)
{
    struct task *held[NR_TASKS];
    int n = 0;
    for (;;) {
        struct task *t = task_alloc_slot();
        if (!t) break;
        t->state = T_RUNNABLE; /* live, so the sweep below must skip it */
        held[n++] = t;
    }
    K_ASSERT(n > 0);
    K_EXPECT(task_alloc_slot() == NULL); /* pinned: full really is full */

    /* one corpse: die with the (0,0) marker only a dying init / free sweep
     * can write, and hand it a real aspace the reclaim has to tear down.
     * The aspace lives in an mm object, so the corpse owns one -- its
     * mm_put() is exactly what destroys this root. */
    held[0]->mm = mm_alloc();
    K_ASSERT(held[0]->mm != NULL);
    held[0]->mm->pml4 = vmm_new_user_aspace();
    K_ASSERT(held[0]->mm->pml4 != 0);
    held[0]->state = T_ZOMBIE;
    struct task *fresh = task_alloc_slot(); /* reclaims, not NULL */
    K_ASSERT(fresh != NULL);
    held[0] = fresh;

    held[1]->state = T_ZOMBIE;       /* parent pid survives: not ours */
    held[1]->parent_pid = 4242;
    held[1]->parent_gen = 4242;
    K_EXPECT(task_alloc_slot() == NULL); /* still pinned: not reclaimable */
    K_EXPECT_EQ(held[1]->state, T_ZOMBIE);
    K_EXPECT_EQ(held[1]->parent_pid, 4242);

    for (int i = 0; i < n; i++) task_free_slot(held[i]);
}

KTEST("task", KTEST_LATE, test_slot_pressure_reclaims_ownerless_zombie);
KTEST("task", KTEST_LATE, test_current_is_bsp_idle);
KTEST("task", KTEST_LATE, test_slot_claim_and_recycle);
KTEST("task", KTEST_LATE, test_find_task_misses_unused_pids);
KTEST("task", KTEST_LATE, test_task_table_wellformed);
KTEST("task", KTEST_LATE, test_runqueue_is_fifo_round_robin);
KTEST("task", KTEST_LATE, test_generation_names_one_incarnation);
KTEST("task", KTEST_LATE, test_parent_link_dies_with_incarnation);
KTEST("task", KTEST_LATE, test_multi_console_waiters_all_woken);
