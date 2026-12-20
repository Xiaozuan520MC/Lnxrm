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

/* futex(49): the wait/wake pair a userspace lock is built on, plus the
 * requeue that a condition variable's broadcast is built on.
 *
 * Why it exists at all: without it a pthread_mutex "spinlock" has nowhere to
 * sleep, so every contended lock burns a whole CPU in ring 3.  With it a
 * waiter parks in T_SLEEPING and the unlocker's WAKE puts it back on a
 * runqueue -- a contended lock costs a context switch, not a core.
 * REQUEUE moves sleepers between words without waking them, which is how a
 * broadcast hands its waiters to the mutex instead of stampeding them.
 *
 * Key = (mm, uaddr).  Threads of one process share the mm, so they meet on
 * the same word; two processes mapping the same page never do, which is
 * exactly why FUTEX_PRIVATE_FLAG can be accepted and ignored here.  (A
 * cross-process futex would need the FILE's identity in the key; nothing in
 * this system asks for one yet, and pretending otherwise would make two
 * unrelated mappings of one frame alias silently.)
 *
 * The wait node lives IN the task (futex_mm/va/next): a thread sleeps on at
 * most one word, so no allocation is needed on the sleeping path -- and the
 * exit path can always unlink itself without having to find a node first.
 *
 * Locking: one spinlock per hash bucket, irqsave (a waker may be an IRQ
 * handler via a driver wakeup).  The bucket is dropped before schedule() and
 * before waking anyone: runqueue_add takes its own lock, and waiting for a
 * runqueue inside a futex bucket is the classic lock-order inversion. */
#include <sys/sched.h>
#include <cpu.h>
#include <sys/spinlock.h>
#include <mm/mm.h>
#include <console.h>

#define FUTEX_BUCKETS 256

struct futex_bucket {
    spinlock_t lock;
    struct task *head;
};

static struct futex_bucket futex_buckets[FUTEX_BUCKETS];

static u32 futex_hash(struct mm_struct *mm, u64 va)
{
    u64 k = ((u64)mm >> 4) ^ (va >> 12);
    return (u32)(k ^ (k >> 8)) & (FUTEX_BUCKETS - 1);
}

static struct futex_bucket *bucket_of(struct mm_struct *mm, u64 va)
{
    return &futex_buckets[futex_hash(mm, va)];
}

/* Wake a chain that has already been detached from its bucket.  Always runs
 * with every bucket lock dropped: runqueue_add takes a run queue lock, and
 * taking it while holding a futex bucket is the classic inversion. */
static void wake_chain(struct task *list)
{
    while (list) {
        struct task *t = list;
        list = t->futex_next;
        t->futex_next = NULL;
        sched_wake_task(t);
    }
}

/* Unlink `t` from its bucket.  Caller holds the bucket lock. */
static void bucket_unlink(struct futex_bucket *b, struct task *t)
{
    struct task **pp = &b->head;
    while (*pp) {
        if (*pp == t) {
            *pp = t->futex_next;
            t->futex_next = NULL;
            return;
        }
        pp = &(*pp)->futex_next;
    }
}

/* Remove a task that is going away from whatever queue it is on.  Called
 * from sys_exit BEFORE the slot is released: a parked task left linked here
 * would be handed to the next occupant of its slot, and the waker would then
 * push a stranger onto a runqueue. */
void futex_cleanup(struct task *t)
{
    if (!t || !t->futex_mm) return;
    struct futex_bucket *b = bucket_of(t->futex_mm, t->futex_va);
    u64 flags;
    spin_lock_irqsave(&b->lock, &flags);
    bucket_unlink(b, t);
    t->futex_mm = NULL;
    t->futex_va = 0;
    spin_unlock_irqrestore(&b->lock, flags);
}

#ifdef CONFIG_KTEST
void futex_test_enqueue(struct task *t, struct mm_struct *mm, u64 va)
{
    struct futex_bucket *b = bucket_of(mm, va);
    u64 flags;
    spin_lock_irqsave(&b->lock, &flags);
    t->futex_mm = mm;
    t->futex_va = va;
    t->futex_next = b->head;
    b->head = t;
    spin_unlock_irqrestore(&b->lock, flags);
}

