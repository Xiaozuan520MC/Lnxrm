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

/* SMP scalability probe (P0).  One phase at a time, N threads, wall-clock
 * throughput printed as machine-readable lines:
 *
 *   phase=syscall threads=4 ops=800000 us=123456
 *
 * The phases deliberately hit different locks: getpid (task table),
 * page faults (pmm/vmm), fork+exec (scheduler + task table), file create
 * (ext2 global mutation lock today, per-group later), read (blk cache),
 * pipe (wait queues).  Run with 1/2/4 threads on 1/2/4 vCPUs; compare ops/s.
 * This is a measurement tool, not a correctness test. */
#include "ulib.h"

#define MAX_THREADS 8
#define STACK_SIZE  (64 * 1024)

static char stacks[MAX_THREADS][STACK_SIZE] __attribute__((aligned(16)));
static volatile int tid_word[MAX_THREADS];
static volatile u64 thread_ops[MAX_THREADS];

/* ---- tiny libc (ulib has no string.h by design) ------------------------ */

static void fill_(void *p, int c, size_t n)
{
    u8 *b = p;
    for (size_t i = 0; i < n; i++) b[i] = (u8)c;
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int dec_to(char *buf, int n, int cap, int v)
{
    char t[12];
    int k = 0;
    do {
        t[k++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (k-- && n < cap - 1) buf[n++] = t[k];
    return n;
}

static int str_to(char *buf, int n, int cap, const char *s)
{
    while (*s && n < cap - 1) buf[n++] = *s++;
    return n;
}

/* "/smpb<tid>" or "/smpb<tid>/f<idx>" without snprintf. */
static void make_path(char *buf, int cap, int tid, int idx)
{
    int n = 0;
    n = str_to(buf, n, cap, "/smpb");
    n = dec_to(buf, n, cap, tid);
    if (idx >= 0) {
        if (n < cap - 1) buf[n++] = '/';
        n = dec_to(buf, n, cap, idx);
    }
    buf[n] = 0;
}

static u64 now_us(void)
{
    struct lnxrm_timeval tv;
    if (kgettimeofday(&tv, 0) < 0) return 0;
    return (u64)tv.tv_sec * 1000000ULL + (u64)tv.tv_usec;
}

static void worker_syscall(int id)
{
    for (int i = 0; i < 200000; i++) kgetpid();
    thread_ops[id] = 200000;
}

static void worker_pagefault(int id)
{
    const u64 len = 16ULL << 20;
    u64 ops = 0;
    for (int round = 0; round < 4; round++) {
        long m = kmmap(len, LNXRM_PROT_READ | LNXRM_PROT_WRITE);
        if (m < 0) break;
        volatile char *p = (volatile char *)m;
        for (u64 off = 0; off < len; off += 4096) p[off] = (char)id;
        kmunmap(m, len);
        ops += len >> 12;
    }
    thread_ops[id] = ops;
}

static void worker_fork(int id)
{
    (void)id;
    u64 ops = 0;
    for (int i = 0; i < 200; i++) {
        long p = kfork();
        if (p == 0) kexit(0);
        if (p < 0) break;
        int st = -1;
        if (kwaitpid(p, &st, 0) < 0) break;
        ops++;
    }
    thread_ops[id] = ops;
}

static void worker_forkexec(int id)
{
    u64 ops = 0;
    char *av[] = {"/bin/smpchild", 0};
    for (int i = 0; i < 100; i++) {
        long p = kfork();
        if (p == 0) {
            kexecve("/bin/smpchild", av, 0);
            kexit(127);
        }
        if (p < 0) break;
        int st = -1;
        if (kwaitpid(p, &st, 0) < 0 || st != 0) break;
        ops++;
    }
    thread_ops[id] = ops;
}

/* One directory per thread, so create/read measure the filesystem rather
 * than a single hot directory lock. */
static void worker_create(int id)
{
    char dir[32], path[48];
    u64 ops = 0;
    make_path(dir, sizeof(dir), id, -1);
    kmkdir(dir);
    for (int i = 0; i < 500; i++) {
        make_path(path, sizeof(path), id, i);
        long fd = kopen(path, LNXRM_O_CREAT | 2);
        if (fd < 0) break;
        kclose(fd);
        if (kunlink(path) < 0) break;
        ops++;
    }
    krmdir(dir);
    thread_ops[id] = ops;
}

static void worker_read(int id)
{
    char dir[32], path[48], buf[4096];
    u64 ops = 0;
    make_path(dir, sizeof(dir), id, -1);
    kmkdir(dir);
    make_path(path, sizeof(path), id, 0);
    long fd = kopen(path, LNXRM_O_CREAT | 2);
    if (fd >= 0) {
        fill_(buf, 0x5A, sizeof(buf));
        kwrite(fd, buf, sizeof(buf));
        kclose(fd);
        for (int i = 0; i < 500; i++) {
            fd = kopen(path, 0);
            if (fd < 0) break;
            long r = kread(fd, buf, sizeof(buf));
            kclose(fd);
            if (r != (long)sizeof(buf)) break;
            ops++;
        }
        kunlink(path);
    }
    krmdir(dir);
    thread_ops[id] = ops;
}

static void worker_pipe(int id)
{
    int fds[2];
    char buf[512];
    u64 ops = 0;
    fill_(buf, 0x33, sizeof(buf));
    if (kpipe(fds) < 0) {
        thread_ops[id] = 0;
        return;
    }
    for (int i = 0; i < 2000; i++) {
        if (kwrite(fds[1], buf, sizeof(buf)) != (long)sizeof(buf)) break;
        if (kread(fds[0], buf, sizeof(buf)) != (long)sizeof(buf)) break;
        ops++;
    }
    kclose(fds[0]);
    kclose(fds[1]);
    thread_ops[id] = ops;
}

typedef void (*worker_fn)(int);

static const struct {
    const char *name;
    worker_fn fn;
} phases[] = {
    {"syscall", worker_syscall},
    {"pagefault", worker_pagefault},
    {"fork", worker_fork},
    {"forkexec", worker_forkexec},
    {"create", worker_create},
    {"read", worker_read},
    {"pipe", worker_pipe},
};

static void run_phase(int nthreads, const char *name, worker_fn fn)
{
    for (int i = 0; i < nthreads; i++) {
        tid_word[i] = 0;
        thread_ops[i] = 0;
    }
    u64 t0 = now_us();
    for (int i = 0; i < nthreads; i++) {
        long tid = kclone(LNXRM_CLONE_VM | LNXRM_CLONE_FS | LNXRM_CLONE_FILES |
                              LNXRM_CLONE_SIGHAND | LNXRM_CLONE_THREAD |
                              LNXRM_CLONE_CHILD_SETTID | LNXRM_CLONE_CHILD_CLEARTID,
                          stacks[i] + STACK_SIZE, 0, (int *)&tid_word[i], 0);
        if (tid == 0) {
            fn(i);
            kexit(0);
        }
        if (tid < 0) {
            tid_word[i] = 0;
            thread_ops[i] = 0;
        }
    }
    for (int i = 0; i < nthreads; i++)
        while (tid_word[i]) kfutex((int *)&tid_word[i], LNXRM_FUTEX_WAIT, (int)tid_word[i]);
    u64 t1 = now_us();

    u64 total = 0;
    for (int i = 0; i < nthreads; i++) total += thread_ops[i];
    xprintf("phase=%s threads=%d ops=%u us=%u\n", name, nthreads, total, t1 - t0);
}

int main(int argc, char **argv)
{
    int nthreads = 4;
    const char *only = 0;
    for (int i = 1; i < argc; i++) {
        if (str_eq(argv[i], "-t") && i + 1 < argc) {
            nthreads = 0;
            const char *p = argv[++i];
            while (*p >= '0' && *p <= '9') nthreads = nthreads * 10 + (*p++ - '0');
        } else if (str_eq(argv[i], "-p") && i + 1 < argc) {
            only = argv[++i];
        }
    }
    if (nthreads < 1) nthreads = 1;
    if (nthreads > MAX_THREADS) nthreads = MAX_THREADS;

    xprintf("smpbench threads=%d\n", nthreads);
    for (size_t i = 0; i < sizeof(phases) / sizeof(phases[0]); i++) {
        if (only && !str_eq(only, phases[i].name)) continue;
        run_phase(nthreads, phases[i].name, phases[i].fn);
    }
    xprintf("smpbench.done=1\n");
    return 0;
}
