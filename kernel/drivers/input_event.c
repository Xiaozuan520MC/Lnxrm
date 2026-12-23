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

#include <types.h>
#include <sys/spinlock.h>
#include <sys/input.h>
#include <sys/sched.h>
#include <cpu.h>

#define IEVQ_SZ 64 /* 63 usable, the kbd/ms full-at-(w+1)==r convention */
static struct lnxrm_input_event evq[IEVQ_SZ];
static volatile u32 ev_r, ev_w;
static volatile u32 ev_pushed, ev_dropped;
static volatile u32 ev_keys, ev_rels, ev_btns, ev_wheels;
static spinlock_t evq_lock = SPINLOCK_INIT;

static u32 ev_seq;
static u32 ev_prev_buttons;

static struct task *ev_waiters;

static void evq_wake(struct task *wakees);

static void evq_put(u32 type, int a, int b, u32 flags, struct task **wakee)
{
    u32 w = ev_w, r = __atomic_load_n(&ev_r, __ATOMIC_SEQ_CST);
    if ((w + 1) % IEVQ_SZ == r) {
        __atomic_add_fetch(&ev_dropped, 1u, __ATOMIC_RELAXED);
        return;
    }
    evq[w].seq = ++ev_seq;
    evq[w].type = type;
    evq[w].a = a;
    evq[w].b = b;
    evq[w].flags = flags;
    evq[w].resv = 0;
    __atomic_store_n(&ev_w, (w + 1) % IEVQ_SZ, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&ev_pushed, 1u, __ATOMIC_RELAXED);
    switch (type) {
    case INPUT_EV_KEY: __atomic_add_fetch(&ev_keys, 1u, __ATOMIC_RELAXED); break;
    case INPUT_EV_KEYCODE: __atomic_add_fetch(&ev_keys, 1u, __ATOMIC_RELAXED); break;
    case INPUT_EV_REL: __atomic_add_fetch(&ev_rels, 1u, __ATOMIC_RELAXED); break;
    case INPUT_EV_BTN: __atomic_add_fetch(&ev_btns, 1u, __ATOMIC_RELAXED); break;
    case INPUT_EV_WHEEL: __atomic_add_fetch(&ev_wheels, 1u, __ATOMIC_RELAXED); break;
    default: break; /* a producer lied about the type: it took a slot too */
    }
    if (ev_waiters && wakee) {
        struct task *t = ev_waiters;
        ev_waiters = t->wait_next;
        t->wait_next = *wakee;
        *wakee = t;
    }
}

void input_push_key(int key, u32 flags)
{
    u64 f;
    struct task *wakees = NULL;
    spin_lock_irqsave(&evq_lock, &f);
    evq_put(INPUT_EV_KEY, key, 0, flags, &wakees);
    spin_unlock_irqrestore(&evq_lock, f);
    evq_wake(wakees);
}

void input_push_keycode(int keycode, u32 value, u32 mods)
{
    u64 f;
    struct task *wakees = NULL;
    spin_lock_irqsave(&evq_lock, &f);
    evq_put(INPUT_EV_KEYCODE, keycode, (int)value, mods, &wakees);
    spin_unlock_irqrestore(&evq_lock, f);
    evq_wake(wakees);
}

void input_push_mouse(int dx, int dy, u32 buttons, int wheel)
{
    u64 f;
    struct task *wakees = NULL;
    spin_lock_irqsave(&evq_lock, &f);
    bool changed = buttons != ev_prev_buttons;
    ev_prev_buttons = buttons;
    if (changed) evq_put(INPUT_EV_BTN, (int)buttons, 0, 0, &wakees);
    if (dx || dy) evq_put(INPUT_EV_REL, dx, dy, 0, &wakees);
    if (wheel) evq_put(INPUT_EV_WHEEL, wheel, 0, 0, &wakees);
    spin_unlock_irqrestore(&evq_lock, f);
    evq_wake(wakees);
}

void input_inject(const struct lnxrm_input_event *ev, u32 n)
{
    u64 f;
    struct task *wakees = NULL;
    spin_lock_irqsave(&evq_lock, &f);
    for (u32 i = 0; i < n; i++)
        evq_put(ev[i].type, ev[i].a, ev[i].b, ev[i].flags, &wakees);
    spin_unlock_irqrestore(&evq_lock, f);
    evq_wake(wakees);
}

static void evq_wake(struct task *wakees)
{
    struct task *t = wakees;
    while (t) {
        struct task *next = t->wait_next;
        t->wait_next = NULL;
        sched_wake_task(t);
        t = next;
    }
}