u32 futex_test_waiters(struct mm_struct *mm, u64 va)
{
    struct futex_bucket *b = bucket_of(mm, va);
    u64 flags;
    u32 n = 0;
    spin_lock_irqsave(&b->lock, &flags);
    for (struct task *t = b->head; t; t = t->futex_next)
        if (t->futex_mm == mm && t->futex_va == va) n++;
    spin_unlock_irqrestore(&b->lock, flags);
    return n;
}
#endif

static long futex_wait(u64 uaddr, u32 val)
{
    if ((uaddr & 3) || !user_ptr_ok(uaddr, 4)) return LNXRM_EFAULT;
    if (!current->mm) return LNXRM_EINVAL;

    u32 cur;
    if (copy_from_user(&cur, (const void *)uaddr, 4) < 0) return LNXRM_EFAULT;
    if (cur != val) return LNXRM_EAGAIN;

    struct futex_bucket *b = bucket_of(current->mm, uaddr);
    u64 flags;
    spin_lock_irqsave(&b->lock, &flags);

    /* Re-read under the lock: the word may have changed (and a WAKE may have
     * run) between the check above and the enqueue.  This is the lost-wakeup
     * window, and closing it here is the whole reason the value lives in
     * user memory and is re-examined inside the lock. */
    if (copy_from_user(&cur, (const void *)uaddr, 4) < 0 || cur != val) {
        spin_unlock_irqrestore(&b->lock, flags);
        return LNXRM_EAGAIN;
    }

    current->futex_mm = current->mm;
    current->futex_va = uaddr;
    current->futex_next = b->head;
    b->head = current;
    /* No deadline: only a WAKE (or a signal) may end this sleep.  A futex
     * wait that leaves sleep_until at 0 is time-woken by the very next
     * sched_tick -- every waiter would return 0 spuriously within a tick,
     * which turns WAKE(1) into "wake everybody" and a requeue into a race
     * against the timer.  The "never" value is the same one pipe/input
     * waits use. */
    current->sleep_until = ~0ULL;
    current->state = T_SLEEPING;
    runqueue_remove(current);
    spin_unlock_irqrestore(&b->lock, flags);

    schedule();

    /* A waker unlinked us; a signal may have woken us instead (the state is
     * the truth, the queue is not).  Either way the node is ours again. */
    current->futex_mm = NULL;
    current->futex_va = 0;
    current->futex_next = NULL;
    /* POSIX: an interrupted futex wait answers EINTR, and the caller retries
     * the lock.  Reporting EINTR when a signal is pending keeps a handler
     * from being silently swallowed by a restarted wait. */
    return current->signal_pending ? LNXRM_EINTR : 0;
}

static long futex_wake(u64 uaddr, u32 n)
{
    if ((uaddr & 3) || !user_ptr_ok(uaddr, 4)) return LNXRM_EFAULT;
    if (!current->mm) return LNXRM_EINVAL;
    if (!n) return 0;

    struct futex_bucket *b = bucket_of(current->mm, uaddr);
    u64 flags;
    spin_lock_irqsave(&b->lock, &flags);

    struct task *list = NULL;
    u32 woken = 0;
    struct task **pp = &b->head;
    while (*pp && woken < n) {
        struct task *t = *pp;
        if (t->futex_mm == current->mm && t->futex_va == uaddr) {
            *pp = t->futex_next;
            t->futex_next = list;
            list = t;
            woken++;
        } else {
            pp = &t->futex_next;
        }
    }
    spin_unlock_irqrestore(&b->lock, flags);

    /* Wake OUTSIDE the bucket: runqueue_add takes a run queue lock. */
    wake_chain(list);
    return (long)woken;
}

/* Re-key every sleeper of one word onto another without waking it.  This is
 * the piece a condition variable's broadcast needs: the sleepers move to the
 * mutex's word and re-contend for it, instead of all being shoved onto a
 * runqueue at once (a thundering herd that would then fight over one lock).
 * Kernel-internal, no syscall shape: the CLEARTID path only ever wants a
 * plain wake on one address.
 *
 * The target word is NOT re-validated: a requeue is the caller's protocol
 * statement that those sleepers belong behind uaddr2, exactly Linux's rule. */
void futex_wake_word(struct mm_struct *mm, u64 va)
{
    if (!mm) return;
    struct futex_bucket *b = bucket_of(mm, va);
    u64 flags;
    spin_lock_irqsave(&b->lock, &flags);

    struct task *list = NULL;
    struct task **pp = &b->head;
    while (*pp) {
        struct task *t = *pp;
        if (t->futex_mm == mm && t->futex_va == va) {
            *pp = t->futex_next;
            t->futex_next = list;
            list = t;
        } else {
            pp = &t->futex_next;
        }
    }
    spin_unlock_irqrestore(&b->lock, flags);
    wake_chain(list);
}

