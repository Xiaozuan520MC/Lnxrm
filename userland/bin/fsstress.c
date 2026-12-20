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

/* /bin/fsstress -- concurrent namespace churn.
 *
 * Four writers create/write/read-back/unlink their own file in one
 * directory; a reader keeps scanning and stat-ing it.  ext2 metadata
 * mutations serialize on a sleepable mutex, so this drives its park and
 * handoff path from user space. */
#include "ulib.h"
#include "tlib/pthread.h"

#define FST_NW 4
#define FST_ROUNDS 30
#define FST_BUF 256

static struct pth_thread fst_th[FST_NW + 1];
static char fst_dir[96];
static volatile long fst_err;
static volatile long fst_rounds;
static volatile long fst_reads;
static volatile int fst_stop;

/* Which operation failed first, and with what error.  A bare count says
 * "something went wrong" and leaves the reader guessing between a full
 * volume, a lost write and a stale page; the first failure names it. */
#define FOP_OPEN_W 1
#define FOP_WRITE  2
#define FOP_CLOSE  3
#define FOP_OPEN_R 4
#define FOP_SHORT  5
#define FOP_DATA   6
#define FOP_UNLINK 7
#define FOP_RD_DIR 8
#define FOP_THREAD 9

static volatile long fst_first_op;
static volatile long fst_first_no;

static void fst_fail(long op, long err)
{
    __sync_fetch_and_add(&fst_err, 1);
    long zero = 0;
    if (__sync_bool_compare_and_swap(&fst_first_op, zero, op))
        fst_first_no = err;
}

static void say(const char *tag, long v)
{ xputs(tag); xputs("="); xprinti(v); xputs("\n"); }

static char *app_str(char *p, const char *s)
{ while (*s) *p++ = *s++; return p; }

static char *app_num(char *p, long v)
{
    char t[24];
    int i = 0;
    if (!v) t[i++] = '0';
    while (v) { t[i++] = (char)('0' + v % 10); v /= 10; }
    while (i) *p++ = t[--i];
    return p;
}

static void *fst_writer(void *arg)
{
    long id = (long)arg;
    char path[128], wbuf[FST_BUF], rbuf[FST_BUF];
    char *p = app_str(path, fst_dir);
    p = app_str(p, "/w");
    p = app_num(p, id);
    *p = 0;

    for (int r = 0; r < FST_ROUNDS; r++) {
        for (int i = 0; i < FST_BUF; i++)
            wbuf[i] = (char)(id * 31 + r * 7 + i);

        long fd = kopen(path, 0100 | 2 | 01000); /* O_CREAT|O_RDWR|O_TRUNC */
        if (fd < 0) { fst_fail(FOP_OPEN_W, fd); continue; }
        long n = kwrite(fd, wbuf, FST_BUF);
        if (n != FST_BUF) fst_fail(FOP_WRITE, n);
        n = kclose(fd);
        if (n < 0) fst_fail(FOP_CLOSE, n);

        fd = kopen(path, 0);
        if (fd < 0) { fst_fail(FOP_OPEN_R, fd); continue; }
        n = kread(fd, rbuf, FST_BUF);
        kclose(fd);
        if (n != FST_BUF) {
            fst_fail(FOP_SHORT, n);
        } else {
            for (int i = 0; i < FST_BUF; i++)
                if (rbuf[i] != wbuf[i]) {
                    fst_fail(FOP_DATA, i);
                    break;
                }
        }
        n = kunlink(path);
        if (n < 0) fst_fail(FOP_UNLINK, n);
        __sync_fetch_and_add(&fst_rounds, 1);
    }
    return 0;
}

static void *fst_reader(void *arg)
{
    (void)arg;
    char dbuf[512];
    while (!fst_stop) {
        long fd = kopen(fst_dir, 0);
        if (fd < 0) { fst_fail(FOP_RD_DIR, fd); ksleep_ms(1, 0); continue; }
        while (kgetdent(fd, (struct lnxrm_dirent *)dbuf, sizeof(dbuf)) > 0)
            fst_reads++;
        kclose(fd);
        struct lnxrm_stat st;
        kstat(fst_dir, &st);
        ksleep_ms(1, 0);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "fsst";
    size_t n = xstrlen(dir);
    if (n == 0 || n >= sizeof(fst_dir)) {
        xputs("fsstress: bad directory\n");
        return 1;
    }
    for (size_t i = 0; i <= n; i++) fst_dir[i] = dir[i];

    kmkdir(fst_dir); /* EEXIST is fine; anything else fails the stat below */
    struct lnxrm_stat st;
    if (kstat(fst_dir, &st) < 0 ||
        (st.st_mode & LNXRM_S_IFMT) != LNXRM_S_IFDIR) {
        xputs("fsstress: cannot use "); xputs(fst_dir); xputs("\n");
        return 1;
    }

    if (pth_create(&fst_th[FST_NW], fst_reader, 0) < 0)
        fst_fail(FOP_THREAD, FST_NW);
    for (long i = 0; i < FST_NW; i++)
        if (pth_create(&fst_th[i], fst_writer, (void *)i) < 0)
            fst_fail(FOP_THREAD, i);
    for (long i = 0; i < FST_NW; i++)
        if (fst_th[i].stack) pth_join(&fst_th[i]);
    fst_stop = 1;
    if (fst_th[FST_NW].stack) pth_join(&fst_th[FST_NW]);

    krmdir(fst_dir);
    say("fsstress.writers", FST_NW);
    say("fsstress.rounds", fst_rounds);
    say("fsstress.reads", fst_reads);
    say("fsstress.err", fst_err);
    if (fst_err) {
        say("fsstress.err.op", fst_first_op);
        say("fsstress.err.no", fst_first_no);
    }
    say("fsstress.done", 1);
    return fst_err ? 1 : 0;
}