static bool evq_take(struct lnxrm_input_event *out)
{
    u32 r = ev_r;
    if (r == ev_w) return false;
    *out = evq[r]; /* 24 bytes under the lock: the only reader is the syscall */
    __atomic_store_n(&ev_r, (r + 1) % IEVQ_SZ, __ATOMIC_SEQ_CST);
    return true;
}

long input_event_pop(struct lnxrm_input_event *out)
{
    u64 f;
    spin_lock_irqsave(&evq_lock, &f);
    bool have = evq_take(out);
    spin_unlock_irqrestore(&evq_lock, f);
    return have ? 0 : -1;
}

long input_event_wait(struct lnxrm_input_event *out, u64 ms)
{
    /* ms==0: exactly the non-blocking pop that syscall 39 performs. */
    if (ms == 0) {
        struct lnxrm_input_event e;
        if (input_event_pop(&e) != 0) return LNXRM_EAGAIN;
        if (copy_to_user(out, &e, sizeof(e)) < 0) return LNXRM_EFAULT;
        return 1;
    }

    const u64 until = ms == (u64)-1 ? (u64)-1
                                    : jiffies + ms * (u64)HZ / 1000 + 1;

    for (;;) {
        {
            u64 f;
            struct lnxrm_input_event e;
            spin_lock_irqsave(&evq_lock, &f);
            bool have = evq_take(&e);
            spin_unlock_irqrestore(&evq_lock, f);
            if (have) {
                if (copy_to_user(out, &e, sizeof(e)) < 0) return LNXRM_EFAULT;
                return 1;
            }
        }

        {
            u64 ready = current->signal_pending & ~current->sig_blocked;
            bool interrupted = false;
            for (int s = 1; ready && s < _NSIG; s++) {
                if ((ready & (1ULL << s)) && !signal_ignored(current, s)) {
                    interrupted = true;
                    break;
                }
            }
            if (interrupted) return LNXRM_EINTR;
        }

        if (ms != (u64)-1 && (i64)(jiffies - until) >= 0) return 0;

        u64 f;
        struct lnxrm_input_event e;
        spin_lock_irqsave(&evq_lock, &f);
        if (evq_take(&e)) {
            spin_unlock_irqrestore(&evq_lock, f);
            if (copy_to_user(out, &e, sizeof(e)) < 0) return LNXRM_EFAULT;
            return 1;
        }
        current->wait_next = ev_waiters;
        ev_waiters = current;
        current->sleep_until = until;
        current->state = T_SLEEPING;
        runqueue_remove(current); /* safe no-op: current is not on a runq */
        spin_unlock_irqrestore(&evq_lock, f);
        schedule();

        spin_lock_irqsave(&evq_lock, &f);
        {
            struct task **p = &ev_waiters;
            while (*p && *p != current) p = &(*p)->wait_next;
            if (*p == current) *p = current->wait_next;
            current->wait_next = NULL;
        }
        spin_unlock_irqrestore(&evq_lock, f);
        continue;
    }
}

u32 input_event_pending(void)
{
    u32 r = __atomic_load_n(&ev_r, __ATOMIC_SEQ_CST);
    u32 w = __atomic_load_n(&ev_w, __ATOMIC_SEQ_CST);
    return (w - r) % IEVQ_SZ;
}

void input_event_stats(struct lnxrm_input_info *m)
{
    if (!m) return;
    m->capacity = IEVQ_SZ - 1;
    m->pending = input_event_pending();
    m->pushed_total = __atomic_load_n(&ev_pushed, __ATOMIC_RELAXED);
    m->dropped = __atomic_load_n(&ev_dropped, __ATOMIC_RELAXED);
    m->keys = __atomic_load_n(&ev_keys, __ATOMIC_RELAXED);
    m->rel = __atomic_load_n(&ev_rels, __ATOMIC_RELAXED);
    m->btn = __atomic_load_n(&ev_btns, __ATOMIC_RELAXED);
    m->wheel = __atomic_load_n(&ev_wheels, __ATOMIC_RELAXED);
}

#ifdef CONFIG_KTEST
struct task *input_waitlist_head_for_test(void)
{
    return ev_waiters;
}

void input_waitlist_push_for_test(struct task *t)
{
    u64 f;
    spin_lock_irqsave(&evq_lock, &f);
    t->wait_next = ev_waiters;
    ev_waiters = t;
    spin_unlock_irqrestore(&evq_lock, f);
}

struct task *input_waitlist_take_one_for_test(void)
{
    u64 f;
    struct task *t;
    spin_lock_irqsave(&evq_lock, &f);
    t = ev_waiters;
    if (t) ev_waiters = t->wait_next;
    spin_unlock_irqrestore(&evq_lock, f);
    return t;
}
#endif
