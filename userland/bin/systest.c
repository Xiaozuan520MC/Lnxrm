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

/* End-to-end coverage of every callable number in
 * arch/lnxrm_syscalls.def, printing tag=value for an out-of-tree
 * checker.
 *
 * Not called here on purpose (their contract is asserted kernel-side):
 *  - 34 reboot / 40 shutdown end the machine on success;
 *  - 35 chdir / 36 getcwd would move this process's cwd under the steps
 *    after them -- driven from lsh instead;
 *  - 37 shm_open / 38 shm_unlink publish objects outliving the process
 *    (ktest/t_shm.c);
 *  - dipc_* need channels only the kernel creates (ktest/t_dipc.c).
 *
 * 39 arch_prctl runs last because it sleeps and forks; it restores both
 * bases to 0 so later calls see the state they would have without it.
 * Numbers above LNXRM_SYSCALL_LAST must answer -ENOSYS, checked at the end. */
#include "ulib.h"
#include "tlib/tlib.h"

/* argv[1] dispatch: the test suites in /bin are built into this one and
 * chosen by name.  A plain `systest` runs the syscall/fs/ipc suite below;
 * `systest ptest|relro|s4test|dltest` runs that suite alone.  Unknown words
 * fall through to the plain run so a mistyped argument cannot silently do
 * nothing. */
