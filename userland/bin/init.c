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

/* /init -- first user process. Like Linux: userland drives everything;
 * the kernel just provides fork/exec/wait and files. */
#include "ulib.h"

/* spawn every module in /mod (each one a.km file).
 *
 * A module is an ordinary static ELF that happens to sit in /mod instead
 * of /bin.  init does not link against it, does not know what it does and
 * does not wait for it -- it only has to be its reaper, which the loop at
 * the bottom of main already is.  Discovery by directory scan instead of
 * a link-time list IS the point: adding a driver becomes adding a file to
 * the image, not rebuilding the kernel.
 *
 * Each file may carry a .kmod_meta record (see ulib.h) naming the module,
 * the /dev nodes that must exist before it starts, extra argv words and a
 * priority.  The record travels inside the binary, so it cannot drift from
 * a side file, and it is policy, never authority: the kernel still gates
 * every device open.  A module without a record spawns exactly as before.
 *
 * A MANAGED module is also a supervised child: init keeps its pid, reaps it
 * along with every other child, and starts it again when the process dies --
 * a driver that is not running is a hardware outage, not a normal exit.  The
 * policy (signals, backoff, giving up) lives in child_exit() below.
 *
 * Nothing here is fatal.  No /mod on the image, an empty directory, a file
 * that will not exec -- each one is a reason to move on, not to take pid 1
 * down with it.  But NONE of them may be SILENT: an init that skips a file
 * without saying why produces exactly the failure to avoid -- the
 * modules sit on the disk, unspawned, and `ps` shows nothing to explain it. */

/* The ".km" test, case-insensitively.
 *
 * The filter is blind to case on purpose: /mod sits on an ext2 root whose
 * path resolution IS case-sensitive, and the image always ships lowercase
 * ".km" names.  Keeping the filter blind to
 * case still costs nothing -- a stray "X.KM" would pass here and then fail
 * loudly at exec (ENOENT), which is where the complaint belongs -- and it
 * keeps matching FAT volumes, where a short name's case comes from the NT
 * bits in the directory record rather than from the file.  The three bytes
 * are matched end-anchored, so "x.km" passes and "x.kmx" does not. */
static int is_module_name(const char *name, size_t n)
{
    char a, b, c;

    if (n < 4) return 0;
    a = name[n - 3];
    b = name[n - 2];
    c = name[n - 1];
    if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
    if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return a == '.' && b == 'k' && c == 'm';
}

/* More modules than /mod will ever hold on this image; the table is the
 * bound, and a directory entry that does not fit is reported, never cut. */
#define KMOD_MAX 16

enum kmod_state {
    KMOD_STOPPED, /* declared but not running (never started, or exited) */
    KMOD_PENDING, /* restart owed; next_ms says when */
    KMOD_RUNNING, /* pid is live */
    KMOD_FAILED,  /* given up: killed on purpose, device gone, crash loop */
};

struct kmod_entry {
    char path[64];
    char name[24];
    char requires[96];
    char args[64];
    int priority;
    int flags;      /* LNXRM_KMOD_MANAGED: restart this one when it dies */
    long pid;       /* live child, 0 when none */
    int state;
    int restarts;   /* consecutive restarts since the last stable run */
    u64 started_ms; /* when the current (or last) child was started */
    u64 next_ms;    /* KMOD_PENDING: earliest start */
};

static struct kmod_entry kmods[KMOD_MAX];
static int kmod_count;
static long terminal_pid;

/* init is the only clock it has: the supervisor sleeps one tick per pass,
 * so the tick count doubles as elapsed time for backoff and for "has this
 * child run long enough to earn a fresh budget?". */
#define KMOD_TICK_MS 100
#define KMOD_STABLE_MS 10000
#define KMOD_RESTART_MAX 5
#define KMOD_RESTART_BASE_MS 100
#define KMOD_RESTART_CAP_MS 5000
static u64 now_ms;

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

/* 1 when every comma-separated path in `req` exists.  On failure the first
 * missing one is copied to `missing` so the log names the device, not just
 * the module.  kstat, never kopen: opening /dev/ps2-kbd would claim the very
 * role the module is about to take. */
