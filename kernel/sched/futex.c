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

    if (copy_from_user(&cur, (const void *)uaddr, 4) < 0 || cur != val) {
        spin_unlock_irqrestore(&b->lock, flags);
        return LNXRM_EAGAIN;
    }

    current->futex_mm = current->mm;
    current->futex_va = uaddr;
    current->futex_next = b->head;
    b->head = current;
    current->sleep_until = ~0ULL;
    current->state = T_SLEEPING;
    runqueue_remove(current);
    spin_unlock_irqrestore(&b->lock, flags);

    schedule();

    current->futex_mm = NULL;
    current->futex_va = 0;
    current->futex_next = NULL;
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
