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

/* A minimal pthread layer: create/join on clone(), mutex and condition
 * variable on futex().  Header-only on purpose -- these programs are static
 * freestanding ELFs, and a shared libpthread would drag the dynamic loader
 * into a feature nothing else needs.
 *
 * Threads share the address space, the descriptor table and the signal
 * dispositions (CLONE_VM|FILES|FS|SIGHAND|THREAD); each gets its own 64 KiB
 * stack from mmap().  Scheduling is preemptive round-robin, so a thread that
 * never blocks is still descheduled by the tick.
 *
 * create: the two words a child needs (entry, argument) are written to the
 * TOP of the child's own stack and the child's initial %rsp points AT them.
 * That is why two concurrent creations cannot race: there is no global
 * "next thread" to read -- the child only ever reads its own frame.
 *
 * join: sleeps on the tid word, which CLONE_CHILD_CLEARTID zeroes on exit
 * (sys_exit also wakes that word, so this is a real sleep, not a poll).
 *
 * cond: seq counts signals; a waiter captures it under the mutex, unlocks
 * and sleeps while the value still matches (EAGAIN means a signal won the
 * race).  broadcast REQUEUEs every waiter onto the mutex's own word before
 * waking it, so they re-contend for the lock instead of all being thrown
 * onto a runqueue at once. */
#ifndef LNXRM_PTHREAD_H
#define LNXRM_PTHREAD_H

#include "ulib.h"

#define PTH_STACK_SIZE (64 * 1024)

struct pth_thread {
    volatile int tid; /* CLONE_CHILD_SETTID writes it; exit zeroes it */
    void *stack;      /* mmap'd stack base (NULL once joined) */
    unsigned long len;
};

struct pth_mutex {
    volatile int word; /* 0 free, 1 held, 2 held with waiters */
};

struct pth_cond {
    volatile int seq;     /* bumped by signal/broadcast; the wait value */
    volatile int waiters; /* mutated under the caller's mutex */
};

/* Spawn `fn(arg)` on a fresh stack.  Returns 0, or -1 when the stack or the
 * child slot could not be had (the stack is unmapped again on failure). */
static inline int pth_create(struct pth_thread *t, void *(*fn)(void *), void *arg)
{
    long base = kmmap(PTH_STACK_SIZE, LNXRM_PROT_READ | LNXRM_PROT_WRITE);
    if (base < 0) return -1;

    t->stack = (void *)base;
    t->len = PTH_STACK_SIZE;
    t->tid = 0;

    /* The child's first frame: what to run.  Placed at the exact pointer
     * handed to clone(), so the child's first two loads read its own
     * arguments and nothing shared. */
    void **sp = (void **)(base + PTH_STACK_SIZE - 2 * (long)sizeof(void *));
    sp[0] = (void *)fn;
    sp[1] = arg;

    long pid = kclone(LNXRM_CLONE_VM | LNXRM_CLONE_FS | LNXRM_CLONE_FILES |
                          LNXRM_CLONE_SIGHAND | LNXRM_CLONE_THREAD |
                          LNXRM_CLONE_CHILD_SETTID | LNXRM_CLONE_CHILD_CLEARTID,
                      sp, 0, (int *)&t->tid, 0);

    if (pid == 0) {
        /* Child: %rsp is the new stack and already holds our two words.
         * Reading them does not disturb the compiler's frame -- any spill
         * it emits below this point lands inside the new stack. */
        void *(*start)(void *);
        void *a;
        __asm__ volatile("movq 0(%%rsp), %0\n\tmovq 8(%%rsp), %1"
                         : "=r"(start), "=r"(a)
                         :
                         : "memory");
        start(a);
        kexit(0);
    }

    if (pid < 0) {
        kmunmap(base, PTH_STACK_SIZE);
        t->stack = 0;
        t->len = 0;
        return -1;
    }
    return 0;
}

/* Wait for the thread to exit (the tid word reaching 0) and give its stack
 * back.  A second join is a no-op. */
static inline int pth_join(struct pth_thread *t)
{
    for (;;) {
        int tid = t->tid;
        if (!tid) break;
        long r = kfutex((int *)&t->tid, LNXRM_FUTEX_WAIT, tid);
        if (r == 0 || r == LNXRM_EAGAIN || r == LNXRM_EINTR) continue;
        return -1;
    }
    if (t->stack) {
        kmunmap((long)t->stack, t->len);
        t->stack = 0;
        t->len = 0;
    }
    return 0;
}

static inline void pth_mutex_lock(struct pth_mutex *m)
{
    if (__sync_bool_compare_and_swap(&m->word, 0, 1)) return;
    for (;;) {
        if (__sync_lock_test_and_set(&m->word, 2) == 0) return;
        kfutex((int *)&m->word, LNXRM_FUTEX_WAIT, 2);
    }
}

static inline void pth_mutex_unlock(struct pth_mutex *m)
{
    if (__sync_lock_test_and_set(&m->word, 0) == 1) return; /* no waiter */
    kfutex((int *)&m->word, LNXRM_FUTEX_WAKE, 1);
}

/* Sleep until a signal/broadcast moves `seq`.  The caller holds `m`; POSIX's
 * atomic release-and-wait is why the value is captured before unlocking. */
static inline void pth_cond_wait(struct pth_cond *c, struct pth_mutex *m)
{
    int seq = c->seq;
    c->waiters++;
    pth_mutex_unlock(m);
    for (;;) {
        long r = kfutex((int *)&c->seq, LNXRM_FUTEX_WAIT, seq);
        if (r == LNXRM_EINTR) continue;
        break; /* 0: woken; EAGAIN: the value already moved past us */
    }
    pth_mutex_lock(m);
    c->waiters--;
}

static inline void pth_cond_signal(struct pth_cond *c)
{
    if (c->waiters <= 0) return;
    c->seq++;
    kfutex((int *)&c->seq, LNXRM_FUTEX_WAKE, 1);
}

static inline void pth_cond_broadcast(struct pth_cond *c, struct pth_mutex *m)
{
    if (c->waiters <= 0) return;
    int n = c->waiters;
    c->seq++;
    /* Re-key the sleepers onto the mutex's word, then wake them there: they
     * all come back through the normal lock path instead of waking up
     * holding nothing and stampeding the runqueue. */
    kfutex6((int *)&c->seq, LNXRM_FUTEX_REQUEUE, 0, n, (int *)&m->word, 0);
    kfutex((int *)&m->word, LNXRM_FUTEX_WAKE, n);
}

#endif