static int requires_ok(const char *req, char *missing, size_t cap)
{
    const char *p = req;
    missing[0] = 0;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *q = p;
        while (*q && *q != ',') q++;
        size_t n = (size_t)(q - p);
        while (n && (p[n - 1] == ' ' || p[n - 1] == '\t')) n--;
        if (n >= 64) { /* cannot be named safely */
            copy_str(missing, cap, "(path too long)");
            return 0;
        }
        char path[64];
        for (size_t i = 0; i < n; i++) path[i] = p[i];
        path[n] = 0;
        struct lnxrm_stat st;
        if (kstat(path, &st) < 0) {
            copy_str(missing, cap, path);
            return 0;
        }
        p = q;
    }
    return 1;
}

/* Stable insertion sort over indices: equal priorities keep directory
 * order, which is the only order a plain scan ever promised.  Indices, not
 * entry copies, so init needs no memcpy. */
static int kmod_order[KMOD_MAX];

static void sort_kmods(void)
{
    for (int i = 0; i < kmod_count; i++) kmod_order[i] = i;
    for (int i = 1; i < kmod_count; i++) {
        int cur = kmod_order[i];
        int j = i - 1;
        while (j >= 0 && kmods[kmod_order[j]].priority > kmods[cur].priority) {
            kmod_order[j + 1] = kmod_order[j];
            j--;
        }
        kmod_order[j + 1] = cur;
    }
}

static struct kmod_entry *kmod_find_pid(long pid)
{
    for (int i = 0; i < kmod_count; i++)
        if (kmods[i].pid == pid) return &kmods[i];
    return NULL;
}

/* One start path for the boot scan and for every restart.  The argv split
 * runs in the child's COW copy, so the parent's table stays intact for the
 * next fork. */
static int spawn_entry(struct kmod_entry *k)
{
    long pid = kfork();
    if (pid < 0) {
        xputs("init: fork failed for ");
        xputs(k->path);
        xputs("\n");
        return -1;
    }
    if (pid == 0) {
        char *margv[8];
        int ac = 1;
        margv[0] = k->path;
        char *p = k->args;
        while (*p && ac < 7) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) break;
            margv[ac++] = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (!*p) break;
            *p++ = 0;
        }
        margv[ac] = 0;
        char *menvp[] = {0};
        if (kexecve(k->path, margv, menvp) < 0) {
            xputs("init: exec ");
            xputs(k->path);
            xputs(" failed\n");
            kexit(1);
        }
        kexit(0); /* not reached: kexecve only returns on failure */
    }
    k->pid = pid;
    k->state = KMOD_RUNNING;
    k->started_ms = now_ms;
    return 0;
}

/* A driver that dies is not a failed boot: it is a process the supervisor
 * has to account for.  The status is the raw code the kernel stored in
 * sys_exit(), so a signal death arrives as -signo; -LNXRM_SIGKILL in
 * particular is an operator's decision, and restarting through it would
 * make `kill` useless. */