/* Move sleepers from one word to another: wake up to `nr_wake` on uaddr1,
 * then re-key up to `nr_requeue` behind uaddr2.  Linux's return value is the
 * number WOKEN -- requeued sleepers are still asleep, so they do not count.
 *
 * Two words can hash to two buckets, so this is the one futex operation that
 * needs two locks.  Both are leaves (nothing else is ever taken while one is
 * held), so ordering them by bucket index is enough to keep two concurrent
 * cross-requeues from deadlocking; the same-bucket case takes it once. */
static long futex_requeue(u64 uaddr1, u32 nr_wake, u32 nr_requeue,
                          u64 uaddr2, u32 expected, bool cmp)
{
    if ((uaddr1 & 3) || (uaddr2 & 3)) return LNXRM_EINVAL;
    if (uaddr1 == uaddr2) return LNXRM_EINVAL;
    if (!user_ptr_ok(uaddr1, 4) || !user_ptr_ok(uaddr2, 4)) return LNXRM_EFAULT;
    if (!current->mm) return LNXRM_EINVAL;
    if (!nr_wake && !nr_requeue) return 0;

    struct futex_bucket *b1 = bucket_of(current->mm, uaddr1);
    struct futex_bucket *b2 = bucket_of(current->mm, uaddr2);
    bool one = b1 == b2;
    struct futex_bucket *first = (u64)b1 < (u64)b2 ? b1 : b2;
    struct futex_bucket *second = first == b1 ? b2 : b1;

    u64 f1, f2;
    spin_lock_irqsave(&first->lock, &f1);
    if (!one) spin_lock_irqsave(&second->lock, &f2);

    /* CMP_REQUEUE's premise is checked with both queues pinned: a value that
     * moved means the waker's "nobody has taken it yet" story is false, and
     * the caller must re-evaluate instead of moving strangers. */
    if (cmp) {
        u32 cur;
        if (copy_from_user(&cur, (const void *)uaddr1, 4) < 0 || cur != expected) {
            if (!one) spin_unlock_irqrestore(&second->lock, f2);
            spin_unlock_irqrestore(&first->lock, f1);
            return LNXRM_EAGAIN;
        }
    }

    struct task *wake = NULL;
    u32 woken = 0;
    struct task **pp = &b1->head;
    while (*pp && woken < nr_wake) {
        struct task *t = *pp;
        if (t->futex_mm == current->mm && t->futex_va == uaddr1) {
            *pp = t->futex_next;
            t->futex_next = wake;
            wake = t;
            woken++;
        } else {
            pp = &t->futex_next;
        }
    }

    u32 moved = 0;
    pp = &b1->head;
    while (*pp && moved < nr_requeue) {
        struct task *t = *pp;
        if (t->futex_mm == current->mm && t->futex_va == uaddr1) {
            *pp = t->futex_next;
            t->futex_va = uaddr2;
            t->futex_next = b2->head;
            b2->head = t;
            moved++;
        } else {
            pp = &t->futex_next;
        }
    }

    if (!one) spin_unlock_irqrestore(&second->lock, f2);
    spin_unlock_irqrestore(&first->lock, f1);

    wake_chain(wake);
    return (long)woken;
}

long sys_futex(u64 uaddr, u64 op, u64 val, u64 timeout, u64 uaddr2, u64 val3)
{
    switch (op & LNXRM_FUTEX_CMD_MASK) {
    case LNXRM_FUTEX_WAIT:
        /* A timeout would need the timer wheel to wake a sleeper on this
         * word; nothing in this system asks for one yet, and silently
         * waiting forever would be a worse answer than a refusal. */
        if (timeout) return LNXRM_EINVAL;
        return futex_wait(uaddr, (u32)val);
    case LNXRM_FUTEX_WAKE:
        return futex_wake(uaddr, (u32)val);
    case LNXRM_FUTEX_REQUEUE:
        return futex_requeue(uaddr, (u32)val, (u32)timeout, uaddr2, 0, false);
    case LNXRM_FUTEX_CMP_REQUEUE:
        return futex_requeue(uaddr, (u32)val, (u32)timeout, uaddr2, (u32)val3, true);
    default:
        return LNXRM_EINVAL;
    }
}