static int arg_is(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static volatile int got_sig;
static volatile int got_no;

/* /dev/fb0 opened once by main (as root) and shared with the fb tests
 * below; every fb call is an ioctl on this descriptor. */
static int fb_fd = -1;

static void on_sigusr1(int sig)
{
    got_sig = 1;
    got_no = sig;
}

static void on_segv(int sig)
{
    xputs("segv.caught=");
    xprinti(sig);
    xputs("\n");
}

static void say(const char *tag, long v)
{
    xputs(tag);
    xputs("=");
    xprinti(v);
    xputs("\n");
}

/* what the kernel says `pid`'s user space costs, in KiB -- the
 * answer to "who owns the RAM".  `peak_kib` and `state` are optional
 * out-parameters (-1 when the task is not in the table).  Only root may
 * call kps, so every user of this helper runs as root. */
static long ps_mem_kib(long pid, long *peak_kib, int *state)
{
    struct lnxrm_ps_entry p[32];
    long n = kps(p, 32);

    if (peak_kib) *peak_kib = -1;
    if (state) *state = -1;
    for (long i = 0; i < n; i++) {
        if (p[i].pid != pid) continue;
        if (peak_kib) *peak_kib = p[i].peak_kib;
        if (state) *state = p[i].state;
        return p[i].mem_kib;
    }
    return -1;
}

/* a sink that keeps stack frames "real" (written and read across the
 * recursive call) so the compiler can neither elide the frames nor turn the
 * recursion into a loop -- either would defeat the point of the test. */
static volatile unsigned char ustack_sink;

/* Recurse with a ~200-byte frame.  depth frames * ~216 bytes is well past the
 * 16 KiB the kernel maps up front, so reaching depth 0 proves the stack was
 * grown lazily on the way down.  The base case reads a sentinel that lives in
 * the *shallow* caller frame (a higher address, untouched by growth): getting
 * its value back at the top proves growth did not corrupt the original stack. */
static long ustack_recurse(int depth, volatile unsigned char *sentinel)
{
    volatile unsigned char frame[200];
    frame[0] = (unsigned char)depth;
    frame[199] = (unsigned char)(depth ^ 0x5A);
    ustack_sink = frame[0]; /* frame is live before the call */
    if (depth == 0) return *sentinel;
    long child = ustack_recurse(depth - 1, sentinel);
    ustack_sink = frame[199]; /* ... and after it: not a tail call */
    return child;
}

/* ---- 15 uname ---- */
static void t_uname(void)
{
    struct lnxrm_utsname u;
    long r = kuname(&u);
    say("uname.ret", r);
    xputs("uname ");
    xputs(u.sysname);
    xputs(" ");
    xputs(u.release);
    xputs(" ");
    xputs(u.machine);
    xputs("\n");
    say("uname.sysname", u.sysname[0] != 0);
    say("uname.nodename", u.nodename[0] != 0);
    say("uname.version", u.version[0] != 0);
}

/* ---- 9 getpid, 18 getppid ---- */
static void t_pids(void)
{
    long pid = kgetpid(), ppid = kgetppid();
    say("getpid", pid);
    say("getppid", ppid);
    say("getpid.gt0", pid > 0);
    say("getppid.gt0", ppid > 0);
}

/* ---- hello demo ----
 * Fork + sleep + exit-status + brk growth, with the results printed as
 * tags so the out-of-tree checker sees them like any other test. */
static void t_hello(void)
{
    int st = 0;
    long got;

    xputs("hello from userland!\n");
    say("hello.pid", kgetpid());

    long pid = kfork();
    if (pid == 0) {
        xputs("hello.child=");
        xprinti(kgetpid());
        xputs("\n");
        ksleep_ms(200, 0);
        kexit(7);
    }
    got = kwaitpid(pid, &st, 0);
    say("hello.wait", got == pid);
    say("hello.status", st); /* 7 */

    char *old = (char *)kbrk(0);
    char *nw = (char *)kbrk((long)old + 8192);
    say("hello.brk.grow", (long)nw - (long)old);
}

/* ---- 2 open, 4 lseek, 0 read, 3 close ---- */
static void t_open_seek_read(void)
{
    long fd = kopen("/README.md", 0);
    say("open.fd", fd);
    say("open.missing", kopen("/no-such-file", 0)); /* -2 ENOENT */
    say("close.badfd", kclose(123));                /* -9 EBADF */
    say("seek.set5", klseek(fd, 5, LNXRM_SEEK_SET));
    char b[16];
    long n = kread(fd, b, 15);
    b[n > 0 ? n : 0] = 0;
    say("read.after.seek", n);
    xputs("bytes=[");
    xputs(b);
    xputs("]\n");
    say("seek.end-4", klseek(fd, -4, LNXRM_SEEK_END));
    n = kread(fd, b, 15);
    b[n > 0 ? n : 0] = 0;
    say("read.at.end", n);
    xputs("bytes=[");
    xputs(b);
    xputs("]\n");
    say("seek.bad", klseek(fd, 0, 99));
    say("close", kclose(fd));
}

/* ---- 1 write: create, write, read back ---- */
static void t_write(void)
{
    kunlink("/st_w"); /* leftovers from an earlier run; errors ignored */
    long fd = kopen("/st_w", 0100 | 1 | 01000); /* O_CREAT(0100)|write-only(1)|O_TRUNC(01000) */
    say("write.open", fd);
    const char *msg = "systest-write";
    say("write.n", kwrite(fd, msg, 13));
    say("write.close", kclose(fd));

    fd = kopen("/st_w", 0);
    char b[32];
    long n = kread(fd, b, sizeof(b) - 1);
    b[n > 0 ? n : 0] = 0;
    say("write.readback", n);
    xputs("write.bytes=[");
    xputs(b);
    xputs("]\n");
    say("write.close2", kclose(fd));
    say("write.unlink", kunlink("/st_w")); /* 0 */
}

/* ---- 5 brk ---- */
static void t_brk(void)
{
    long base = kbrk(0);
    say("brk.base", base);
    say("brk.grow", kbrk(base + 8192) == base + 8192);
    say("brk.below.base", kbrk(base - 4096)); /* -12 ENOMEM */
    say("brk.shrink", kbrk(base) == base);
}

/* ---- 7 dup2 ---- */
static void t_dup2(void)
{
    long fd = kopen("/README.md", 0);
    long d = kdup2(fd, 7);
    say("dup2.fd7", d);            /* 7 */
    say("dup2.self", kdup2(7, 7)); /* 7 (same fd, no-op) */
    say("dup2.bad", kdup2(-1, 8)); /* -9 EBADF */
    char b[5];
    long n = kread(7, b, 4);
    b[n > 0 ? n : 0] = 0;
    say("dup2.read", n);
    xputs("dup2.bytes=[");
    xputs(b);
    xputs("]\n");
    say("dup2.close7", kclose(7));
    say("dup2.closeold", kclose(fd));
}

/* ---- 6 getdent ---- */
static void t_getdent(void)
{
    long fd = kopen("/", 0);
    struct lnxrm_dirent e;
    long inos = 0, cnt = 0;
    while (kgetdent(fd, &e, sizeof(e)) > 0) {
        cnt++;
        if (e.d_ino) inos++;
    }
    kclose(fd);
    say("dirent.total", cnt);
    say("dirent.with_ino", inos);

    /* a plain file is not a directory -> EBADF (-9) */
    long f = kopen("/README.md", 0);
    say("getdent.nondir", kgetdent(f, &e, sizeof(e)));
    kclose(f);
}

/* ---- 8 nanosleep: full sleep returns 0 with rem == 0 ---- */
static void t_sleep_full(void)
{
    struct lnxrm_timespec rem = {123, 456};
    long r = ksleep_ms(50, &rem);
    say("sleep.full.ret", r);
    say("sleep.full.sec", (long)rem.tv_sec);
    say("sleep.full.nsec", (long)rem.tv_nsec);
}

/* 14 kill: existence probe + checkpoints */
static void t_kill(void)
{
    say("kill.self.0", kkill(kgetpid(), 0));
    say("kill.9999.0", kkill(9999, 0));          /* -3 ESRCH */
    say("kill.badsig", kkill(kgetpid(), 99));    /* -22 EINVAL */
    /* pid 1 sits under kxld protection -- even root gets
     * EACCES (-13), for a real signal and for the probe alike. */
    say("kill.init.term", kkill(1, SIGTERM));    /* -13 */
    say("kill.init.0", kkill(1, 0));             /* -13 */
    /* control: the gate must still deliver to a same-uid
     * target.  Without this, "pid 1 refused" could equally mean
     * kill is simply broken -- "can kill" has to be proven too. */
    {
        long cp = kfork();
        if (cp == 0) {
            for (;;) ksleep_ms(1000, 0);
        }
        if (cp > 0) {
            int st = 0;
            say("kill.child.term", kkill(cp, SIGTERM));
            say("kill.child.wait", kwaitpid(cp, &st, 0));
            say("kill.child.status", st); /* -SIGTERM once delivered */
        }
    }
}

/* ---- 16 sigaction: catch a signal we send ourselves ---- */
static void t_sigaction(void)
{
    struct lnxrm_sigaction act, old;
    long r;
    act.sa_handler = (void *)on_sigusr1;
    act.sa_mask = 0;
    act.sa_flags = 0;
    act.sa_reserved = 0;
    old.sa_handler = 0;
    old.sa_mask = 0;
    old.sa_flags = 0;
    old.sa_reserved = 0;

    r = ksigaction(SIGUSR1, &act, &old);
    say("sigaction.new", r);
    say("sigaction.old.dfl", old.sa_handler == SIG_DFL);

    r = ksigaction(SIGKILL, &act, 0);
    say("sigaction.SIGKILL", r); /* must be -22 EINVAL */

    got_sig = 0;
    got_no = 0;
    kkill(kgetpid(), SIGUSR1);
    say("handler.ran", got_sig);
    say("handler.sig", got_no);
}

/* ---- 17 sigprocmask: block, raise, unblock ---- */
static void t_sigprocmask(void)
{
    uint64_t set = 1ULL << SIGUSR1;
    uint64_t oldm = 0xdead;
    long r = ksigprocmask(LNXRM_SIG_BLOCK, &set, &oldm);
    say("block.ret", r);
    say("block.old", (long)oldm);

    got_sig = 0;
    got_no = 0;
    kkill(kgetpid(), SIGUSR1);
    say("blocked.ran", got_sig); /* must be 0 */

    r = ksigprocmask(LNXRM_SIG_UNBLOCK, &set, 0);
    say("unblock.ret", r);
    say("unblocked.ran", got_sig); /* must be 1 */
    say("unblocked.sig", got_no);  /* must be 10 */
}

/* ---- 20 sigreturn outside a handler -> EINVAL ---- */
static void t_sigreturn_nohandler(void)
{
    say("sigreturn.nohandler", ksigreturn()); /* -22 EINVAL */
}

/* ---- 8 nanosleep cut short by a signal -> EINTR + remainder ---- */
static void t_sleep_eintr(void)
{
    struct lnxrm_sigaction act;
    act.sa_handler = (void *)on_sigusr1;
    act.sa_mask = 0;
    act.sa_flags = 0;
    act.sa_reserved = 0;
    ksigaction(SIGUSR1, &act, 0);

    long pid = kfork();
    if (pid == 0) {
        ksleep_ms(100, 0);
        kkill(kgetppid(), SIGUSR1);
        kexit(0);
    }
    struct lnxrm_timespec rem = {0, 0};
    got_sig = 0;
    long r = ksleep_ms(3000, &rem);
    say("sleep.eintr.ret", r); /* must be -4 (LNXRM_EINTR) */
    say("sleep.eintr.sec", (long)rem.tv_sec);
    say("sleep.eintr.nsec", (long)rem.tv_nsec);
    say("sleep.eintr.handler", got_sig);
    int st = 0;
    kwaitpid(pid, &st, 0);
}

/* ---- ASLR black box: exec /bin/aslrtest twice and compare the three
 * addresses it prints (image bias, initial RSP, first anonymous mmap). ---- */
static u64 hex_at(const char **pp)
{
    const char *p = *pp;
    while (*p == ' ') p++;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    u64 v = 0;
    for (;;) {
        char c = *p;
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        v = (v << 4) | (u64)d;
        p++;
    }
    *pp = p;
    return v;
}

static int aslr_capture(u64 out[3])
{
    int fds[2];
    if (kpipe(fds) < 0) return -1;

    long pid = kfork();
    if (pid == 0) {
        kdup2(fds[1], 1);
        kclose(fds[0]);
        kclose(fds[1]);
        char *av[] = {"/bin/aslrtest", 0};
        kexecve("/bin/aslrtest", av, 0);
        kexit(127);
    }
    kclose(fds[1]);

    char buf[128];
    size_t n = 0;
    while (n + 1 < sizeof(buf)) {
        long r = kread(fds[0], buf + n, sizeof(buf) - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    buf[n] = 0;
    kclose(fds[0]);

    int st = -1;
    if (kwaitpid(pid, &st, 0) < 0 || st != 0) return -1;

    const char *p = buf;
    while (*p && *p != ' ') p++; /* skip the "aslr" word */
    out[0] = hex_at(&p);
    out[1] = hex_at(&p);
    out[2] = hex_at(&p);
    return (out[0] && out[1] && out[2]) ? 0 : -1;
}

static void t_aslr_exec(void)
{
    u64 a[3], b[3];
    int ok = aslr_capture(a) == 0 && aslr_capture(b) == 0;
    say("aslr.capture", ok);
    if (!ok) return;
    int diff = (a[0] != b[0]) + (a[1] != b[1]) + (a[2] != b[2]);
    say("aslr.diff", diff);
}

/* sysfs st_ino is a counter, not a heap address: two stats of the same
 * attribute must agree, and neither may be the 0 "no inode" sentinel. */
static void t_sysfs_ino(void)
{
    struct lnxrm_stat a, b;
    long r1 = kstat("/sys/kernel/osrelease", &a);
    long r2 = kstat("/sys/kernel/osrelease", &b);
    say("sysfs.ino.ret", (r1 == 0 && r2 == 0));
    say("sysfs.ino.same", (r1 == 0 && r2 == 0 && a.st_ino == b.st_ino && a.st_ino != 0));
}

/* ---- 10 fork, 11 execve, 12 exit, 13 wait4 ---- */
static void t_fork_exec(void)
{
    long pid = kfork();
    if (pid == 0) {
        char *a[] = {"systest", "envchild", 0};
        char *e[] = {"FOO=bar", "PATH=/bin", 0};
        kexecve("/bin/systest", a, e);
        kexit(1); /* exec failed */
    }
    int st = 0;
    kwaitpid(pid, &st, 0);
    say("envchild.exit", st);
}

/* ---- 13 wait4 with WNOHANG (opts bit 0) ---- */
static void t_wait_wnohang(void)
{
    long pid = kfork();
    if (pid == 0) {
        ksleep_ms(300, 0);
        kexit(3);
    }
    int st = 0;
    long nh = kwaitpid(pid, &st, 1);
    say("wait.nohang", nh); /* 0 while the child still runs */
    int st2 = 0;
    long w = kwaitpid(pid, &st2, 0);
    say("wait.block", w);
    say("wait.code", st2); /* 3 */
}

/* ---- 19 ps fills the caller's buffer ---- */
static void t_ps(void)
{
    struct lnxrm_ps_entry procs[16];
    long n = kps(procs, 16);
    say("ps.count", n);
    /* idle must report the kxld tier (2), init (pid 1) root
     * (1) with uid 0 -- ps carries kind + uid up from the kernel. */
    {
        long idle_kind = -1, init_kind = -1, init_uid = -1;
        for (long i = 0; i < n; i++) {
            if (procs[i].pid == 0) idle_kind = procs[i].kind;
            if (procs[i].pid == 1) {
                init_kind = procs[i].kind;
                init_uid = procs[i].uid;
            }
        }
        say("ps.kind.idle", idle_kind);
        say("ps.kind.init", init_kind);
        say("ps.uid.init", init_uid);
    }
    for (long i = 0; i < n && i < 4; i++) {
        xputs("ps ");
        xprinti(procs[i].pid);
        xputs(" ");
        xprinti(procs[i].ppid);
        xputs(" ");
        xputs(procs[i].name);
        xputs("\n");
    }
}

/* ---- 22 diskinfo: packed 28-byte records ---- */
static void t_diskinfo(void)
{
#pragma pack(push, 1)
    struct disk_ent {
        char name[16];
        uint32_t sector_size;
        uint64_t num_sectors;
    };
#pragma pack(pop)
    struct disk_ent devs[8];
    long n = kdiskinfo(devs, 8);
    say("diskinfo.count", n);
    for (long i = 0; i < n && i < 4; i++) {
        xputs("disk ");
        xputs(devs[i].name);
        xputs(" sectors=");
        xprinti((long)devs[i].num_sectors);
        xputs(" secsize=");
        xprinti((long)devs[i].sector_size);
        xputs("\n");
    }
}

/* ---- 22 mkdir, 30 rename, 28 unlink, 29 rmdir ---- */
static void t_dir_ops(void)
{
    kunlink("/st_d/x"); /* clear leftovers, errors ignored */
    kunlink("/st_f");
    kunlink("/st_g");
    krmdir("/st_d");

    say("mkdir", kmkdir("/st_d"));                    /* 0 */
    long fd = kopen("/st_d/x", 0100 | 1 | 01000);
    say("create.in.dir", fd);
    say("write.in.dir", kwrite(fd, "x", 1));
    say("close.in.dir", kclose(fd));
    say("rmdir.notempty", krmdir("/st_d"));           /* -39 ENOTEMPTY */
    say("unlink.isdir", kunlink("/st_d"));            /* -1 EFAIL */
    say("unlink.child", kunlink("/st_d/x"));          /* 0 */
    say("rmdir.empty", krmdir("/st_d"));              /* 0 */

    fd = kopen("/st_f", 0100 | 1 | 01000);
    say("create.st_f", fd);
    say("close.st_f", kclose(fd));
    say("rename", krename("/st_f", "/st_g"));         /* 0 */
    say("rename.missing", krename("/st_no", "/st_h")); /* -2 ENOENT */
    say("rmdir.onfile", krmdir("/st_g"));             /* -20 ENOTDIR */
    say("unlink.file", kunlink("/st_g"));             /* 0 */
    say("unlink.missing", kunlink("/st_g"));          /* -2 ENOENT */
}

/* an overlong path is refused, never truncated
 * abs_path() normalises a relative path into a 128-byte scratch
 * buffer.  Dropping the overflow instead of refusing it would make the
 * kernel look up a *different* file than the one named.  The relative
 * control below is the other half of the test: it proves a path that
 * does fit still reaches the filesystem, so "refuse everything"
 * cannot pass these assertions. */
static void t_path_limits(void)
{
    char toolong[200];
    size_t i;
    for (i = 0; i + 1 < sizeof(toolong); i++) toolong[i] = 'a';
    toolong[sizeof(toolong) - 1] = 0;

    say("path.rel.mkdir", kmkdir("/st_rel"));                  /* 0 */
    long fd = kopen("st_rel/x", 0100 | 1 | 01000);             /* relative */
    say("path.rel.open", fd);                                  /* >= 0 */
    if (fd >= 0) say("path.rel.close", kclose(fd));            /* 0 */

    say("path.toolong.open", kopen(toolong, 0));               /* -36 */
    say("path.toolong.mkdir", kmkdir(toolong));                /* -36 */
    say("path.toolong.unlink", kunlink(toolong));              /* -36 */
    say("path.toolong.rename", krename("st_rel", toolong));    /* -36 */
    say("path.toolong.rename2", krename(toolong, "st_rel"));   /* -36 */

    say("path.rel.unlink", kunlink("st_rel/x"));               /* 0 */
    say("path.rel.rmdir", krmdir("st_rel"));                   /* 0 */
}

/* one surface, one owner
 * CAP_FB answers "may this process draw at all"; it cannot answer
 * "which of two privileged processes is talking to the screen".
 * That is the owner gate, and it is checked here FIRST -- before
 * the primitives below touch anything -- because the whole point is
 * that the surface starts out free.
 *
 * The parent never draws in this block: ownership ends with the
 * holder's exit, so the holder has to be somebody who can leave,
 * while the parent has to outlive every step to report them.  Every
 * ordering comes from waitpid rather than from a sleep, so each
 * child's lines are on the console before its parent's waitpid can
 * return -- nothing here can be asserted out of order, on any
 * number of CPUs. */
/* The mmap door, end to end.  The kernel describes the stored pixel and
 * never names a colour format; this side packs 0x00RRGGBB by that
 * description, writes into the mapped surface and presents the box.  The
 * check is byte-level: recompute the expected pixels from the SAME
 * descriptor and compare with what landed in the mapping. */
static void t_fb_blit(void)
{
    struct lnxrm_fb_layout l;
    say("fb.blit.layout", kfb_layout(fb_fd, &l));
    say("fb.blit.pxsz", l.pxsz);
    say("fb.blit.mappable", (l.flags & LNXRM_FB_LAYOUT_MAPPABLE) != 0);
    if (l.width == 0 || !l.pxsz || !(l.flags & LNXRM_FB_LAYOUT_MAPPABLE)) {
        say("fb.blit.skip", 1); /* headless or single buffered */
        return;
    }

    long bytes = (long)l.pitch * l.height;
    void *map = kfb_map(fb_fd, bytes);
    say("fb.blit.map", map != NULL);
    if (!map) return;

    /* keep clear of the prompt text: a 4x4 block near the bottom-right */
    u32 w = 4, h = 4;
    u32 x = l.width > w + 8 ? l.width - w - 8 : 0;
    u32 y = l.height > h + 8 ? l.height - h - 8 : 0;
    static const u32 rgb[16] = {
        0x00ff0000, 0x0000ff00, 0x000000ff, 0x00ffffff,
        0x00000000, 0x00808080, 0x00ffff00, 0x0000ffff,
        0x00ff00ff, 0x00123456, 0x00abcdef, 0x00f0f0f0,
        0x00c03030, 0x0030c030, 0x003030c0, 0x00010203,
    };
    long ret = kfb_blit(fb_fd, map, &l, rgb, x, y, w, h, w);

    /* Recompute every stored byte from the descriptor and compare.  This
     * happens before the next console line: printing scrolls the screen,
     * which moves the very pixels just written. */
    int same = 1;
    for (u32 row = 0; row < h; row++) {
        for (u32 col = 0; col < w; col++) {
            const u8 *p = (const u8 *)map + (u64)(y + row) * l.pitch +
                          (u64)(x + col) * l.pxsz;
            u32 want = kfb_pack_px(&l, rgb[row * w + col]);
            for (u32 b = 0; b < l.pxsz; b++)
                if (p[b] != (u8)(want >> (8 * b))) same = 0;
        }
    }
    say("fb.blit.ret", ret);
    say("fb.blit.bytes", same);

    /* a box outside the mode is refused, not clipped */
    say("fb.blit.oob", kfb_blit(fb_fd, map, &l, rgb, l.width, l.height, 1, 1, 1));
    say("fb.blit.unmap", kfb_unmap(map, bytes));
}

static void t_fb_owner(void)
{
    int st = 0;
    long op = kfork();
    if (op == 0) {
        /* the holder: claim by drawing, then outlive a failed attempt */
        struct lnxrm_fb_rect mine = {0, 0, 8, 8, 0x002266cc};
        say("fb.owner.grab", kfb_fill(fb_fd, &mine)); /* 0: nobody held it */

        long dp = kfork();
        if (dp == 0) {
            struct lnxrm_fb_rect theirs = {0, 0, 8, 8, 0x00cc2222};
            /* root, so CAP_FB is not what turns this down: -13 here
             * is the owner gate, and the kernel logs which pids */
            say("fb.owner.denied", kfb_fill(fb_fd, &theirs));
            kexit(0);
        }
        kwaitpid(dp, &st, 0); /* the refusal is on the console by now */

        /* the loser exiting released nothing: it was never the
         * holder, so the holder still draws on its own surface */
        say("fb.owner.held", kfb_fill(fb_fd, &mine)); /* 0 */
        kexit(0); /* ...and only now does it stop holding it */
    }
    kwaitpid(op, &st, 0); /* the holder is gone */

    long rp = kfork();
    if (rp == 0) {
        struct lnxrm_fb_rect r = {0, 0, 8, 8, 0x00cc2222};
        say("fb.owner.released", kfb_fill(fb_fd, &r)); /* 0: free for the next one */
        kexit(0);
    }
    kwaitpid(rp, &st, 0);
}

/* ---- 24-28 framebuffer: report the mode, then touch every primitive ----
 * The kernel clips every draw to the visible area, so an off-screen
 * rectangle is a no-op rather than a fault -- that is what
 * fb.clipped below proves.  When no framebuffer was set up (headless)
 * fb_info still succeeds with width == 0 and the draws do nothing. */
static void t_fb_draw(void)
{
    struct lnxrm_fb_info info = {0, 0, 0, 0};
    say("fb.info.ret", kfb_info(fb_fd, &info));
    say("fb.info.w", info.width);
    say("fb.info.h", info.height);
    say("fb.info.bpp", info.bpp);
    say("fb.info.pitch", info.pitch);
    say("fb.info.sane", info.width == 0 || (info.height > 0 && info.pitch >= info.width));

    struct lnxrm_fb_rect r = {0, 0, 64, 16, 0x002266cc}; /* RGB blue block */
    say("fb.fill", kfb_fill(fb_fd, &r));
    struct lnxrm_fb_rect off = {info.width + 16, info.height + 16, 64, 64, 0x00cc2222};
    say("fb.clipped", kfb_fill(fb_fd, &off)); /* outside the screen: 0, no write */

    struct lnxrm_fb_char ch = {8, 8, 'X', 0x00ffffff, 0x00000000}; /* white X */
    say("fb.char", kfb_char(fb_fd, &ch));
    struct lnxrm_fb_str str = {8, 32, 0x0033ff66, 0x00000000, "systest"};
    say("fb.puts", kfb_puts(fb_fd, &str));
    say("fb.clear", kfb_clear(fb_fd, 0x00000000));
    say("fb.badptr", kfb_info(fb_fd, (struct lnxrm_fb_info *)0x10)); /* -14 EFAULT */
}

/* checkpoints: the capability gates, seen from below
 * Everything above ran as root, which proves nothing about a gate:
 * cred_capable() short-circuits on kind >= CRED_ROOT, so root holds
 * every capability by construction.  A forked child drops to the
 * plain-user tier with setuid(1000) -- one way, capabilities cleared
 * -- and then hits each checkpoint.  The parent stays root, watches
 * the drop land through ps, and re-runs the same calls as the
 * control: "child refused" only means something if root is allowed. */
static void t_cap_gates(void)
{
#pragma pack(push, 1)
    struct disk_ent { /* 28 bytes on the wire, no padding (ABI) */
        char name[16];
        uint32_t sector_size;
        uint64_t num_sectors;
    };
#pragma pack(pop)

    long cp = kfork();
    if (cp == 0) {
        say("setuid.drop", ksetuid(1000)); /* 0: root may name any uid */
        say("setuid.regain", ksetuid(0));   /* -13: the drop is one way */
        say("setuid.again", ksetuid(1000)); /* 0: already there */

        struct lnxrm_ps_entry procs[4];
        say("user.ps", kps(procs, 4)); /* -13 CAP_SYS_ADMIN */

        struct disk_ent devs[4];
        say("user.diskinfo", kdiskinfo(devs, 4)); /* -13 CAP_SYS_ADMIN */

        /* CAP_FB is checked when /dev/fb0 is opened, not per request.
         * The child inherits the parent's descriptor, so it hands that
         * back first: the fresh open is what the demoted tier is
         * refused, and no descriptor means no surface. */
        if (fb_fd >= 0) kclose(fb_fd);
        say("user.fb.open", kopen("/dev/fb0", 2)); /* -13 CAP_FB */

        /* the kill gate reads the tier as well: a different uid with
         * no CAP_KILL puts the root parent out of reach, while a
         * same-uid probe on itself still answers 0 */
        say("user.kill.parent", kkill(kgetppid(), SIGTERM)); /* -13 */
        say("user.kill.self", kkill(kgetpid(), 0));          /* 0 */
        /* and a broadcast is CAP_KILL on its own -- refused whole,
         * for delivery and for the sig==0 probe alike */
        say("user.kill.all", kkill(-1, SIGTERM)); /* -13 */
        say("user.kill.all.probe", kkill(-1, 0)); /* -13 */

        /* The raw input devices are /dev character nodes: the open
         * itself is the CAP_SYS_ADMIN gate, so a demoted tier never gets a
         * descriptor to read, write or ioctl. */
        say("user.kbd.open", kopen("/dev/kbd0", 2));   /* -13 */
        say("user.mouse.open", kopen("/dev/mouse0", 2)); /* -13 */
        say("user.input.open", kopen("/dev/input0", 2)); /* -13 */
        say("user.ps2.open", kopen("/dev/ps2-kbd", 2));  /* -13 */

        kexit(0);
    }

    if (cp > 0) {
        /* Two rules keep this block's lines from interleaving with
         * the child's on the shared console:
         *  1. capture the ps snapshot SILENTLY -- the child is the
         *     one printing right now;
         *  2. print nothing until waitpid returns, i.e. until the
         *     child has exited with every one of its lines written.
         * The snapshot must happen before the reap: after waitpid the
         * slot is recycled and no longer the child, so poll for the
         * drop instead of sleeping blind (a fixed delay would race
         * it on -smp 1).  A zombie keeps its cred, so finding the
         * drop is guaranteed whether the child is still running or
         * already exited. */
        long kind = -1, uid = -1;
        for (int i = 0; i < 100 && kind != LNXRM_CRED_USER; i++) {
            struct lnxrm_ps_entry snap[16];
            long n = kps(snap, 16);
            kind = -1;
            uid = -1;
            for (long j = 0; j < n; j++) {
                if (snap[j].pid != cp) continue;
                kind = snap[j].kind;
                uid = snap[j].uid;
            }
            if (kind != LNXRM_CRED_USER) ksleep_ms(10, 0);
        }

        int st = 0;
        say("user.reap", kwaitpid(cp, &st, 0) > 0);
        say("user.exit", st);
        say("ps.kind.user", kind); /* 0 = LNXRM_CRED_USER */
        say("ps.uid.user", uid);   /* 1000 */

        /* control: the same calls still work as root */
        struct lnxrm_ps_entry rprocs[4];
        say("root.ps", kps(rprocs, 4) > 0);
        struct disk_ent rdevs[4];
        say("root.diskinfo", kdiskinfo(rdevs, 4) > 0);
        struct lnxrm_fb_info rinfo = {0, 0, 0, 0};
        say("root.fb.info", kfb_info(fb_fd, &rinfo));
        say("root.fb.clear", kfb_clear(fb_fd, 0));
        /* CAP_KILL on the broadcast: only the sig==0 probe, so the
         * control cannot terminate the shell sitting above us */
        say("root.kill.all.probe", kkill(-1, 0));
    }
}

/* ---- the permission model, seen from both sides ----
 *
 * The root half builds a fixture tree and proves the owner-side calls
 * (umask, chmod, chown, access, fstat/fchmod) land.  The child half drops
 * to uid/gid 1000 -- the tier the capability checkpoints already use --
 * and hits each gate: a private file, a writable file, a directory it may
 * not modify, a sticky directory, and a 0000 search path.  Finally, root
 * execs a 04755 program owned by uid 1000; whoami reports the euid it
 * actually got, which is the only visible proof the set-user-ID bit was
 * applied.
 *
 * Everything here prints `perm.*=value`; the child prints before it
 * exits and the parent prints only after reap, so the console stays
 * legible on -smp 1. */
static char perm_stack[8192] __attribute__((aligned(16)));
static volatile int perm_tid;
static volatile int perm_thr_set;
static volatile int perm_thr_go;

/* A sibling thread's setresuid must move the whole thread group. */
static void t_perm_thread_group(void)
{
    int st = -1;
    long cp = kfork();
    if (cp == 0) {
        perm_tid = 0;
        perm_thr_set = 0;
        perm_thr_go = 0;
        long tid = kclone(LNXRM_CLONE_VM | LNXRM_CLONE_FS | LNXRM_CLONE_FILES |
                              LNXRM_CLONE_SIGHAND | LNXRM_CLONE_THREAD |
                              LNXRM_CLONE_CHILD_SETTID |
                              LNXRM_CLONE_CHILD_CLEARTID,
                          perm_stack + sizeof(perm_stack), 0, (int *)&perm_tid, 0);
        if (tid == 0) {
            ksetresgid(1000, 1000, 1000);
            ksetresuid(1000, 1000, 1000);
            perm_thr_set = 1;
            while (!perm_thr_go) ksleep_ms(2, 0);
            kexit(0);
        }
        for (int i = 0; i < 300 && !perm_thr_set; i++) ksleep_ms(5, 0);
        say("perm.thread.set", perm_thr_set);
        say("perm.thread.euid", kgeteuid());
        say("perm.thread.egid", kgetegid());
        perm_thr_go = 1;
        kfutex((int *)&perm_tid, LNXRM_FUTEX_WAIT, (int)tid);
        kexit(0);
    }
    say("perm.thread.reap", kwaitpid(cp, &st, 0) > 0);
    say("perm.thread.exit", st);
}

static void t_perm(void)
{
    struct lnxrm_stat st;

    /* The shell started with umask 022; every create below is measured
     * against it.  (Set it explicitly so a caller's environment cannot
     * change what this case means.) */
    u32 oldmask = (u32)kumask(022);
    say("perm.umask.old", (long)oldmask);

    kmkdir("/pt");
    kchmod("/pt", 0755);

    static const struct { const char *p; u32 mode; } files[] = {
        { "/pt/root600", 0600 },
        { "/pt/root644", 0644 },
        { "/pt/root666", 0666 },
        { "/pt/um", 0666 },
    };
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++)
        kopenat(LNXRM_AT_FDCWD, files[i].p, LNXRM_O_CREAT | 1 | 01000,
                (int)files[i].mode); /* O_WRONLY | O_TRUNC */

    kmkdir("/pt/rootdir");
    kmkdir("/pt/dir0777");
    kchmod("/pt/dir0777", 0777);
    kmkdir("/pt/sticky");
    kchmod("/pt/sticky", 01777);
    kmkdir("/pt/nosearch");
    kchmod("/pt/nosearch", 0000);
    kopenat(LNXRM_AT_FDCWD, "/pt/rootdir/f", LNXRM_O_CREAT | 1 | 01000, 0644);
    kopenat(LNXRM_AT_FDCWD, "/pt/dir0777/f", LNXRM_O_CREAT | 1 | 01000, 0644);
    kopenat(LNXRM_AT_FDCWD, "/pt/sticky/f", LNXRM_O_CREAT | 1 | 01000, 0644);

    /* O_CREAT mode 0666 through umask 022 lands at 0644. */
    say("perm.umask.mode",
        kstat("/pt/um", &st) == 0 ? (long)(st.st_mode & 0777) : -1);

    /* owner-side calls */
    say("perm.chmod", kchmod("/pt/root600", 0600));
    say("perm.stat.mode",
        kstat("/pt/root600", &st) == 0 ? (long)(st.st_mode & 0777) : -1);
    say("perm.chown", kchown("/pt/root600", 0, 0));
    say("perm.access.root", kaccess("/pt/root600", LNXRM_R_OK));
    say("perm.access.none", kaccess("/pt/no-such", LNXRM_F_OK)); /* -ENOENT */

    long fd = kopen("/pt/root600", 2); /* O_RDWR */
    say("perm.fstat", kfstat(fd, &st) == 0 && st.st_ino != 0);
    say("perm.fchmod", kfchmod(fd, 0640));
    kclose(fd);
    say("perm.fchmod.visible",
        kstat("/pt/root600", &st) == 0 && (st.st_mode & 0777) == 0640);

    /* the unprivileged view */
    long cp = kfork();
    if (cp == 0) {
        long f;

        say("perm.child.setgid", ksetgid(1000));
        say("perm.child.setuid", ksetuid(1000));
        say("perm.child.uid", kgetuid());
        say("perm.child.euid", kgeteuid());
        say("perm.child.gid", kgetgid());
        say("perm.child.egid", kgetegid());

        f = kopen("/pt/root600", 0);
        say("perm.child.read600", f); /* -13 */
        if (f >= 0) kclose(f);
        f = kopen("/pt/root644", 0);
        say("perm.child.read644", f >= 0);
        if (f >= 0) kclose(f);
        f = kopen("/pt/root644", 1);
        say("perm.child.write644", f); /* -13 */
        if (f >= 0) kclose(f);
        f = kopen("/pt/root666", 1);
        say("perm.child.write666", f >= 0);
        if (f >= 0) kclose(f);

        say("perm.child.chmod", kchmod("/pt/root644", 0600)); /* -13 */
        say("perm.child.chown", kchown("/pt/root644", 1000, (u32)-1)); /* -13 */
        say("perm.child.access.r", kaccess("/pt/root644", LNXRM_R_OK));
        say("perm.child.access.w", kaccess("/pt/root644", LNXRM_W_OK)); /* -13 */
        say("perm.child.access.x", kaccess("/pt/root644", LNXRM_X_OK)); /* -13 */

        say("perm.child.unlink.ro", kunlink("/pt/rootdir/f")); /* -13 */
        say("perm.child.unlink.rw", kunlink("/pt/dir0777/f")); /* 0 */
        say("perm.child.sticky.no", kunlink("/pt/sticky/f"));  /* -13 */

        f = kopenat(LNXRM_AT_FDCWD, "/pt/sticky/own",
                    LNXRM_O_CREAT | 1 | 01000, 0644);
        say("perm.child.sticky.own", f >= 0 ? kunlink("/pt/sticky/own") : f);
        if (f >= 0) kclose(f);

        say("perm.child.mkdir", kmkdir("/pt/sub"));      /* -13 */
        say("perm.child.chdir", kchdir("/pt/nosearch")); /* -13 */

        f = kopenat(LNXRM_AT_FDCWD, "/pt/dir0777/new",
                    LNXRM_O_CREAT | 1 | 01000, 0666);
        say("perm.child.create.rw", f >= 0);
        if (f >= 0) kclose(f);
        say("perm.child.create.mode",
            kstat("/pt/dir0777/new", &st) == 0 ? (long)(st.st_mode & 0777) : -1);
        kexit(0);
    }

    int st2 = -1;
    say("perm.child.reap", kwaitpid(cp, &st2, 0) > 0);
    say("perm.child.exit", st2);

    /* set-user-ID exec: a 04755 program owned by uid 1000, run by root.
     * whoami prints the ids it ended up with. */
    say("perm.suid.chown", kchown("/bin/whoami", 1000, 1000));
    say("perm.suid.chmod", kchmod("/bin/whoami", 04755));
    long ep = kfork();
    if (ep == 0) {
        char *av[2];
        av[0] = (char *)"/bin/whoami";
        av[1] = 0;
        long r = kexecve("/bin/whoami", av, 0);
        kexit(r < 0 ? 9 : 1); /* only reachable when exec refused */
    }
    st2 = -1;
    say("perm.suid.reap", kwaitpid(ep, &st2, 0) > 0);
    say("perm.suid.exit", st2); /* 0 when whoami ran */
    t_perm_thread_group();
    say("perm.done", 1);
}

/* ---- numbers past LNXRM_SYSCALL_LAST and unknown ones -> -38 ---- */
static void t_enosys(void)
{
    static const long past_table[] = {
        LNXRM_SYSCALL_LAST + 1, LNXRM_SYSCALL_LAST + 2, LNXRM_SYSCALL_LAST + 3,
    };
    for (int i = 0; i < (int)(sizeof(past_table) / sizeof(past_table[0])); i++) {
        xputs("past.");
        xprinti(past_table[i]);
        xputs("=");
        xprinti(syscall1(past_table[i], 0));
        xputs("\n");
    }
    say("unknown.99", syscall1(99, 0));
}

/* ---- environ is published by crt0 ---- */
static void t_environ(void)
{
    xputs("environ=");
    xphex((u64)environ);
    xputs("\n");
}

/* ---- NX: brk pages are mapped non-executable ----
 * A `ret` sitting in a heap page must #PF (instruction fetch from an
 * XD page) instead of returning: if it were executable the child would
 * print nx.nofault and exit 9.  The page is written before the fork, so
 * the test also proves dup_user_aspace() carries PG_NX across. */
static void t_nx_brk(void)
{
    long base = kbrk(0);
    if (kbrk(base + 4096) == base + 4096) {
        volatile unsigned char *code = (volatile unsigned char *)base;
        code[0] = 0xc3; /* ret */
    }
    long pid = kfork();
    if (pid == 0) {
        void (*volatile jump)(void) = (void (*)(void))base;
        jump(); /* NX page -> #PF -> SIGSEGV */
        xputs("nx.nofault\n");
        kexit(9); /* not reached */
    }
    int st = 0;
    long w = kwaitpid(pid, &st, 0);
    say("nx.waitpid", w);
    say("nx.status", st); /* must be -SIGSEGV */
    kbrk(base);           /* give the heap page back */
}

/* ---- CR0.WP / W^X: a read() into a read-only segment must be refused
 * copy_to_user() checks the destination's R/W bit instead of storing
 * through it: under CR0.WP that store would #PF in ring 0, and without WP
 * it silently overwrote the process's own segments.  The buffer is
 * const -> .rodata -> mapped read-only by the ELF loader. */
static void t_wx_readonly(void)
{
    static const volatile char rodst[8] = {'A', 'A', 'A', 'A', 'A', 'A', 'A', 0};
    long fd = kopen("/README.md", 0);
    say("read.ro.fd", fd);
    say("read.ro.ret", fd >= 0 ? kread(fd, (void *)rodst, 4) : -100);
    say("read.ro.untouched", rodst[0] == 'A' && rodst[3] == 'A');
    if (fd >= 0) kclose(fd);
}

/* ---- sigaction(SIGSEGV): the #PF path must deliver, not kill ---- */
static void t_sigsegv(void)
{
    long pid = kfork();
    if (pid == 0) {
        struct lnxrm_sigaction act;
        act.sa_handler = (void *)on_segv;
        act.sa_mask = 0;
        act.sa_flags = 0;
        act.sa_reserved = 0;
        ksigaction(SIGSEGV, &act, 0);

        volatile unsigned long bogus = 0x10;
        *(volatile char *)bogus = 1; /* #PF -> handler -> return -> #PF -> kill */
        xputs("segv.nofault\n");
        kexit(9); /* not reached */
    }
    int st = 0;
    long w = kwaitpid(pid, &st, 0);
    say("segv.waitpid", w);
    say("segv.status", st); /* must be -SIGSEGV */
}

/* brk to the point of failure, then give it all back
 * Growing the heap must stop at ENOMEM and unwind everything it had
 * already mapped (brk_cur never moved, so a later shrink would not
 * find those pages), and the kernel must still work afterwards.  The
 * frames come straight back: this block deliberately empties the
 * buddy, so anything left over would break the rest of the run. */
static void t_brk_oom(void)
{
    long base = kbrk(0);
    long cur = base;
    long step = 8L << 20;
    long rounds = 0, last = 0;

    for (;;) {
        last = kbrk(cur + step);
        if (last != cur + step) break; /* -12: out of frames */
        cur = last;
        if (++rounds > 4096) {         /* never spin, even if the box */
            last = -999;               /* somehow has terabytes        */
            break;
        }
    }
    say("brk.oom", last);                       /* -12 ENOMEM */
    say("brk.oom.rounds", rounds);              /* 8 MiB chunks handed out */
    say("brk.shrink", kbrk(base) == base);      /* all of them back */

    /* the machine still has to be able to run a process after that.
     * The child exits *before* the parent reports: a say() here in both
     * processes races the two writes for the serial line, and an
     * interleaved "brk.after.fork=…=0" garbles the value the gate greps. */
    long p = kfork();
    if (p == 0) kexit(0);
    say("brk.after.fork", p);
    if (p > 0) {
        int st = 0;
        kwaitpid(p, &st, 0);
        say("brk.after.status", st);
    }
}

/* brk quota + per-task memory accounting
 * Four claims:
 *   (a) ps reports exactly the pages brk maps -- 8 MiB in is 8192 KiB
 *       out, and the number returns to where it started on a shrink;
 *   (b) mem_peak remembers the high-water mark after the heap is back
 *       to size, which is how "who ballooned" is answered for a
 *       process that has since tidied up;
 *   (c) a plain user stops at the 64 MiB quota with ENOMEM -- a
 *       ceiling, not the buddy running dry: this box has 256 MiB and
 *       the same loop as root drains all of it (the brk.oom block
 *       above).  The parent's own account must not move;
 *   (d) the dead child's account dies with its address space, so the
 *       next fork gets a slot that starts at the parent's size rather
 *       than at the 64 MiB the previous occupant held.
 * Only root may call kps, so the measuring half runs as root and the
 * child reports what brk itself told it. */
static void t_brk_quota(void)
{
    long peak = -1, m0 = ps_mem_kib(kgetpid(), &peak, 0);
    long base = kbrk(0);

    say("mem.kib.base", m0); /* image + stack + restorer, nothing else */
    /* the block just drained the buddy and gave it all back: a
     * peak that tracked it must still be showing ~200 MiB */
    say("mem.peak.kib", peak);

    say("mem.grow8m", kbrk(base + (8L << 20)) == base + (8L << 20));
    long m1 = ps_mem_kib(kgetpid(), 0, 0);
    say("mem.delta.kib", m1 - m0); /* exactly 8192: 2048 pages */
    say("mem.shrink", kbrk(base) == base);
    long m2 = ps_mem_kib(kgetpid(), 0, 0);
    say("mem.back", m2 == m0); /* 1 */
    say("mem.peak.holds", peak >= m1 && peak > 4 * m0);

    long cp = kfork();
    if (cp == 0) {
        /* drop to the plain-user tier (one way, caps cleared), then
         * burn heap in 1 MiB steps until the quota refuses.  This is
         * the acceptance case: ENOMEM from a ceiling, still alive,
         * and nowhere near the ~200 MiB it would take to empty the
         * buddy the way root does above. */
        say("quota.drop", ksetuid(1000));
        long cur = kbrk(0), last = 0, rounds = 0;
        for (;;) {
            last = kbrk(cur + (1L << 20));
            if (last != cur + (1L << 20)) break;
            cur = last;
            if (++rounds > 4096) { last = -999; break; }
        }
        say("quota.oom", last);          /* -12 ENOMEM */
        say("quota.rounds", rounds);     /* 63: 1 MiB steps up to 64 MiB */
        say("quota.alive", kbrk(0) > 0); /* 1: kernel and process survive */
        /* a ceiling must still allow the heap to be given back */
        say("quota.shrink", kbrk(cur - 4096) == cur - 4096);
        kexit(0);
    }

    /* a zombie keeps its pages until it is reaped, so the child's
     * final size is readable once it stops running */
    long cm = -1, cpk = -1;
    for (int i = 0; cp > 0 && i < 500 && cm < 0; i++) {
        int st = -1;
        long m = ps_mem_kib(cp, &cpk, &st);
        if (st == LNXRM_TS_ZOMBIE && m >= 0) cm = m;
        else ksleep_ms(10, 0);
    }
    say("quota.mem.kib", cm); /* stopped just under 64 MiB */
    say("quota.mem.peak", cpk);
    say("mem.parent.unchanged", ps_mem_kib(kgetpid(), 0, 0) == m0);
    if (cp > 0) {
        int st = 0;
        say("mem.reap", kwaitpid(cp, &st, 0) > 0);
        say("mem.status", st); /* 0 */
    }

    /* (d) the account went with the address space: the recycled slot
     * reports the parent's size, not the 64 MiB the dead task held */
    long c2 = kfork();
    if (c2 == 0) kexit(0);
    long c2m = -1;
    for (int i = 0; c2 > 0 && i < 500 && c2m < 0; i++) {
        int st = -1;
        long m = ps_mem_kib(c2, 0, &st);
        if (st >= 0) c2m = m;
        else ksleep_ms(10, 0);
    }
    say("mem.slot.clean", c2m == m0); /* 1 */
    if (c2 > 0) {
        int st = 0;
        kwaitpid(c2, &st, 0);
    }
}

/* ---- lazy user stack growth ----
 * The kernel maps only 16 KiB of stack at exec.  Fork a child that
 * recurses with ~200-byte frames deep enough to need ~110 KiB: without
 * lazy growth the child would #PF (not-present below the stack) and die
 * of SIGSEGV, never reaching the sentinel read at the deepest frame --
 * so surviving with status 0 is the proof the kernel grew the stack. */
static void t_stack_grow(void)
{
    volatile unsigned char sentinel = 0x77;
    long pid = kfork();
    if (pid == 0) {
        long r = ustack_recurse(512, &sentinel);
        kexit(r == 0x77 ? 0 : 1);
    }
    int st = 0;
    long w = kwaitpid(pid, &st, 0);
    say("ustack.waitpid", w);
    say("ustack.status", st); /* 0 = deep recursion survived */
}

/* sync hands every cached dirty sector to the device
 * The kernel-side ktest proves bytes land (direct device read); here
 * the userland door itself must answer 0 and leave the volume
 * useful: a staged write, then sync, then the data reads back. */
static void t_sync(void)
{
    long fd = kopen("/st_27", 0100 | 1 | 01000); /* O_CREAT|write|O_TRUNC */
    long w = -1;
    if (fd >= 0) {
        w = kwrite(fd, "sync-durable", 12);
        long r = ksync();
        say("sync.ret", r);
        say("sync.wrote", w);
        kclose(fd);
    }
    say("sync.open", fd);
    kunlink("/st_27");
}

/* ---- /dev/kbd0: the input stream, exercised from ring 3 ----
 * The harness types only between steps, so plain kbd info reports an
 * empty ring; the inject->get->EAGAIN roundtrip then runs against the
 * synthesized 'kbd0' (last-4 comparison, so stray console traffic
 * before the inject would distort counts instead of hiding). */
static void t_kbd(void)
{
    long fd = kopen("/dev/kbd0", 2);
    say("kbd.open", fd);
    if (fd < 0) return;

    struct lnxrm_kbd_info ki = {0};
    say("kbd.info.ret", kioctl(fd, LNXRM_KBDIO_INFO, (u64)&ki));
    say("kbd.info.pending0", ki.pending);
    say("kbd.info.capacity", ki.capacity);
    say("kbd.info.sane", ki.pending <= ki.capacity && ki.dropped <= ki.pushed_total);

    if (ki.pending != 0) {
        say("kbd.skip", 1); /* typed-ahead bytes: never drain the sh's */
    } else {
        static const char msg[] = "kbd0";
        char c;
        say("kbd.get.empty", kread(fd, &c, 1)); /* -11: nothing pending */
        say("kbd.inject", kwrite(fd, msg, 4));
        long last[4];
        long n = 0, err = 0;
        for (;;) {
            long r = kread(fd, &c, 1);
            if (r == LNXRM_EAGAIN) break;
            if (r < 0) { err = r; break; }
            if (n > 4096) break;
            last[n++ & 3] = (unsigned char)c;
        }
        say("kbd.drain.n", n);
        int ok = (n >= 4);
        for (int i = 0; ok && i < 4; i++)
            if (last[i] != msg[i]) ok = 0;
        say("kbd.roundtrip", ok ? 1 : 0);
        say("kbd.eagain.after", err ? err : kread(fd, &c, 1));
        say("kbd.info.pending1",
            kioctl(fd, LNXRM_KBDIO_INFO, (u64)&ki) == 0 ? (long)ki.pending : -1);
    }
    kclose(fd);
}

/* ---- /dev/mouse0: the aux pointer's read-only surface ----
 * Headless boot: no aux bytes exist, so the ring stays empty; the
 * same typed-ahead tolerance as the kbd block (skip, never drain)
 * keeps real hardware honest too. */
static void t_mouse(void)
{
    struct lnxrm_mouse_info mi = {0};
    struct lnxrm_mouse_state ev = {0};
    long fd = kopen("/dev/mouse0", 2);
    say("mouse.open", fd);
    if (fd < 0) return;

    say("mouse.info.ret", kioctl(fd, LNXRM_MOUSEIO_INFO, (u64)&mi));
    say("mouse.info.pending0", mi.pending);
    say("mouse.info.capacity", mi.capacity);
    say("mouse.info.sane",
        mi.pending <= mi.capacity && mi.dropped <= mi.packets_total &&
        mi.moved_total <= mi.packets_total);
    if (mi.pending != 0) {
        say("mouse.skip", 1); /* a real pointer: leave its events alone */
    } else {
        say("mouse.get.empty", kread(fd, &ev, sizeof(ev))); /* -11: nothing pending */
        say("mouse.info.pending1",
            kioctl(fd, LNXRM_MOUSEIO_INFO, (u64)&mi) == 0 ? (long)mi.pending : -1);
    }
    say("mouse.info.inited", mi.inited);
    kclose(fd);
}

/* ---- /dev/input0: the unified queue over both producers ----
 * Headless boot still produces nothing for it (the harness types
 * console bytes with kbd0 write, which never enters this queue), so
 * the same empty-and-tolerant shape as the kbd/mouse blocks: usable
 * size, per-type sum == pushed_total, an EAGAIN on the first pop. */
static void t_input(void)
{
    struct lnxrm_input_info ii = {0};
    struct lnxrm_input_event ev = {0};
    long fd = kopen("/dev/input0", 2);
    say("input.open", fd);
    if (fd < 0) return;

    say("input.info.ret", kioctl(fd, LNXRM_INPUTIO_INFO, (u64)&ii));
    say("input.info.capacity", ii.capacity);
    say("input.info.sane",
        ii.pending <= ii.capacity && ii.dropped <= ii.pushed_total);
    say("input.info.sum",
        (long)(ii.keys + ii.rel + ii.btn + ii.wheel) == (long)ii.pushed_total);
    say("input.pop.empty", kread(fd, &ev, sizeof(ev))); /* -11: nothing produced */
    struct lnxrm_input_wait w = {0};
    w.ms = 0;
    say("input.wait.zero", kioctl(fd, LNXRM_INPUTIO_WAIT, (u64)&w));   /* -11: empty, ms==0 */
    w.ms = 20;
    say("input.wait.timeout", kioctl(fd, LNXRM_INPUTIO_WAIT, (u64)&w)); /* 0: nothing produced */
    kclose(fd);
}

/* ---- 42/43/44 + 32: the four mmap doors and the flip, from ring 3 ----
 * What the framing claims: that mmap records a range and lets the first
 * touch demand the frame in, that mprotect can revoke write on a page that
 * is already present, and that munmap leaves a HOLE -- the same address
 * protected afterwards must answer ENOMEM rather than quietly succeed over
 * nothing.  The flip is the owner gate's happy path: this pid already holds
 * the surface, so it must land. */
/* ---- /dev/ps2-kbd, /dev/ps2-mouse: broker contract ----
 *
 * open() claims the role (masking its IRQ), close() releases it, read/write
 * move one controller byte, and CMD/IRQ are ioctls.  Two environments, one
 * test:
 *   - normal image: the two .km modules own both roles, so every open is
 *     refused with EBUSY.  Those refusals ARE the contract smoke checks.
 *   - no-module image: both roles are free, so the full positive path runs:
 *     claim/idempotence, 0xEE echo, controller config read, irq off/on, bad
 *     arguments, release, exit auto-release, and a forked conflict probe.
 * Tags are distinct per mode, so the same binary can be booted in either.
 */
static void ps2_drain_kbd(long fd)
{
    unsigned char b;
    for (int i = 0; i < 128; i++)
        if (kread(fd, &b, 1) < 0) break;
}

static long ps2_read1(long fd)
{
    unsigned char b;
    long r = kread(fd, &b, 1);
    return r == 1 ? (long)b : r;
}

static long ps2_read_kbd(long fd, unsigned char want)
{
    for (int i = 0; i < 500; i++) {
        long v = ps2_read1(fd);
        if (v == (long)want) return v;
        if (v < 0 && v != LNXRM_EAGAIN) return v;
        if (v < 0) ksleep_ms(1, 0);
    }
    return -1;
}

static long ps2_write1(long fd, unsigned char val)
{
    long r = kwrite(fd, &val, 1);
    return r == 1 ? 0 : r; /* POSIX returns the byte count; report 0 */
}

static void t_ps2(void)
{
    long fd = kopen("/dev/ps2-kbd", 2);
    say("ps2.claim.kbd", fd >= 0 ? 0 : fd); /* -16 with the modules alive */

    if (fd >= 0) {
        /* no /mod: the full positive contract */
        long fd2 = kopen("/dev/ps2-kbd", 2);
        say("ps2.claim.idem", fd2 >= 0 ? 0 : fd2); /* 0: same owner */
        /* fd2 stays open until the release below: close() releases the role
         * for the WHOLE task (the broker keys ownership on current, not on
         * a per-fd count), so closing the probe descriptor here would drop
         * the claim fd is still using. */

        ps2_drain_kbd(fd);
        say("ps2.read.empty", ps2_read1(fd));       /* -11 */

        say("ps2.write.echo.ret", ps2_write1(fd, 0xEE)); /* 0 */
        say("ps2.read.echo", ps2_read_kbd(fd, 0xEE));    /* 238 */

        say("ps2.cmd.config.ret", kioctl(fd, LNXRM_PS2IO_CMD, 0x20)); /* 0 */
        long cfg = ps2_read1(fd);
        say("ps2.read.config.ok", cfg >= 0 && cfg <= 0xFF);           /* 1 */

        say("ps2.irq.off", kioctl(fd, LNXRM_PS2IO_IRQ, 0)); /* 0 */
        say("ps2.irq.on", kioctl(fd, LNXRM_PS2IO_IRQ, 1));  /* 0 */

        say("ps2.cmd.badval", kioctl(fd, LNXRM_PS2IO_CMD, 0x100)); /* -22 */
        say("ps2.irq.badval", kioctl(fd, LNXRM_PS2IO_IRQ, 2));     /* -22 */
        say("ps2.ioctl.badreq", kioctl(fd, 0x1234, 0));            /* -25 ENOTTY */

        say("ps2.release.owner", kclose(fd)); /* 0 */
        say("ps2.release.again", kclose(fd)); /* -9 EBADF */
        if (fd2 >= 0) kclose(fd2); /* second struct file; role already gone */

        /* exit auto-release: child owns MOUSE, exits, parent claims it. */
        int st = 0;
        long pid = kfork();
        if (pid == 0) {
            long cfd = kopen("/dev/ps2-mouse", 2);
            say("ps2.child.claim", cfd >= 0 ? 0 : cfd); /* 0 */
            kexit(0);
        }
        kwaitpid(pid, &st, 0);
        long mfd = kopen("/dev/ps2-mouse", 2);
        say("ps2.exit.release", mfd >= 0 ? 0 : mfd); /* 0 */

        /* claim conflict: parent owns MOUSE, child must get EBUSY. */
        pid = kfork();
        if (pid == 0) {
            long ofd = kopen("/dev/ps2-mouse", 2);
            long v = ofd >= 0 ? 0 : ofd;
            if (ofd >= 0) kclose(ofd);
            say("ps2.conflict.child", v); /* -16 */
            kexit(0);
        }
        kwaitpid(pid, &st, 0);
        say("ps2.release.mouse", mfd >= 0 ? kclose(mfd) : mfd); /* 0 */
        return;
    }

    /* normal image: modules own both roles; the open refusals are the contract */
    long m = kopen("/dev/ps2-mouse", 2);
    say("ps2.claim.mouse", m >= 0 ? 0 : m); /* -16 */
    if (m >= 0) kclose(m);
}

static void t_mmap_surface(void)
{
    long base = kmmap(0x3000, LNXRM_PROT_READ | LNXRM_PROT_WRITE);
    say("mmap.base", base);

    if (base >= 0) { /* only a real address may be dereferenced */
        *(volatile unsigned char *)base = 0xAA; /* first touch: demand in */
        say("mmap.read", *(volatile unsigned char *)base);
        say("mmap.prot", kmprotect(base, 0x1000, LNXRM_PROT_READ));
        say("mmap.reread", *(volatile unsigned char *)base); /* still 0xAA */
    }

    say("mmap.zerolen", kmmap(0, LNXRM_PROT_READ | LNXRM_PROT_WRITE)); /* -22 */
    say("mmap.unaligned", kmunmap(base + 0x100, 0x1000));              /* -22 */

    if (base >= 0) {
        say("mmap.unmap", kmunmap(base, 0x1000)); /* 0; never touched again */
        say("mmap.hole", kmprotect(base, 0x1000, LNXRM_PROT_READ)); /* -12 */
        say("mmap.tail", kmunmap(base + 0x1000, 0x2000)); /* 0: leave no VMA */
    }

    say("fb.flip", kfb_flip(fb_fd)); /* publish: this pid holds the surface -> 0 */
}

/* ---- 42 with a file behind it: private stays private, shared reaches the
 * file, and a fork keeps both address spaces on ONE frame ----
 * ktest drives these same doors from ring 0, but it cannot fork a process
 * and cannot ring-3 a store, so the claims only user space can make live
 * here: a MAP_SHARED store survives its munmap into the file while a
 * MAP_PRIVATE one is discarded with the mapping, a write-back clamps to the
 * file's own size instead of growing it to a whole page, and a child
 * writing the shared mapping it inherited changes what the parent reads --
 * the whole point of MAP_SHARED, and exactly what would break if fork left
 * those pages copy-on-write (the child would then own a private copy that
 * neither the parent nor the file ever sees). */
static void t_mmap_file(void)
{
    long fd = kopen("/MF.T", 0100 | 2 | 01000); /* O_CREAT|O_RDWR|O_TRUNC */
    say("mmapf.open", fd >= 0);
    if (fd < 0) return;
    say("mmapf.seed", kwrite(fd, "FILEMAP!", 8)); /* 8 == the file's size */

    /* every refusal, before anything is mapped: none of these may leave a
     * VMA, a frame or a cache entry behind */
    say("mmapf.badfd", kmmap_file(0x1000, LNXRM_PROT_READ, LNXRM_MAP_PRIVATE, 99, 0));
    say("mmapf.unaligned",
        kmmap_file(0x1000, LNXRM_PROT_READ, LNXRM_MAP_PRIVATE, fd, 0x100));
    say("mmapf.both", kmmap_file(0x1000, LNXRM_PROT_READ,
                                 LNXRM_MAP_SHARED | LNXRM_MAP_PRIVATE, fd, 0));
    long ro = kopen("/MF.T", 0); /* O_RDONLY: a writable shared mapping could
                                  * never be written back through it, so the
                                  * mapping itself is refused (-13 EACCES) */
    say("mmapf.ro", ro >= 0 ? kmmap_file(0x1000, LNXRM_PROT_READ | LNXRM_PROT_WRITE,
                                         LNXRM_MAP_SHARED, ro, 0)
                            : -9);
    if (ro >= 0) kclose(ro);

    /* MAP_PRIVATE: the file's bytes on first touch, this process's after */
    long pv = kmmap_file(0x1000, LNXRM_PROT_READ | LNXRM_PROT_WRITE,
                         LNXRM_MAP_PRIVATE, fd, 0);
    say("mmapf.priv.base", pv);
    if (pv >= 0) {
        say("mmapf.priv.read", *(volatile unsigned char *)pv); /* 70 = 'F' */
        *(volatile unsigned char *)pv = 'X';
        say("mmapf.priv.own", *(volatile unsigned char *)pv); /* 88 = 'X' */
    }

    /* MAP_SHARED: one frame for this file page, written back at unmap */
    long sv = kmmap_file(0x1000, LNXRM_PROT_READ | LNXRM_PROT_WRITE,
                         LNXRM_MAP_SHARED, fd, 0);
    say("mmapf.shared.base", sv);
    if (sv >= 0) {
        say("mmapf.shared.read", *(volatile unsigned char *)sv); /* 70: the file's */
        *(volatile unsigned char *)sv = 'S';
        say("mmapf.shared.own", *(volatile unsigned char *)sv); /* 83 = 'S' */
    }
    if (pv >= 0) say("mmapf.priv.unmap", kmunmap(pv, 0x1000));    /* discards 'X' */
    if (sv >= 0) say("mmapf.shared.unmap", kmunmap(sv, 0x1000));  /* writes 'S' */

    /* back at offset 0: exactly EIGHT bytes proves the write-back clamped to
     * the file's size instead of extending it to a page, and the byte in
     * them proves the shared store landed while the private one did not */
    say("mmapf.seek", klseek(fd, 0, LNXRM_SEEK_SET));
    char buf[16];
    long got = kread(fd, buf, sizeof(buf));
    say("mmapf.got", got);                      /* 8 */
    say("mmapf.byte", got > 0 ? buf[0] : -1);   /* 83 = 'S' */

    /* fork: the child writes the mapping it inherited and the parent must
     * read that store back -- one frame, two address spaces, still one file */
    long sv2 = kmmap_file(0x1000, LNXRM_PROT_READ | LNXRM_PROT_WRITE,
                          LNXRM_MAP_SHARED, fd, 0);
    say("mmapf.fork.base", sv2);
    if (sv2 >= 0) {
        *(volatile unsigned char *)sv2 = 'P';
        long pid = kfork();
        if (pid == 0) {
            *(volatile unsigned char *)sv2 = 'C'; /* the very same frame */
            kexit(0);
        }
        int st = 0;
        long w = pid > 0 ? kwaitpid((int)pid, &st, 0) : -1;
        say("mmapf.fork.wait", w == pid ? 1 : 0); /* reaped */
        say("mmapf.fork.see", *(volatile unsigned char *)sv2); /* 67 = 'C' */
        say("mmapf.fork.unmap", kmunmap(sv2, 0x1000)); /* its own write-back */
        say("mmapf.fork.status", st);                  /* 0: the child's code */
    }

    say("mmapf.close", kclose(fd));
    say("mmapf.unlink", kunlink("/MF.T")); /* leave the volume as found */
}

/* ---- 45/46: a file's metadata without opening it, and a clock ----
 * The kernel half of both lives in ktest (VFS semantics, the string and
 * copy-out gates); what only ring 3 can show is that the CALL reaches the
 * dispatcher intact -- the path argument is a user pointer, the result
 * lands in this process's own stack, and the errors a real program would
 * hit (ENOENT, a NULL receiver, asking for nothing) come back as the
 * numbers it expects.  Everything here reports a condition rather than a
 * raw number where the number could vary by volume: whether README.md is
 * 0644 or read-only depends on one attribute bit of the on-disk entry,
 * while "it IS a regular file" and "its size IS its size" hold on every
 * filesystem this kernel can mount.
 *
 * The clock is checked as a clock: a plausible date for this machine
 * (2020..2100, which is what a wrong century decode cannot produce), a
 * legal fraction, a second call that never reports an earlier time, and a
 * timezone struct that comes back zero -- the kernel has no DST rule and
 * says so.  time.epoch is printed raw so a human can compare it against
 * the host's date at a glance. */
static void t_stat_time(void)
{
    struct lnxrm_stat st;

    /* a file the volume is known to carry */
    say("stat.ret", kstat("/README.md", &st));
    say("stat.reg", (st.st_mode & LNXRM_S_IFMT) == LNXRM_S_IFREG);
    say("stat.readable", (st.st_mode & 0400) != 0);
    say("stat.nlink", st.st_nlink);
    say("stat.uid", st.st_uid);
    say("stat.size.gte", st.st_size > 0);
    say("stat.ino.nz", st.st_ino != 0);
    say("stat.blksize", st.st_blksize);
    say("stat.blocks.ok", st.st_blocks == (st.st_size + 511) / 512);

    /* type of the two shapes that are not a plain file */
    say("stat.dir", kstat("/", &st) == 0 &&
                        (st.st_mode & LNXRM_S_IFMT) == LNXRM_S_IFDIR);
    say("stat.dir.size0", st.st_size == 0);
    say("stat.chr", kstat("/dev/console", &st) == 0 &&
                        (st.st_mode & LNXRM_S_IFMT) == LNXRM_S_IFCHR);
    say("stat.chr.ino", st.st_ino);

    /* refusals, and the promise that asking creates nothing */
    say("stat.enoent", kstat("/NOSUCH.T", &st));
    say("stat.null", kstat("/README.md", 0));
    say("stat.badpath", kstat(0, &st));
    say("stat.nocreate", kstat("/TXSTAT.T", &st));
    say("stat.nocreate2", kstat("/TXSTAT.T", &st));

    /* the size answer must be the size the volume has NOW: write ten
     * bytes, close, and stat reports ten -- not the 0 the open's lookup
     * snapshotted, and not a page-rounded 4096 either */
    long fd = kopen("/TXSTAT.T", 0100 | 2 | 01000); /* O_CREAT|O_RDWR|O_TRUNC */
    say("stat.write", fd >= 0 ? kwrite(fd, "0123456789", 10) : -1);
    if (fd >= 0) kclose(fd);
    say("stat.size", kstat("/TXSTAT.T", &st) == 0 && st.st_size == 10);
    say("stat.unlink", kunlink("/TXSTAT.T")); /* volume as found */

    /* the clock */
    struct lnxrm_timeval tv, tv2;
    struct lnxrm_timezone tz;
    say("time.ret", kgettimeofday(&tv, 0));
    say("time.epoch", tv.tv_sec);
    say("time.epoch.gte", tv.tv_sec >= 1577836800LL);
    say("time.epoch.lt", tv.tv_sec < 4102444800LL);
    say("time.usec.range", tv.tv_usec >= 0 && tv.tv_usec < 1000000);

    kgettimeofday(&tv2, 0);
    say("time.mono", tv2.tv_sec > tv.tv_sec ||
                         (tv2.tv_sec == tv.tv_sec && tv2.tv_usec >= tv.tv_usec));

    tz.tz_minuteswest = -1;
    tz.tz_dsttime = -1;
    say("time.tz", kgettimeofday(&tv, &tz) == 0 && tz.tz_minuteswest == 0 &&
                       tz.tz_dsttime == 0);
    say("time.tvnull", kgettimeofday(0, &tz)); /* zone alone is a real ask */
    say("time.bothnull", kgettimeofday(0, 0)); /* nothing asked: -22 */
}

/* ---- pipe 47: one round trip each way, then what each end's close
 * promises -- EPIPE on the writer when the readers are gone, EOF on the
 * reader once the writers are.  Nothing here can block: every write fits
 * in the empty 4096-byte ring and every read finds bytes or a closed
 * writer (the blocking paths are covered by ktest/t_pipe.c, which cannot
 * park either -- the LAPIC timer is not running at that stage). ---- */
static void t_pipe(void)
{
    int pf[2];
    char pbuf[8];

    say("pipe.ret", kpipe(pf));
    say("pipe.ends", pf[0] >= 0 && pf[1] >= 0 && pf[0] != pf[1]);
    say("pipe.write", kwrite(pf[1], "PI", 2));
    say("pipe.read", kread(pf[0], pbuf, 4)); /* short read: 2 of 4 asked */
    say("pipe.data", pbuf[0] == 'P' && pbuf[1] == 'I');

    /* readers gone first: the next write answers EPIPE (no SIGPIPE number
     * exists in this kernel's signal table) */
    say("pipe.rdclose", kclose(pf[0]));
    say("pipe.epipe", kwrite(pf[1], "X", 1) == LNXRM_EPIPE);
    say("pipe.wrclose", kclose(pf[1]));

    /* writer gone first: the reader drains what is there, then 0 = EOF */
    say("pipe.ret2", kpipe(pf));
    say("pipe.write2", kwrite(pf[1], "AB", 2));
    say("pipe.wrclose2", kclose(pf[1]));
    say("pipe.drain", kread(pf[0], pbuf, 4));
    say("pipe.eof", kread(pf[0], pbuf, 4));
    say("pipe.rdclose2", kclose(pf[0]));
}

/* ---- hard links and symlinks ----
 *
 * One inode under two names, and a name whose bytes are another path.
 * The tags are split into the three claims a filesystem can get wrong:
 *   hard  -- both names report ONE inode and nlink 2, deleting one leaves
 *            the other readable, and a directory is refused;
 *   sym   -- lstat sees a link (S_IFLNK) while stat/open follow it, the
 *            target comes back from readlink byte for byte, and the link
 *            can be renamed or unlinked without touching its target;
 *   paths -- a symlink in the MIDDLE of a path is followed, a dangling one
 *            fails on the target not the link, a loop stops at ELOOP, and
 *            "link-to-file/" is ENOTDIR.
 *
 * Every name starts with m3. and is removed at the end: the disk image
 * outlives one boot, and every matrix flavour boots the same file. */
static void t_links(void)
{
    struct lnxrm_stat st, st2;
    char buf[64];
    char scratch[8];

    kunlink("/m3_s");
    kunlink("/m3_s2");
    kunlink("/m3_h");
    kunlink("/m3_t");
    kunlink("/m3_bad");
    kunlink("/m3_l1");
    kunlink("/m3_l2");
    kunlink("/m3_dl");
    kunlink("/m3_d/x");
    krmdir("/m3_d");

    say("m3.dir.mkdir", kmkdir("/m3_d"));                       /* 0 */

    long fd = kopen("/m3_t", 0100 | 2 | 01000);
    say("m3.file.write", fd >= 0 ? kwrite(fd, "hello links\n", 12) : -1);
    if (fd >= 0) kclose(fd);

    say("m3.hard.create", klink("/m3_t", "/m3_h"));             /* 0 */
    say("m3.hard.stat", kstat("/m3_h", &st));                   /* 0 */
    say("m3.hard.nlink", st.st_nlink);                          /* 2 */
    say("m3.hard.same.ino",
        kstat("/m3_t", &st2) == 0 && st2.st_ino == st.st_ino);  /* 1 */
    say("m3.hard.eexist", klink("/m3_t", "/m3_h"));             /* -17 */
    say("m3.hard.dir", klink("/m3_d", "/m3_hr"));               /* -13 */
    say("m3.hard.unlink.one", kunlink("/m3_t"));                /* 0 */
    say("m3.hard.survives",
        kstat("/m3_h", &st) == 0 && st.st_nlink == 1 && st.st_size == 12);
    fd = kopen("/m3_h", 0);
    long n = fd >= 0 ? kread(fd, buf, 5) : -1;
    if (fd >= 0) kclose(fd);
    say("m3.hard.content", n == 5 && buf[0] == 'h' && buf[4] == 'o');

    say("m3.sym.create", ksymlink("/m3_h", "/m3_s"));           /* 0 */
    say("m3.sym.lstat", klstat("/m3_s", &st));                  /* 0 */
    say("m3.sym.mode", (st.st_mode & LNXRM_S_IFMT) == LNXRM_S_IFLNK);
    say("m3.sym.size", st.st_size);                             /* 5 */
    say("m3.sym.stat.follows",
        kstat("/m3_s", &st2) == 0 &&
        (st2.st_mode & LNXRM_S_IFMT) == LNXRM_S_IFREG &&
        st2.st_ino != st.st_ino && st2.st_size == 12);
    say("m3.sym.readlink", kreadlink("/m3_s", buf, sizeof(buf))); /* 5 */
    say("m3.sym.readlink.data",
        buf[0] == '/' && buf[1] == 'm' && buf[2] == '3' &&
        buf[3] == '_' && buf[4] == 'h');
    say("m3.sym.readlink.short", kreadlink("/m3_s", buf, 3));   /* 3 */
    fd = kopen("/m3_s", 0);
    n = fd >= 0 ? kread(fd, buf, 5) : -1;
    if (fd >= 0) kclose(fd);
    say("m3.sym.open.follows", n == 5 && buf[0] == 'h' && buf[4] == 'o');
    say("m3.sym.readlink.nonlink", kreadlink("/m3_h", scratch, sizeof(scratch)));

    say("m3.sym.rename", krename("/m3_s", "/m3_s2"));           /* 0 */
    say("m3.sym.rename.same",
        kreadlink("/m3_s2", buf, sizeof(buf)) == 5 &&
        buf[0] == '/' && buf[4] == 'h');
    say("m3.sym.rename.old", kstat("/m3_s", &st));              /* -2 */
    say("m3.sym.unlink", kunlink("/m3_s2"));                    /* 0 */
    say("m3.sym.unlink.keeps.target",
        kstat("/m3_h", &st) == 0 && st.st_size == 12);

    say("m3.sym.dangling.create", ksymlink("/m3_missing", "/m3_bad"));
    say("m3.sym.dangling.open", kopen("/m3_bad", 0));           /* -2 */
    say("m3.sym.dangling.stat", kstat("/m3_bad", &st));         /* -2 */
    say("m3.sym.dangling.lstat",
        klstat("/m3_bad", &st) == 0 &&
        (st.st_mode & LNXRM_S_IFMT) == LNXRM_S_IFLNK);

    say("m3.sym.loop.link1", ksymlink("/m3_l2", "/m3_l1"));     /* 0 */
    say("m3.sym.loop.link2", ksymlink("/m3_l1", "/m3_l2"));     /* 0 */
    say("m3.sym.loop", kstat("/m3_l1", &st));                   /* -40 */
    say("m3.sym.loop.lstat",
        klstat("/m3_l1", &st) == 0 &&
        (st.st_mode & LNXRM_S_IFMT) == LNXRM_S_IFLNK);

    say("m3.sym.dir.link", ksymlink("/m3_d", "/m3_dl"));        /* 0 */
    fd = kopen("/m3_dl/x", 0100 | 2 | 01000);
    say("m3.sym.dir.create", fd >= 0);
    if (fd >= 0) kclose(fd);
    say("m3.sym.dir.stat", kstat("/m3_d/x", &st) == 0 && st.st_size == 0);
    say("m3.sym.dir.unlink", kunlink("/m3_dl/x"));              /* 0 */

    say("m3.sym.trailing.create", ksymlink("/m3_h", "/m3_s"));   /* 0 */
    say("m3.sym.file.trailing", kstat("/m3_s/", &st));          /* -20 */

    kunlink("/m3_s");
    kunlink("/m3_bad");
    kunlink("/m3_l1");
    kunlink("/m3_l2");
    kunlink("/m3_dl");
    kunlink("/m3_h");
    krmdir("/m3_d");
}

/* ---- arch_prctl(39): the TLS door ----
 *
 * Three separate claims, each with its own way of being wrong:
 *   round trip  -- what SET installs is what GET reads back, off two
 *                  DIFFERENT cells (FS straight off IA32_FS_BASE, GS off
 *                  the shadow ring 3 sees), which only holds if each write
 *                  landed where SWAPGS will look for it;
 *   boundary    -- USER_MAX_VMA is where ring 3 stops and everything from
 *                  it upwards must be refused: a base above that line is a
 *                  read-anything primitive, and SMAP does not apply to what
 *                  a ring-3 segment-relative load resolves to;
 *   survival    -- a fork/wait pair and a sleep both go through switch_to()
 *                  in both directions, so the child inheriting the parent's
 *                  base AND the parent still finding its own afterwards is
 *                  the proof that the per-CPU MSRs are being carried per
 *                  task instead of being left for whoever runs next.
 *
 * Returns 1 only if every parent-side check held.  main() prints that as
 * systest.done, so smoke's own "this program finished" criterion turns red
 * when one of them did not -- this file prints no new SYSTEST_TAG.  Every
 * individual answer is printed too, because which of them is 0 says which
 * claim broke. */
static int t_arch_prctl(void)
{
    /* Just under USER_MAX_VMA (0x7ffffffff000): the highest addresses this
     * call accepts, so these two are legal and the boundary itself is not. */
    const u64 fs_base = 0x7fffffffe000UL;
    const u64 gs_base = 0x7fffffffd000UL;
    const u64 child_fs = 0x7fffffffc000UL;
    u64 rd = 0;
    int ok = 1;
    long r;

    r = karch_prctl(LNXRM_ARCH_SET_FS, fs_base);
    say("archprctl.setfs", r);
    ok &= (r == 0);
    r = karch_prctl(LNXRM_ARCH_GET_FS, (u64)&rd);
    say("archprctl.getfs", r);
    ok &= (r == 0 && rd == fs_base);
    say("archprctl.fs", rd == fs_base);
    ok &= (rd == fs_base);

    r = karch_prctl(LNXRM_ARCH_SET_GS, gs_base);
    say("archprctl.setgs", r);
    ok &= (r == 0);
    rd = 0;
    r = karch_prctl(LNXRM_ARCH_GET_GS, (u64)&rd);
    say("archprctl.getgs", r);
    ok &= (r == 0 && rd == gs_base);
    say("archprctl.gs", rd == gs_base);
    ok &= (rd == gs_base);

    /* the boundary, from both sides */
    say("archprctl.fs.atmax",
        karch_prctl(LNXRM_ARCH_SET_FS, 0x7ffffffff000UL) == LNXRM_EACCES);
    ok &= (karch_prctl(LNXRM_ARCH_SET_FS, 0x7ffffffff000UL) == LNXRM_EACCES);
    say("archprctl.fs.kernel",
        karch_prctl(LNXRM_ARCH_SET_FS, 0xffff800000000000UL) == LNXRM_EACCES);
    ok &= (karch_prctl(LNXRM_ARCH_SET_FS, 0xffff800000000000UL) == LNXRM_EACCES);
    say("archprctl.gs.noncanon",
        karch_prctl(LNXRM_ARCH_SET_GS, 0x0000800000000000UL) == LNXRM_EACCES);
    ok &= (karch_prctl(LNXRM_ARCH_SET_GS, 0x0000800000000000UL) == LNXRM_EACCES);
    /* an unknown code is EINVAL, and rsi must not be consulted first */
    say("archprctl.badscode",
        karch_prctl(0x1000, 0xffff800000000000UL) == LNXRM_EINVAL);
    ok &= (karch_prctl(0x1000, 0xffff800000000000UL) == LNXRM_EINVAL);

    /* fork/wait: the child runs with an inherited base and installs its own,
     * which means switch_to() carried the pair out and back again.  The
     * child's own read of the inherited value is reported through its exit
     * status (0 = inherited, anything else = not). */
    long pid = kfork();
    if (pid == 0) {
        u64 crd = 0;
        long cr = karch_prctl(LNXRM_ARCH_GET_FS, (u64)&crd);
        if (cr != 0 || crd != fs_base) kexit(1);      /* not inherited */
        if (karch_prctl(LNXRM_ARCH_SET_FS, child_fs) != 0) kexit(2);
        if (karch_prctl(LNXRM_ARCH_SET_GS, child_fs) != 0) kexit(3);
        if (ksleep_ms(40, 0) < 0) kexit(4);           /* force a switch away */
        rd = 0;
        if (karch_prctl(LNXRM_ARCH_GET_FS, (u64)&rd) != 0 || rd != child_fs)
            kexit(5);                                  /* clobbered while parked */
        kexit(0);
    }
    int st = 0;
    if (pid > 0) kwaitpid(pid, &st, 0);
    say("archprctl.fork", pid > 0 && st == 0);
    ok &= (pid > 0 && st == 0);

    /* the parent's own bases must be exactly where it left them, across
     * everything the child did */
    rd = 0;
    r = karch_prctl(LNXRM_ARCH_GET_FS, (u64)&rd);
    say("archprctl.fork.keepfs", r == 0 && rd == fs_base);
    ok &= (r == 0 && rd == fs_base);
    rd = 0;
    r = karch_prctl(LNXRM_ARCH_GET_GS, (u64)&rd);
    say("archprctl.fork.keepgs", r == 0 && rd == gs_base);
    ok &= (r == 0 && rd == gs_base);

    /* leave both bases where every other test found them */
    say("archprctl.clear", karch_prctl(LNXRM_ARCH_SET_FS, 0) == 0 &&
                                karch_prctl(LNXRM_ARCH_SET_GS, 0) == 0);
    return ok;
}

/* ---- true-colour card: one swatch per named FB_CLR_* colour plus an
 * RGB gradient.  Colours are 0x00RRGGBB (never palette indices), so a
 * screendump of this band must match the table byte for byte. ---- */
static void t_fb_swatch(void)
{
    static const u32 sw[32] = {
        0x000000, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080, 0x008080, 0xc0c0c0,
        0x808080, 0x0000ff, 0x00ff00, 0x00ffff, 0xff0000, 0xff00ff, 0xff8040, 0xffffff,
        0x6699ff, 0x66ff66, 0x66ffff, 0xff6666, 0xff66ff, 0xffff00, 0xff8000, 0xffd700,
        0xff69b4, 0xfa8072, 0x87ceeb, 0xd2b48c, 0xfffff0, 0xdc143c, 0x228b22, 0x66ccff};
    struct lnxrm_fb_info info = {0, 0, 0, 0};
    u32 width = kfb_info(fb_fd, &info) == 0 && info.width ? info.width : 1280;
    for (int i = 0; i < 32; i++) {
        struct lnxrm_fb_rect s;
        s.x = (u32)i * (width / 32);
        s.y = 100;
        s.w = width / 32;
        s.h = 64;
        s.color = sw[i];
        kfb_fill(fb_fd, &s);
    }
    for (u32 i = 0; i < 64; i++) { /* blue -> red ramp, any RGB works */
        struct lnxrm_fb_rect s;
        s.x = i * (width / 64);
        s.y = 164;
        s.w = width / 64;
        s.h = 48;
        s.color = ((u32)(i * 255 / 63) << 16) | (255 - i * 255 / 63);
        kfb_fill(fb_fd, &s);
    }
}

/* ---- 48 clone: a second execution context in the SAME address space ----
 * What proves CLONE_VM was honoured is not the pid but the store: the child
 * writes a global and the parent reads it back through its own mapping of
 * the same frame.  A forked copy (separate address space) would leave the
 * parent's copy at zero.
 *
 * The child runs on a stack from this image rather than the process stack:
 * with CLONE_VM there is no COW copy of the caller's stack to hand it, and
 * reusing the live one would overwrite the parent's frames.  It exits at
 * once; the tid word is the join condition (a futex wake would retire it,
 * polling does here). */
static volatile long thr_shared;
static volatile int thr_tid_word;
static volatile int thr_go;
static char thr_stack[8192] __attribute__((aligned(16)));

static void t_clone(void)
{
    thr_shared = 0;
    thr_tid_word = 0;
    thr_go = 0;
    long pid = kclone(LNXRM_CLONE_VM | LNXRM_CLONE_FS | LNXRM_CLONE_FILES |
                          LNXRM_CLONE_SIGHAND | LNXRM_CLONE_THREAD |
                          LNXRM_CLONE_CHILD_SETTID | LNXRM_CLONE_CHILD_CLEARTID,
                      thr_stack + sizeof(thr_stack), 0, (int *)&thr_tid_word, 0);
    if (pid == 0) {
        thr_shared = 0x5A5A;
        /* stay alive until the parent has seen the tid word, so both halves
         * of CLONE_*SETTID/CLEARTID are observable in a fixed order */
        while (!thr_go) ksleep_ms(2, 0);
        kexit(0);
    }
    say("clone.pid", pid);

    int seen = 0;
    for (int i = 0; i < 300; i++) {
        if (thr_shared == 0x5A5A) {
            seen = 1;
            break;
        }
        ksleep_ms(5, 0);
    }
    say("clone.shared", seen);
    say("clone.tidword", thr_tid_word == (int)pid);

    thr_go = 1;
    /* A joiner's real protocol: park on the tid word.  Exit zeroes it and
     * wakes that word (CLONE_CHILD_CLEARTID), so this returns instead of
     * polling; EAGAIN is the "already zero before we slept" answer. */
    long jr = kfutex((int *)&thr_tid_word, LNXRM_FUTEX_WAIT, (int)pid);
    say("clone.join.futex", jr == 0 || jr == LNXRM_EAGAIN);
    /* exit must zero the CLEARTID word: that is what a joiner waits on. */
    int cleared = 0;
    for (int i = 0; i < 300; i++) {
        if (thr_tid_word == 0) {
            cleared = 1;
            break;
        }
        ksleep_ms(5, 0);
    }
    say("clone.cleartid", cleared);
}

/* ---- 49 futex: the sleep a userspace lock naps in ----
 * The child parks in WAIT with the word still 0; the parent flips it and
 * WAKEs.  What must hold is that the child's loop finishes (it either slept
 * and was woken, or found the word already set and never slept) -- and that
 * a stale expected value answers EAGAIN instead of sleeping forever. */
static volatile int fut_word;
static volatile int fut_done;
static volatile int fut_started;
static char fut_stack[8192] __attribute__((aligned(16)));

/* REQUEUE phase: the sleeper parks on req_a, gets moved to req_b without a
 * wake, and is then released by a wake on req_b. */
static volatile int req_a;
static volatile int req_b;
static volatile int req_done;
static volatile int req_started;
static char req_stack[8192] __attribute__((aligned(16)));

static void t_futex(void)
{
    fut_word = 0;
    fut_done = 0;
    fut_started = 0;
    long pid = kclone(LNXRM_CLONE_VM | LNXRM_CLONE_FS | LNXRM_CLONE_FILES |
                          LNXRM_CLONE_SIGHAND | LNXRM_CLONE_THREAD,
                      fut_stack + sizeof(fut_stack), 0, 0, 0);
    if (pid == 0) {
        fut_started = 1;
        while (fut_word == 0) {
            long r = kfutex((int *)&fut_word, LNXRM_FUTEX_WAIT, 0);
            if (r == 0) break;      /* woken: the word is ours to re-read */
            if (r == -11) continue; /* EAGAIN: value changed under us */
        }
        fut_done = 1;
        kexit(0);
    }
    say("futex.pid", pid);

    int started = 0;
    for (int i = 0; i < 300; i++) {
        if (fut_started) {
            started = 1;
            break;
        }
        ksleep_ms(5, 0);
    }
    say("futex.started", started);

    /* the wait must refuse a value that is not the word's: no sleep, EAGAIN */
    say("futex.eagain", kfutex((int *)&fut_word, LNXRM_FUTEX_WAIT, 0x1234));

    fut_word = 1;
    say("futex.wake", kfutex((int *)&fut_word, LNXRM_FUTEX_WAKE, 1));

    int done = 0;
    for (int i = 0; i < 300; i++) {
        if (fut_done) {
            done = 1;
            break;
        }
        ksleep_ms(5, 0);
    }
    say("futex.done", done);

    /* ---- REQUEUE: hand a sleeper from one word to another, wake it there ---- */
    req_a = 0;
    req_b = 0;
    req_done = 0;
    req_started = 0;
    long rq = kclone(LNXRM_CLONE_VM | LNXRM_CLONE_FS | LNXRM_CLONE_FILES |
                         LNXRM_CLONE_SIGHAND | LNXRM_CLONE_THREAD,
                     req_stack + sizeof(req_stack), 0, 0, 0);
    if (rq == 0) {
        req_started = 1;
        long r = kfutex((int *)&req_a, LNXRM_FUTEX_WAIT, 0);
        /* Woken on B: the word it was moved to was the one that woke, and A
         * never changed. */
        req_done = (r == 0 && req_a == 0 && req_b == 0x77);
        kexit(0);
    }
    say("futex.requeue.pid", rq);

    for (int i = 0; i < 300 && !req_started; i++) ksleep_ms(5, 0);

    req_b = 0x77;
    int moved = 0;
    for (int i = 0; i < 500 && !req_done; i++) {
        /* nr_wake = 0: the move itself must not wake anybody.  The retry is
         * for the window where the child has not parked yet -- a requeue of
         * an empty queue moves nobody, and the next pass catches it. */
        kfutex6((int *)&req_a, LNXRM_FUTEX_REQUEUE, 0, 1, (int *)&req_b, 0);
        if (kfutex((int *)&req_b, LNXRM_FUTEX_WAKE, 1) == 1) {
            moved = 1;
            break;
        }
        ksleep_ms(1, 0);
    }
    say("futex.requeue.wake", moved);
    for (int i = 0; i < 300 && !req_done; i++) ksleep_ms(2, 0);
    say("futex.requeue", req_done);
}

int main(int argc, char **argv)
{
    if (argc >= 2) {
        if (arg_is(argv[1], "ptest")) return run_ptest();
        if (arg_is(argv[1], "relro")) return run_relro();
        if (arg_is(argv[1], "s4test")) return run_s4test();
        if (arg_is(argv[1], "dltest")) return run_dltest();
    }
    if (argc >= 2 && argv[1][0] == 'e') {
        /* child re-entered via execve with a populated envp */
        xputs("envchild environ[0]=");
        xputs(environ && environ[0] ? environ[0] : "(null)");
        xputs(" environ[1]=");
        xputs(environ && environ[1] ? environ[1] : "(null)");
        xputs("\n");
        kexit(0);
    }
    /* The framebuffer is one device: open it once, as root, and every
     * fb call below is an ioctl on this descriptor. */
    fb_fd = (int)kfb_open();
    t_uname();
    t_pids();
    t_hello();
    t_open_seek_read();
    t_write();
    t_brk();
    t_dup2();
    t_getdent();
    t_sleep_full();
    t_kill();
    t_sigaction();
    t_sigprocmask();
    t_sigreturn_nohandler();
    t_sleep_eintr();
    t_fork_exec();
    t_aslr_exec();
    t_wait_wnohang();
    t_ps();
    t_diskinfo();
    t_dir_ops();
    t_sysfs_ino();
    t_path_limits();
    t_fb_owner();
    t_fb_draw();
    t_fb_blit();
    t_cap_gates();
    t_perm();
    t_clone();
    t_futex();
    t_enosys();
    t_environ();
    t_nx_brk();
    t_wx_readonly();
    t_sigsegv();
    t_brk_oom();
    t_brk_quota();
    t_stack_grow();
    t_sync();
    t_kbd();
    t_mouse();
    t_input();
    t_ps2();
    t_mmap_surface();
    t_mmap_file();
    t_stat_time();
    t_pipe();
    t_links();

    /* the TLS case runs LAST on purpose: it sleeps and forks, both of which come
     * back through switch_to(), and it must hand the bases back to 0 so the
     * shell's own later calls see the same state they would have seen
     * without this test.  The verdict goes into systest.done itself: smoke
     * requires systest.done=1, so a failed assertion here turns that
     * criterion red without anyone having to add a SYSTEST_TAG. */
    say("systest.done", t_arch_prctl());
    t_fb_swatch();

    return 0;
}