static void child_exit(long pid, int st)
{
    if (terminal_pid && pid == terminal_pid) {
        terminal_pid = 0;
        xputs("\ninit: terminal exited\n");
        return;
    }

    struct kmod_entry *k = kmod_find_pid(pid);
    if (!k) return; /* an orphaned grandchild reparented to init */
    k->pid = 0;
    k->state = KMOD_STOPPED;

    if (!(k->flags & LNXRM_KMOD_MANAGED)) {
        xputs("init: ");
        xputs(k->name);
        xputs(" exited (");
        xprinti(st);
        xputs("), not managed -- staying down\n");
        return;
    }

    if (st == -LNXRM_SIGKILL) {
        xputs("init: ");
        xputs(k->name);
        xputs(" killed -- not restarting\n");
        k->state = KMOD_FAILED;
        return;
    }

    /* Device gone (hot unplug): there is nothing left to drive, and
     * restarting would only spin on an open that cannot succeed. */
    char missing[64];
    if (!requires_ok(k->requires, missing, sizeof(missing))) {
        xputs("init: ");
        xputs(k->name);
        xputs(" needs ");
        xputs(missing);
        xputs(", which is gone -- not restarting\n");
        k->state = KMOD_FAILED;
        return;
    }

    /* A child that ran for a while earns a fresh budget: one crash today
     * must not add up to "gave up after five" next week. */
    if (now_ms - k->started_ms >= KMOD_STABLE_MS) k->restarts = 0;
    k->restarts++;
    if (k->restarts > KMOD_RESTART_MAX) {
        xputs("init: ");
        xputs(k->name);
        xputs(" exited (");
        xprinti(st);
        xputs(") after ");
        xprinti(k->restarts - 1);
        xputs(" restarts -- giving up\n");
        k->state = KMOD_FAILED;
        return;
    }

    u64 delay = (u64)KMOD_RESTART_BASE_MS << (k->restarts - 1);
    if (delay > KMOD_RESTART_CAP_MS) delay = KMOD_RESTART_CAP_MS;
    k->next_ms = now_ms + delay;
    k->state = KMOD_PENDING;
    xputs("init: ");
    xputs(k->name);
    xputs(" exited (");
    xprinti(st);
    xputs("), restart ");
    xprinti(k->restarts);
    xputs("/");
    xprinti(KMOD_RESTART_MAX);
    xputs(" in ");
    xprinti((long)delay);
    xputs("ms\n");
}

