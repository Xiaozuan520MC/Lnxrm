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

/* ---- 4: two threads unmapping in lockstep ----
 *
 * Both workers share this address space, so an unmap on one CPU must reach
 * the other CPU's TLB before the frames are reused.  The barrier puts both
 * munmap() calls in flight at the same instant: each side fires its IPI
 * while the peer is inside its own shootdown, which is exactly the shape
 * that deadlocks if the send lock ever covers the ack wait.  MAP_FIXED on a
 * per-thread address keeps the two ranges apart without racing on the
 * top-down placement scan. */
#define PTH_MM_NT     2
#define PTH_MM_ROUNDS 240
#define PTH_MM_LEN    (2 * 4096)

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

/* ---- 4: concurrent munmap on a shared address space ---- */

static volatile int mm_bar_count;
static volatile int mm_bar_gen;
static volatile long mm_rounds[PTH_MM_NT];
static volatile long mm_err;
static volatile long mm_err_map, mm_err_fix, mm_err_data, mm_err_unmap;
static volatile int mm_first_err_round[PTH_MM_NT];
static struct lnxrm_ps_entry mm_ps[64];

/* Two-arrival barrier.  The last arrival opens the gate before returning;
 * the other spins on the generation.  Preemption only delays the spinner --
 * the peer it waits for is runnable, so the gate always opens. */
static void mm_barrier(void)
{
    int gen = mm_bar_gen;
    if (__sync_add_and_fetch(&mm_bar_count, 1) == PTH_MM_NT) {
        __sync_lock_test_and_set(&mm_bar_count, 0);
        __sync_add_and_fetch(&mm_bar_gen, 1);
        return;
    }
    while (mm_bar_gen == gen) __asm__ volatile("pause");
}

static long self_mem_kib(void)
{
    long pid = kgetpid();
    long n = kps(mm_ps, 64);
    for (long i = 0; i < n; i++)
        if (mm_ps[i].pid == (int)pid) return mm_ps[i].mem_kib;
    return -1;
}

static void mm_note(int id, int r, volatile long *slot)
{
    __sync_fetch_and_add(slot, 1);
    __sync_fetch_and_add(&mm_err, 1);
    if (!mm_first_err_round[id]) mm_first_err_round[id] = r + 1;
}

static void *mm_worker(void *arg)
{
    int id = (int)(long)arg;
    long base = -1;
    int have_base = 0; /* `base` names an address this thread owns */
    int mapped = 0;

    for (int r = 0; r < PTH_MM_ROUNDS; r++) {
        int ok = 1;

        mm_barrier(); /* both enter the mapping half together */
        if (!have_base) {
            /* First round (or after a failed fixed map): let the kernel pick
             * an address.  Two threads scanning the same gap can collide --
             * vma_insert refuses the loser -- so retry instead of failing. */
            base = -1;
            for (int t = 0; t < 64 && base < 0; t++) {
                base = kmmap(PTH_MM_LEN, LNXRM_PROT_READ | LNXRM_PROT_WRITE);
                if (base < 0) ksleep_ms(1, 0);
            }
            if (base < 0) {
                mm_note(id, r, &mm_err_map);
                ok = 0;
            } else {
                have_base = 1;
            }
        } else {
            long got = kmmap_fixed(base, PTH_MM_LEN,
                                   LNXRM_PROT_READ | LNXRM_PROT_WRITE,
                                   LNXRM_MAP_PRIVATE | LNXRM_MAP_FIXED, -1, 0);
            if (got != base) {
                mm_note(id, r, &mm_err_fix);
                have_base = 0; /* pick a fresh address next round */
                ok = 0;
            }
        }
        if (ok) mapped = 1;

        if (ok) {
            /* A stale translation would make this write (or the read-back)
            * land in a frame the peer already owns -- the mismatch is the
            * shootdown failing, not a test artefact. */
            u64 w = ((u64)id << 60) ^ ((u64)r * 0x9e3779b97f4a7c15ULL) ^ 0x5a5a;
            volatile u64 *p0 = (volatile u64 *)base;
            volatile u64 *p1 = (volatile u64 *)(base + 4096);
            p0[0] = w;
            p0[511] = w ^ 0xdead;
            p1[0] = w ^ 0x5555;
            p1[511] = ~w;
            if (p0[0] != w || p0[511] != (w ^ 0xdead) ||
                p1[0] != (w ^ 0x5555) || p1[511] != ~w)
                mm_note(id, r, &mm_err_data);
        }

        mm_barrier(); /* both call munmap at the same instant */

        if (mapped) {
            if (kmunmap(base, PTH_MM_LEN) < 0) mm_note(id, r, &mm_err_unmap);
            mapped = 0;
        }
        if (ok) mm_rounds[id]++;
    }

    if (mapped) kmunmap(base, PTH_MM_LEN);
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

    /* ---- 4: both workers munmap one shared mm at the same instant ---- */
    long mem_before = self_mem_kib();
    mm_bar_count = 0;
    mm_bar_gen = 0;
    mm_err = 0;
    mm_err_map = mm_err_fix = mm_err_data = mm_err_unmap = 0;
    mm_first_err_round[0] = 0;
    mm_first_err_round[1] = 0;
    mm_rounds[0] = 0;
    mm_rounds[1] = 0;
    ok = 1;
    for (int i = 0; i < PTH_MM_NT; i++)
        if (pth_create(&th[i], mm_worker, (void *)(long)i) < 0) ok = 0;
    for (int i = 0; i < PTH_MM_NT; i++)
        if (th[i].stack) pth_join(&th[i]);

    long rounds = mm_rounds[0] < mm_rounds[1] ? mm_rounds[0] : mm_rounds[1];
    long mem_after = self_mem_kib();
    long delta = (mem_before >= 0 && mem_after >= 0) ? mem_after - mem_before : 0;
    say("ptest.munmap.rounds", rounds);
    say("ptest.munmap.err", mm_err);
    say("ptest.munmap.err.map", mm_err_map);
    say("ptest.munmap.err.fix", mm_err_fix);
    say("ptest.munmap.err.data", mm_err_data);
    say("ptest.munmap.err.unmap", mm_err_unmap);
    say("ptest.munmap.first", mm_first_err_round[0] * 1000 + mm_first_err_round[1]);
    say("ptest.munmap.kib", delta);
    /* Every round unmaps both pages again, so a working kernel hands the
     * process back at its starting size.  The slack (4 pages) absorbs the
     * unlocked re-count munmap does while the peer is mid-unmap. */
    bool no_leak = mem_before < 0 || mem_after < 0 || delta <= 4 * 4;
    say("ptest.munmap", ok && rounds == PTH_MM_ROUNDS && mm_err == 0 && no_leak);

    say("ptest.done", 1);
    return 0;
}
