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

/* pthread stress: the three things a userspace thread layer has to survive.
 *
 *   1. mutex   -- N threads hammer one counter through a futex lock; the
 *                 final value must be exact, which no lost wakeup or broken
 *                 unlock can produce.
 *   2. cond    -- `signal` must release exactly one waiter, `broadcast` the
 *                 rest.  Broadcast is the REQUEUE path: the sleepers are
 *                 re-keyed onto the mutex word, so this doubles as the
 *                 end-to-end test of futex REQUEUE.
 *   3. churn   -- create/join waves; every thread touches two of its own
 *                 stack pages, so each wave forces frames in and back out
 *                 (kernel stack, thread resources, heap pages).
 *
 * Output is the stable `ptest.*=value` shape smoke matches on.  Nothing
 * here assumes a timer: a bounded poll is only used to wait for a *verdict*
 * from a waiter, never in place of a synchronisation primitive. */
#include "ulib.h"
#include "tlib/pthread.h"

#define PTH_NT   8
#define PTH_NIT  300
#define PTH_NC   4
#define PTH_NW   4
#define PTH_WAVES 6

static void say(const char *tag, long v)
{
    xputs(tag);
    xputs("=");
    xprinti(v);
    xputs("\n");
}

static struct pth_thread th[PTH_NT];

/* ---- 1: mutex ---- */

static struct pth_mutex mu;
static volatile long shared;

static void *mutex_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < PTH_NIT; i++) {
        pth_mutex_lock(&mu);
        long v = shared;
        /* Widen the critical section so the lock really contends (and the
         * sleep/wake path runs) instead of always succeeding on the CAS. */
        for (volatile int k = 0; k < 64; k++) {
        }
        shared = v + 1;
        pth_mutex_unlock(&mu);
    }
    return 0;
}

/* ---- 2: condition variable ---- */

static struct pth_mutex cm;
static struct pth_cond cv;
static volatile int cond_go;
static volatile int cond_mask;

static void *cond_worker(void *arg)
{
    int id = (int)(long)arg;
    pth_mutex_lock(&cm);
    while (!cond_go) pth_cond_wait(&cv, &cm);
    cond_mask |= 1 << id;
    pth_mutex_unlock(&cm);
    return 0;
}

static int popcount(long v)
{
    int n = 0;
    while (v) {
        n += (int)(v & 1);
        v >>= 1;
    }
    return n;
}

/* ---- 3: thread churn ---- */

static volatile long churn_done;

static void *churn_worker(void *arg)
{
    (void)arg;
    volatile char buf[4096];
    buf[0] = 1;
    buf[sizeof(buf) - 1] = 2;
    churn_done++;
    return 0;
}

int run_ptest(void)
{
    /* ---- 1: exact increments under contention ---- */
    shared = 0;
    int ok = 1;
    int create_fail = 0;
    for (int i = 0; i < PTH_NT; i++)
        if (pth_create(&th[i], mutex_worker, 0) < 0) {
            ok = 0;
            create_fail++;
        }
    for (int i = 0; i < PTH_NT; i++)
        if (th[i].stack) pth_join(&th[i]);
    say("ptest.create.fail", create_fail);
    say("ptest.mutex.count", shared);
    say("ptest.mutex", ok && shared == (long)PTH_NT * PTH_NIT);

    /* ---- 2: one signal releases one, a broadcast releases the rest ---- */
    cond_go = 0;
    cond_mask = 0;
    ok = 1;
    for (int i = 0; i < PTH_NC; i++)
        if (pth_create(&th[i], cond_worker, (void *)(long)i) < 0) ok = 0;

    /* Let every waiter actually park before the first signal: each worker
     * checks `cond_go` and increments `waiters` under the mutex, so
     * waiters == PTH_NC proves all of them are past that check.  Waking any
     * earlier would let a late worker see cond_go == 1 and skip the wait,
     * making "signal woke exactly one" indistinguishable from two. */
    for (int i = 0; i < 2000; i++) {
        pth_mutex_lock(&cm);
        int w = cv.waiters;
        pth_mutex_unlock(&cm);
        if (w >= PTH_NC) break;
        ksleep_ms(1, 0);
    }
    say("ptest.cond.parked", cv.waiters);

    pth_mutex_lock(&cm);
    cond_go = 1;
    pth_cond_signal(&cv);
    pth_mutex_unlock(&cm);

    int one = 0;
    for (int i = 0; i < 2000 && !one; i++) {
        if (popcount(cond_mask) == 1) one = 1;
        else ksleep_ms(1, 0);
    }
    say("ptest.cond.signal", ok && one);

    pth_mutex_lock(&cm);
    pth_cond_broadcast(&cv, &cm); /* REQUEUE: the rest move to the mutex */
    pth_mutex_unlock(&cm);

    int all = 0;
    for (int i = 0; i < 2000; i++) {
        if (cond_mask == (1 << PTH_NC) - 1) {
            all = 1;
            break;
        }
        ksleep_ms(1, 0);
    }
    say("ptest.cond.broadcast", all);
    for (int i = 0; i < PTH_NC; i++)
        if (th[i].stack) pth_join(&th[i]);

    /* ---- 3: waves of create/join, each touching its own stack ---- */
    int waves = 0;
    churn_done = 0;
    for (int w = 0; w < PTH_WAVES; w++) {
        int cok = 1;
        for (int i = 0; i < PTH_NW; i++)
            if (pth_create(&th[i], churn_worker, 0) < 0) cok = 0;
        for (int i = 0; i < PTH_NW; i++)
            if (th[i].stack) pth_join(&th[i]);
        if (!cok || churn_done != (long)(w + 1) * PTH_NW) break;
        waves++;
    }
    say("ptest.churn", waves);
    say("ptest.done", 1);
    return 0;
}