static void spawn_modules(void)
{
    long mdfd = kopen("/mod", 0);
    if (mdfd < 0) {
        /* The one line that tells "the image carries no modules" apart from
         * "the modules are there and something else is wrong".  Without it
         * the whole scan vanishes without a trace. */
        xputs("init: no /mod on this image -- nothing to spawn\n");
        return;
    }

    struct lnxrm_dirent e;
    char path[64]; /* "/mod/" + a 55-byte name + NUL, well inside 64 */
    int scanned = 0;

    for (;;) {
        long got = kgetdent(mdfd, &e, sizeof(e));
        if (got == 0) break; /* end of the listing */
        if (got < 0) {       /* a dead read is not an empty directory */
            xputs("init: /mod listing failed, scan stopped\n");
            break;
        }
        if (e.d_type == 4) continue; /* a subdirectory, not a module */

        scanned++;
        size_t n = xstrlen(e.d_name);
        if (!is_module_name(e.d_name, n)) continue;
        if (6 + n > sizeof(path)) { /* cannot be named safely */
            xputs("init: module name too long, skipped: ");
            xputs(e.d_name);
            xputs("\n");
            continue;
        }
        if (kmod_count >= KMOD_MAX) {
            xputs("init: module table full, not spawning: ");
            xputs(e.d_name);
            xputs("\n");
            continue;
        }

        path[0] = '/';
        path[1] = 'm';
        path[2] = 'o';
        path[3] = 'd';
        path[4] = '/';
        for (size_t i = 0; i < n; i++) path[5 + i] = e.d_name[i];
        path[5 + n] = 0;

        struct kmod_entry *k = &kmods[kmod_count];
        copy_str(k->path, sizeof(k->path), path);
        /* identity defaults to the file name without ".km" */
        size_t base = n - 3;
        if (base >= sizeof(k->name)) base = sizeof(k->name) - 1;
        for (size_t i = 0; i < base; i++) k->name[i] = e.d_name[i];
        k->name[base] = 0;
        k->requires[0] = 0;
        k->args[0] = 0;
        k->priority = 0;
        k->flags = 0;
        k->pid = 0;
        k->state = KMOD_STOPPED;
        k->restarts = 0;
        k->started_ms = 0;
        k->next_ms = 0;

        long fd = kopen(path, 0);
        if (fd < 0) {
            /* Unreadable but still worth an exec attempt: the failure that
             * matters (exec) names itself below. */
            xputs("init: cannot read ");
            xputs(path);
            xputs(" -- spawning without a manifest\n");
        } else {
            struct lnxrm_kmod_meta meta;
            int r = kmod_meta_read(fd, &meta);
            (void)kclose((int)fd);
            if (r > 0) {
                if (meta.name[0]) copy_str(k->name, sizeof(k->name), meta.name);
                copy_str(k->requires, sizeof(k->requires), meta.requires);
                copy_str(k->args, sizeof(k->args), meta.args);
                k->priority = meta.priority;
                k->flags = meta.flags;
            } else if (r < 0) {
                xputs("init: untrusted manifest in ");
                xputs(path);
                xputs(", spawning it unlisted\n");
            }
        }
        kmod_count++;
    }
    kclose((int)mdfd);

    sort_kmods();

    int spawned = 0;
    for (int i = 0; i < kmod_count; i++) {
        struct kmod_entry *k = &kmods[kmod_order[i]];
        char missing[64];
        if (!requires_ok(k->requires, missing, sizeof(missing))) {
            xputs("init: skip ");
            xputs(k->name);
            xputs(": missing ");
            xputs(missing);
            xputs("\n");
            continue;
        }

        /* There is no "init: module <path>" line here on purpose: a module
         * that loads correctly should be
         * invisible -- `ps` already lists it.  Every way of NOT loading one
         * still speaks, below and after the loop; silence means
         * "everything worked". */
        if (spawn_entry(k) == 0) spawned++;
    }

    /* Silence on success.  This line prints only when the scan's outcome
     * is worth a sentence: nothing matched, or a file was skipped. */
    if (spawned == 0) {
        xputs("init: ");
        xprinti(scanned);
        xputs(" file(s) in /mod, 0 spawned -- no module was started\n");
    }
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    /* wire stdin/stdout/stderr to the console */
    long c = kopen("/dev/console", 2);
    if (c >= 0) {
        if (c != 0) {
            kdup2(c, 0);
            kclose(c);
        }
        kdup2(0, 1);
        kdup2(0, 2);
    }

    /* Before the terminal, so every line this scan can still produce (the
     * failure ones) lands ahead of the shell prompt instead of inside a
     * command's output.  The happy path prints nothing at all. */
    spawn_modules();

    /* Hand the console to a userspace terminal exactly once.  It is a child
     * like the drivers but not a managed one: if the terminal dies (e.g.
     * `kill <pid>`), it stays dead -- respawning it would make the terminal
     * unkillable.  init itself keeps running either way: pid 1 must outlive
     * everything to reparent orphans and reap corpses. */
    long pid = kfork();
    if (pid == 0) {
        char *lsh_argv[] = {"/bin/lsh", 0};
        char *envp[] = {0};
        if (kexecve("/bin/lsh", lsh_argv, envp) < 0) {
            xputs("init: exec /bin/lsh failed\n");
            kexit(1);
        }
    }
    if (pid < 0) {
        xputs("init: fork failed for /bin/lsh\n");
    } else {
        terminal_pid = pid;
    }

    /* Supervisor + reaper.  The tick is this loop's clock: each pass reaps
     * every corpse it finds (WNOHANG, opts bit 0) and starts whatever has
     * served its backoff.  A blocking wait on one pid would leave a driver
     * dead for as long as the terminal lived, so no child is ever waited
     * for by name -- death is dispatched by pid in child_exit(). */
    for (;;) {
        ksleep_ms(KMOD_TICK_MS, 0);
        now_ms += KMOD_TICK_MS;

        for (;;) {
            int wst = 0;
            long got = kwaitpid(-1, &wst, 1 /* WNOHANG */);
            if (got <= 0) break;
            child_exit(got, wst);
        }

        for (int i = 0; i < kmod_count; i++) {
            struct kmod_entry *k = &kmods[i];
            if (k->state != KMOD_PENDING || now_ms < k->next_ms) continue;
            if (spawn_entry(k) < 0) {
                /* A fork failure is not the driver's fault, but it is still
                 * a failed attempt: retry at the cap, and give up loudly
                 * once the budget is gone. */
                k->restarts++;
                if (k->restarts > KMOD_RESTART_MAX) {
                    k->state = KMOD_FAILED;
                    xputs("init: cannot restart ");
                    xputs(k->name);
                    xputs(" -- giving up\n");
                } else {
                    k->next_ms = now_ms + KMOD_RESTART_CAP_MS;
                }
            }
        }
    }
    return 0;
}
