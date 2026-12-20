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

/* procfs: the kernel's own view of itself.  Every file is generated on
 * read (seq_file), never stored; a lookup builds a small node that names
 * what the path means, and the sequence fills the buffer from the live
 * kernel tables.  Deliberately out of scope: kallsyms/kcore/sysrq/kmsg
 * (no symbol table, no raw memory, no log device) and loadavg (a real
 * sliding average needs the sampler; a runqueue-length instant would be a
 * fabricated number). */
#include <sys/vfs.h>
#include <sys/sched.h>
#include <sys/dev.h>
#include <sys/percpu.h>
#include <sys/rtc.h>
#include <sys/spinlock.h>
#include <fs/seq_file.h>
#include <fs/procfs.h>
#include <fs/disk.h>
#include <mm/mm.h>
#include <mm/vma.h>
#include <console.h>
#include <boot.h>
#include <cpu.h> /* jiffies, HZ */
#include <uapi/lnxrm_abi.h>

#define PROC_HOSTNAME_MAX 64

static char proc_hostname[PROC_HOSTNAME_MAX] = "lnxrm";

enum proc_kind {
    PK_ROOT = 0,
    PK_PID,        /* /proc/<pid>          */
    PK_PID_FD,     /* /proc/<pid>/fd       */
    PK_PID_TASK,   /* /proc/<pid>/task     */
    PK_SYS,        /* /proc/sys            */
    PK_SYS_KERNEL, /* /proc/sys/kernel     */
    PK_IRQ,        /* /proc/irq            */
    PK_IRQ_N,      /* /proc/irq/<n>        */
    PK_FILE,
};

enum proc_file {
    PF_NONE = 0,
    PF_MEMINFO, PF_STAT, PF_UPTIME, PF_VERSION, PF_CMDLINE, PF_MOUNTS,
    PF_FILESYSTEMS, PF_DEVICES, PF_PARTITIONS, PF_INTERRUPTS, PF_BUDDYINFO,
    PF_LOCKSTAT, PF_DISKSTATS, PF_IOSTAT,
    PF_HOSTNAME, PF_OSRELEASE,
    PF_IRQ_AFFINITY,
    PF_PID_STATUS, PF_PID_STAT, PF_PID_CMDLINE, PF_PID_MAPS, PF_PID_CWD,
    PF_PID_FD,
};

struct proc_node {
    u8 kind;
    u8 file;
    u16 pad;
    u32 pid;
    u32 fd;
    /* maps hands out one VMA per record; the snapshot (and the mapped
     * file's path) is copied under the mm lock, then printed without it. */
    struct vma snap;
    char snap_path[128];
};

/* ---------------- node helpers ---------------- */

static u32 parse_u32(const char *s, bool *ok)
{
    u32 v = 0;
    *ok = false;
    if (!s || !s[0]) return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return 0;
        if (v > 0xFFFFFFFFu / 10) return 0;
        v = v * 10 + (u32)(*s - '0');
    }
    *ok = true;
    return v;
}

static void fmt_u32(char *b, u32 v)
{
    char t[12];
    int i = 0, j = 0;
    do {
        t[i++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (i) b[j++] = t[--i];
    b[j] = 0;
}

/* Copy one path component into `seg`; answers the rest with slashes
 * skipped ("" at the end). */
static const char *seg_next(const char *p, char *seg, size_t n)
{
    size_t i = 0;
    while (*p && *p != '/') {
        if (i + 1 < n) seg[i++] = *p;
        p++;
    }
    seg[i] = 0;
    while (*p == '/') p++;
    return p;
}

static bool pid_alive(u32 pid)
{ return pid && find_task(pid) != NULL; }

static int proc_file_id(const char *seg)
{
    if (!strcmp(seg, "status")) return PF_PID_STATUS;
    if (!strcmp(seg, "stat")) return PF_PID_STAT;
    if (!strcmp(seg, "cmdline")) return PF_PID_CMDLINE;
    if (!strcmp(seg, "maps")) return PF_PID_MAPS;
    if (!strcmp(seg, "cwd")) return PF_PID_CWD;
    return 0;
}

static int parse_pid_subtree(const char *rest, struct proc_node *out, u32 pid)
{
    char seg[64];
    out->pid = pid;
    if (!rest || !rest[0]) {
        out->kind = PK_PID;
        return 0;
    }
    const char *p = seg_next(rest, seg, sizeof(seg));
    int f = proc_file_id(seg);
    if (f) {
        if (*p) return LNXRM_ENOENT;
        out->kind = PK_FILE;
        out->file = (u8)f;
        return 0;
    }
    if (!strcmp(seg, "fd")) {
        if (!*p) {
            out->kind = PK_PID_FD;
            return 0;
        }
        p = seg_next(p, seg, sizeof(seg));
        bool ok;
        u32 fd = parse_u32(seg, &ok);
        if (!ok || *p) return LNXRM_ENOENT;
        out->kind = PK_FILE;
        out->file = PF_PID_FD;
        out->fd = fd;
        return 0;
    }
    if (!strcmp(seg, "task")) {
        if (!*p) {
            out->kind = PK_PID_TASK;
            return 0;
        }
        p = seg_next(p, seg, sizeof(seg));
        bool ok;
        u32 tid = parse_u32(seg, &ok);
        if (!ok || !tid) return LNXRM_ENOENT;
        return parse_pid_subtree(p, out, tid);
    }
    return LNXRM_ENOENT;
}

static int proc_parse(const char *path, struct proc_node *out)
{
    char seg[64];
    memset(out, 0, sizeof(*out));
    if (!path || !path[0]) {
        out->kind = PK_ROOT;
        return 0;
    }
    const char *p = seg_next(path, seg, sizeof(seg));
    if (!strcmp(seg, "self")) {
        u32 self = current ? current->tgid : 0;
        return parse_pid_subtree(p, out, self);
    }
    bool ok;
    u32 pid = parse_u32(seg, &ok);
    if (ok) {
        if (!pid || !pid_alive(pid)) return LNXRM_ENOENT;
        return parse_pid_subtree(p, out, pid);
    }

    static const struct {
        const char *name;
        u8 file;
    } globals[] = {
        {"meminfo", PF_MEMINFO},       {"stat", PF_STAT},
        {"uptime", PF_UPTIME},         {"version", PF_VERSION},
        {"cmdline", PF_CMDLINE},       {"mounts", PF_MOUNTS},
        {"filesystems", PF_FILESYSTEMS}, {"devices", PF_DEVICES},
        {"partitions", PF_PARTITIONS}, {"interrupts", PF_INTERRUPTS},
        {"buddyinfo", PF_BUDDYINFO},
        {"lockstat", PF_LOCKSTAT},
        {"diskstats", PF_DISKSTATS},
        {"iostat", PF_IOSTAT},
    };
    for (size_t i = 0; i < sizeof(globals) / sizeof(globals[0]); i++) {
        if (strcmp(seg, globals[i].name)) continue;
        if (*p) return LNXRM_ENOENT;
        out->kind = PK_FILE;
        out->file = globals[i].file;
        return 0;
    }
    if (!strcmp(seg, "sys")) {
        if (!*p) {
            out->kind = PK_SYS;
            return 0;
        }
        p = seg_next(p, seg, sizeof(seg));
        if (strcmp(seg, "kernel")) return LNXRM_ENOENT;
        if (!*p) {
            out->kind = PK_SYS_KERNEL;
            return 0;
        }
        p = seg_next(p, seg, sizeof(seg));
        bool host = !strcmp(seg, "hostname");
        if (!host && strcmp(seg, "osrelease")) return LNXRM_ENOENT;
        if (*p) return LNXRM_ENOENT;
        out->kind = PK_FILE;
        out->file = (u8)(host ? PF_HOSTNAME : PF_OSRELEASE);
        return 0;
    }
    if (!strcmp(seg, "irq")) {
        if (!*p) {
            out->kind = PK_IRQ;
            return 0;
        }
        p = seg_next(p, seg, sizeof(seg));
        bool ok;
        u32 line = parse_u32(seg, &ok);
        if (!ok || line >= NR_IRQ_LINES) return LNXRM_ENOENT;
        if (!*p) {
            out->kind = PK_IRQ_N;
            out->fd = line;
            return 0;
        }
        p = seg_next(p, seg, sizeof(seg));
        if (strcmp(seg, "smp_affinity") || *p) return LNXRM_ENOENT;
        out->kind = PK_FILE;
        out->file = PF_IRQ_AFFINITY;
        out->fd = line;
        return 0;
    }
    return LNXRM_ENOENT;
}

static bool kind_is_dir(u8 k)
{
    return k == PK_ROOT || k == PK_PID || k == PK_PID_FD || k == PK_PID_TASK ||
           k == PK_SYS || k == PK_SYS_KERNEL || k == PK_IRQ || k == PK_IRQ_N;
}

static u64 proc_ino(const struct proc_node *n)
{
    return 0x5000 + ((u64)n->kind << 24) + ((u64)n->pid << 8) +
           (u64)n->file * 4 + (u64)n->fd * 2 + 1;
}

static void proc_vn(struct vnode *vn, const struct proc_node *n)
{
    bool dir = kind_is_dir(n->kind);
    vn->type = dir ? V_DIR : V_REG;
    vn->ops = &procfs_ops;
    vn->fs_data = (void *)n;
    vn->ino = proc_ino(n);
    vn->uid = 0;
    vn->gid = 0;
    vn->nlink = 1;
    if (dir)
        vn->mode = LNXRM_S_IFDIR | 0555;
    else if (n->file == PF_HOSTNAME || n->file == PF_IRQ_AFFINITY)
        vn->mode = LNXRM_S_IFREG | 0644;
    else
        vn->mode = LNXRM_S_IFREG | 0444;
    vn->ro = (vn->mode & 0222) == 0;
}

/* ---------------- lookup / readdir ---------------- */

static int proc_lookup(void *mnt, const char *path, struct vnode *vn)
{
    (void)mnt;
    struct proc_node *n = kmalloc(sizeof(*n));
    if (!n) return LNXRM_ENOMEM;
    int rc = proc_parse(path, n);
    if (rc < 0) {
        kfree(n);
        return rc;
    }
    proc_vn(vn, n);
    return 0;
}

static void proc_close_node(void *mnt, void *node)
{
    (void)mnt;
    kfree(node);
}

static void dput(struct dirent_out *d, const char *name, u8 type)
{
    memset(d, 0, sizeof(*d));
    strncpy(d->name, name, sizeof(d->name) - 1);
    d->type = type;
}

#define DT_DIR_ 4
#define DT_REG_ 8

static int proc_getdent(void *mnt, void *dirnode, u64 *cookie, struct dirent_out *d)
{
    (void)mnt;
    struct proc_node *n = dirnode;

    if (n->kind == PK_ROOT) {
        static const struct {
            const char *name;
            u8 type;
        } names[] = {
            {"meminfo", DT_REG_},     {"stat", DT_REG_},
            {"uptime", DT_REG_},      {"version", DT_REG_},
            {"cmdline", DT_REG_},     {"mounts", DT_REG_},
            {"filesystems", DT_REG_}, {"devices", DT_REG_},
            {"partitions", DT_REG_},  {"interrupts", DT_REG_},
            {"buddyinfo", DT_REG_},   {"lockstat", DT_REG_},
            {"sys", DT_DIR_},
            {"self", DT_DIR_},
        };
        u64 nr = sizeof(names) / sizeof(names[0]);
        if (*cookie < nr) {
            dput(d, names[*cookie].name, names[*cookie].type);
            (*cookie)++;
            return 1;
        }
        int i = 0;
        struct task *t;
        u64 k = *cookie - nr;
        while ((t = task_iter(&i))) {
            if (t->pid == 0 || t->tgid != t->pid) continue;
            if (k-- == 0) {
                fmt_u32(d->name, t->pid);
                d->type = DT_DIR_;
                (*cookie)++;
                return 1;
            }
        }
        return 0;
    }

    if (n->kind == PK_PID) {
        static const struct {
            const char *name;
            u8 type;
        } names[] = {
            {"status", DT_REG_}, {"stat", DT_REG_}, {"cmdline", DT_REG_},
            {"maps", DT_REG_},   {"cwd", DT_REG_},  {"fd", DT_DIR_},
            {"task", DT_DIR_},
        };
        u64 nr = sizeof(names) / sizeof(names[0]);
        if (*cookie >= nr) return 0;
        dput(d, names[*cookie].name, names[*cookie].type);
        (*cookie)++;
        return 1;
    }

    if (n->kind == PK_PID_TASK) {
        struct task *leader = find_task(n->pid);
        u32 tgid = leader ? leader->tgid : n->pid;
        int i = 0;
        struct task *t;
        u64 k = *cookie;
        while ((t = task_iter(&i))) {
            if (t->tgid != tgid) continue;
            if (k-- == 0) {
                fmt_u32(d->name, t->pid);
                d->type = DT_DIR_;
                (*cookie)++;
                return 1;
            }
        }
        return 0;
    }

    if (n->kind == PK_PID_FD) {
        struct task *t = find_task(n->pid);
        if (!t || !t->files) return 0;
        u64 k = *cookie;
        for (int fd = 0; fd < NR_FDS; fd++) {
            if (!t->files->fds[fd]) continue;
            if (k-- == 0) {
                fmt_u32(d->name, (u32)fd);
                d->type = DT_REG_;
                (*cookie)++;
                return 1;
            }
        }
        return 0;
    }

    if (n->kind == PK_SYS) {
        if (*cookie) return 0;
        dput(d, "kernel", DT_DIR_);
        (*cookie)++;
        return 1;
    }
    if (n->kind == PK_SYS_KERNEL) {
        if (*cookie >= 2) return 0;
        dput(d, *cookie == 0 ? "hostname" : "osrelease", DT_REG_);
        (*cookie)++;
        return 1;
    }
    if (n->kind == PK_IRQ) {
        u64 k = *cookie;
        for (u32 i = 0; i < NR_IRQ_LINES; i++) {
            if (!irq_line_routed(i)) continue;
            if (k-- == 0) {
                fmt_u32(d->name, i);
                d->type = DT_DIR_;
                (*cookie)++;
                return 1;
            }
        }
        return 0;
    }
    if (n->kind == PK_IRQ_N) {
        if (*cookie) return 0;
        dput(d, "smp_affinity", DT_REG_);
        (*cookie)++;
        return 1;
    }
    return 0;
}

/* ---------------- sequences ---------------- */

static i64 proc_btime;
static bool proc_btime_ok;

/* Boot time is sampled once: the clock and the tick counter advance at
 * once, so every later read must report the same instant. */
static i64 btime_value(void)
{
    if (!proc_btime_ok) {
        i64 sec = 0, usec = 0;
        if (wall_clock(&sec, &usec) == 0) {
            proc_btime = sec - (i64)(jiffies / HZ);
            proc_btime_ok = true;
        }
    }
    return proc_btime_ok ? proc_btime : 0;
}

static const char *state_char(enum task_state s)
{
    switch (s) {
    case T_SLEEPING: return "S";
    case T_STOPPED: return "T";
    case T_ZOMBIE: return "Z";
    default: return "R";
    }
}

static const char *state_name(enum task_state s)
{
    switch (s) {
    case T_SLEEPING: return "sleeping";
    case T_STOPPED: return "stopped";
    case T_ZOMBIE: return "zombie";
    default: return "running";
    }
}

static u32 thread_count(u32 tgid)
{
    int i = 0;
    struct task *t;
    u32 n = 0;
    while ((t = task_iter(&i)))
        if (t->tgid == tgid) n++;
    return n;
}

static void task_comm(const struct task *t, char *out, size_t n)
{
    const char *s = t->name;
    for (const char *q = s; *q; q++)
        if (*q == '/') s = q + 1;
    size_t i = 0;
    for (; s[i] && i < n - 1 && i < 15; i++)
        out[i] = s[i] == ')' ? '_' : s[i];
    out[i] = 0;
}

static void sig_masks(const struct task *t, u64 *ign, u64 *cgt)
{
    *ign = 0;
    *cgt = 0;
    if (!t->sig) return;
    for (int s = 1; s < _NSIG && s < 64; s++) {
        void *h = t->sig->handlers[s];
        if (h == (void *)1)
            *ign |= 1ULL << s;
        else if (h)
            *cgt |= 1ULL << s;
    }
}

static int show_meminfo(struct seq_file *m)
{
    u64 total = pmm_total_bytes();
    u64 freeb = pmm_free_bytes();
    seq_printf(m, "MemTotal:       %lu kB\n", total / 1024);
    seq_printf(m, "MemFree:        %lu kB\n", freeb / 1024);
    seq_printf(m, "MemAvailable:   %lu kB\n", freeb / 1024);
    /* No page cache / swap accounting in this kernel: the two lines are
     * 0 because the categories do not exist, not because they measure 0. */
    seq_printf(m, "Buffers:        0 kB\n");
    seq_printf(m, "Cached:         0 kB\n");
    seq_printf(m, "SwapTotal:      0 kB\n");
    seq_printf(m, "SwapFree:       0 kB\n");
    return 0;
}

static int show_stat(struct seq_file *m)
{
    u64 user = 0, nice = 0, sys = 0, idle = 0;
    for (int i = 0; i < MAX_CPUS; i++) {
        if (!cpu_table[i].started && !cpu_table[i].bsp) continue;
        user += cpu_table[i].ticks[CPU_TICK_USER];
        sys += cpu_table[i].ticks[CPU_TICK_SYS];
        idle += cpu_table[i].ticks[CPU_TICK_IDLE];
    }
    seq_printf(m, "cpu  %lu %lu %lu %lu\n", user, nice, sys, idle);
    for (int i = 0; i < MAX_CPUS; i++) {
        if (!cpu_table[i].started && !cpu_table[i].bsp) continue;
        seq_printf(m, "cpu%d %lu %lu %lu %lu\n", i,
                   cpu_table[i].ticks[CPU_TICK_USER], 0UL,
                   cpu_table[i].ticks[CPU_TICK_SYS],
                   cpu_table[i].ticks[CPU_TICK_IDLE]);
    }
    u64 total = 0;
    for (int v = 0; v < 256; v++) total += irq_counts[v];
    seq_printf(m, "intr %lu", total);
    for (int i = 0; i < 16; i++) seq_printf(m, " %lu", irq_counts[32 + i]);
    seq_printf(m, "\nctxt %lu\n", sched_ctxt);
    seq_printf(m, "btime %ld\n", (long)btime_value());
    seq_printf(m, "processes %lu\n", sched_forks);
    u32 running = 0, blocked = 0;
    int i = 0;
    struct task *t;
    while ((t = task_iter(&i))) {
        if (t->pid == 0) continue;
        if (t->state == T_RUNNING || t->state == T_RUNNABLE) running++;
        else if (t->state == T_SLEEPING) blocked++;
    }
    seq_printf(m, "procs_running %u\n", running);
    seq_printf(m, "procs_blocked %u\n", blocked);
    return 0;
}

static int show_uptime(struct seq_file *m)
{
    u64 idle = 0;
    for (int i = 0; i < MAX_CPUS; i++) idle += cpu_table[i].ticks[CPU_TICK_IDLE];
    seq_printf(m, "%lu.%02lu %lu.%02lu\n", jiffies / HZ,
               (jiffies % HZ) * 100 / HZ, idle / HZ, (idle % HZ) * 100 / HZ);
    return 0;
}

static int show_version(struct seq_file *m)
{
    seq_printf(m, "LNXRM %s (x86_64) #1 SMP\n", LNXRM_OSRELEASE);
    return 0;
}

static int show_cmdline(struct seq_file *m)
{
    seq_printf(m, "%s\n", bootinfo.cmdline);
    return 0;
}

static int show_mounts(struct seq_file *m)
{
    int idx = 0;
    struct vfs_mount_info mi;
    while (vfs_mount_iter(&idx, &mi)) {
        const char *src = mi.source[0] ? mi.source : mi.fstype;
        seq_printf(m, "%s %s %s rw 0 0\n", src, mi.prefix, mi.fstype);
    }
    return 0;
}

static int show_filesystems(struct seq_file *m)
{
    seq_printf(m, "\text2\n\tfat32\nnodev\tdevfs\nnodev\tproc\nnodev\tsysfs\n");
    return 0;
}

static int show_devices(struct seq_file *m)
{
    seq_printf(m, "Character devices:\n");
    int idx = 0;
    const char *name;
    u64 ino;
    while (devfs_iter(&idx, &name, &ino))
        seq_printf(m, "%3lu %s\n", (unsigned long)ino, name);
    seq_printf(m, "\nBlock devices:\n");
    for (int i = 0; i < blkdev_count(); i++) {
        struct blkdev *b = blkdev_at(i);
        if (b) seq_printf(m, "%3d %s\n", i, b->name);
    }
    return 0;
}

static int show_partitions(struct seq_file *m)
{
    seq_printf(m, "major minor  #blocks  name\n");
    for (int i = 0; i < blkdev_count(); i++) {
        struct blkdev *b = blkdev_at(i);
        if (!b) continue;
        seq_printf(m, "%5d %5d %10lu %s\n", 0, i,
                   (unsigned long)(b->num_sectors / 2), b->name);
    }
    return 0;
}

static int show_interrupts(struct seq_file *m)
{
    /* One column per online CPU: which core actually took each line's
     * interrupts is what IRQ affinity changes. */
    u32 ncpu = smp_online_count();
    if (ncpu > MAX_CPUS) ncpu = MAX_CPUS;
    seq_printf(m, "           ");
    for (u32 c = 0; c < ncpu; c++) seq_printf(m, "     CPU%u", c);
    seq_printf(m, "\n");
    for (int i = 0; i < 16; i++) {
        const char *name = irq_get_name(i);
        seq_printf(m, "%3d:", 32 + i);
        for (u32 c = 0; c < ncpu; c++)
            seq_printf(m, " %8lu", (unsigned long)irq_cpu_counts[c][32 + i]);
        seq_printf(m, "  IO-APIC %s\n", name ? name : "unknown");
    }
    return 0;
}

/* /proc/irq/<n>/smp_affinity: the effective destination of one line, as a
 * hex CPU mask.  v1 delivers to one CPU per line, so the read-back is
 * always a single bit even when a multi-bit mask was written. */
static int show_irq_affinity(struct seq_file *m)
{
    struct proc_node *n = m->priv;
    seq_printf(m, "%lx\n", (unsigned long)irq_get_affinity(n->fd));
    return 0;
}

static int show_buddyinfo(struct seq_file *m)
{
    seq_printf(m, "Node 0, zone Normal");
    for (int o = 0; o < pmm_max_order(); o++)
        seq_printf(m, " %lu", pmm_order_free(o));
    seq_printf(m, "\n");
    return 0;
}

/* Per-device I/O totals, in Linux's /proc/diskstats column order (the
 * fields this kernel does not measure read as 0).  The counters are bumped
 * by blk_io_read()/blk_io_write(), i.e. once per transfer that really
 * reached a driver. */
static int show_diskstats(struct seq_file *m)
{
    for (int i = 0; i < blkdev_count(); i++) {
        struct blkdev *b = blkdev_at(i);
        if (!b) continue;
        u64 r = __atomic_load_n(&b->io_reads, __ATOMIC_RELAXED);
        u64 w = __atomic_load_n(&b->io_writes, __ATOMIC_RELAXED);
        u64 s = __atomic_load_n(&b->io_sectors, __ATOMIC_RELAXED);
        seq_printf(m, "%4d %7d %s %lu 0 %lu 0 %lu 0 %lu 0 0 0 0 0\n",
                   8, i, b->name, (unsigned long)r, (unsigned long)s,
                   (unsigned long)w, (unsigned long)s);
    }
    return 0;
}

/* P5: who issues the block traffic.  One line per online CPU. */
static int show_iostat(struct seq_file *m)
{
    u32 n = smp_online_count();
    for (u32 c = 0; c < n; c++) {
        struct cpu_info *ci = cpu_info_at(c);
        if (!ci) continue;
        seq_printf(m, "cpu%u reads=%lu writes=%lu\n", c,
                   (unsigned long)__atomic_load_n(&ci->blk_reads, __ATOMIC_RELAXED),
                   (unsigned long)__atomic_load_n(&ci->blk_writes, __ATOMIC_RELAXED));
    }
    return 0;
}

/* P0: aggregate per-CPU lock acquisition/contention counters.  A rising
 * spin_slow/mutex_slow ratio is what says which phase needs the next
 * lock split; the numbers are advisory, not an ABI. */
static int show_lockstat(struct seq_file *m)
{
    u64 fast = 0, slow = 0, mlock = 0, mslow = 0;
    u32 n = smp_online_count();
    for (u32 i = 0; i < n; i++) {
        struct cpu_info *c = cpu_info_at(i);
        if (!c) continue;
        fast += c->spin_fast;
        slow += c->spin_slow;
        mlock += c->mutex_lock;
        mslow += c->mutex_slow;
    }
    seq_printf(m, "spin_fast %lu\n", (unsigned long)fast);
    seq_printf(m, "spin_slow %lu\n", (unsigned long)slow);
    seq_printf(m, "mutex_lock %lu\n", (unsigned long)mlock);
    seq_printf(m, "mutex_slow %lu\n", (unsigned long)mslow);
    return 0;
}

/* ---- pid files ---- */

static int show_pid_status(struct seq_file *m, struct task *t)
{
    char comm[16];
    task_comm(t, comm, sizeof(comm));
    u64 ign, cgt;
    sig_masks(t, &ign, &cgt);
    u64 pages = t->mm ? t->mm->mem_pages : 0;
    seq_printf(m, "Name:\t%s\n", comm);
    seq_printf(m, "State:\t%s (%s)\n", state_char(t->state), state_name(t->state));
    seq_printf(m, "Tgid:\t%u\n", t->tgid);
    seq_printf(m, "Pid:\t%u\n", t->pid);
    seq_printf(m, "PPid:\t%u\n", t->parent_pid);
    seq_printf(m, "Uid:\t%u\t%u\t%u\t%u\n", t->cred.ruid, t->cred.uid,
               t->cred.suid, t->cred.uid);
    seq_printf(m, "Gid:\t%u\t%u\t%u\t%u\n", t->cred.rgid, t->cred.gid,
               t->cred.sgid, t->cred.gid);
    seq_printf(m, "Threads:\t%u\n", thread_count(t->tgid));
    seq_printf(m, "VmSize:\t%lu kB\n", (unsigned long)(pages * (PAGE_SIZE / 1024)));
    seq_printf(m, "VmRSS:\t%lu kB\n", (unsigned long)(pages * (PAGE_SIZE / 1024)));
    seq_printf(m, "SigQ:\t0/0\n");
    seq_printf(m, "SigPnd:\t%lx\n", (unsigned long)t->signal_pending);
    seq_printf(m, "ShdPnd:\t%lx\n", (unsigned long)(t->sig ? t->sig->pending : 0));
    seq_printf(m, "SigBlk:\t%lx\n", (unsigned long)t->sig_blocked);
    seq_printf(m, "SigIgn:\t%lx\n", (unsigned long)ign);
    seq_printf(m, "SigCgt:\t%lx\n", (unsigned long)cgt);
    /* One counter, two Linux names: every switch-out is voluntary here --
     * the scheduler has no involuntary-preemption record per task. */
    seq_printf(m, "voluntary_ctxt_switches:\t%lu\n",
               (unsigned long)t->nvcsw);
    seq_printf(m, "nonvoluntary_ctxt_switches:\t0\n");
    return 0;
}

/* The 52 fields of Linux's /proc/<pid>/stat, in order.  Every number is
 * either measured by this kernel or an explicit 0 for a statistic it does
 * not keep (child times/faults, swap, address-program bounds); the
 * scheduler-dependent ones describe what this scheduler actually does:
 * policy SCHED_OTHER, nice 0, one run queue per CPU. */
static int show_pid_stat(struct seq_file *m, struct task *t)
{
    char comm[16];
    task_comm(t, comm, sizeof(comm));
    u64 ign, cgt;
    sig_masks(t, &ign, &cgt);
    u64 pages = t->mm ? t->mm->mem_pages : 0;
    u32 cpu = t->cpu_id != (u32)-1 ? t->cpu_id : t->last_cpu;
    seq_printf(m,
               "%u (%s) %s %u %u %u 0 -1 0 %lu 0 %lu 0 %lu %lu 0 0 20 0 %u "
               "0 %lu %lu %lu 0 0 0 0 0 0 %lu %lu %lu %lu 0 0 0 17 %u 0 0 "
               "0 0 0 0 0 %lu 0 0 0 0 0 %d\n",
               t->pid, comm, state_char(t->state), t->parent_pid, t->pid,
               t->pid,
               (unsigned long)(t->mm ? t->mm->min_flt : 0),
               (unsigned long)(t->mm ? t->mm->maj_flt : 0),
               (unsigned long)t->utime_ticks, (unsigned long)t->stime_ticks,
               thread_count(t->tgid), (unsigned long)t->start_jiffies,
               (unsigned long)(pages * PAGE_SIZE),
               (unsigned long)pages,
               (unsigned long)t->signal_pending,
               (unsigned long)t->sig_blocked, (unsigned long)ign,
               (unsigned long)cgt, cpu,
               (unsigned long)(t->mm ? (u64)t->mm->brk_base : 0),
               t->exit_code);
    return 0;
}

static int show_pid_cmdline(struct seq_file *m, struct task *t)
{
    for (u32 i = 0; i < t->cmdline_len && i < sizeof(t->cmdline); i++)
        seq_putc(m, t->cmdline[i]);
    return 0;
}

static int show_pid_cwd(struct seq_file *m, struct task *t)
{
    seq_printf(m, "%s\n", t->fs ? t->fs->cwd : "/");
    return 0;
}

static int show_pid_fd(struct seq_file *m, struct proc_node *n, struct task *t)
{
    if (!t->files || n->fd >= NR_FDS) return LNXRM_ENOENT;
    u64 flags;
    char pbuf[128];
    bool have = false;
    /* The table lock covers the removal too, so a non-NULL slot here is a
     * live file: close() could only have taken it out under this lock. */
    spin_lock_irqsave(&t->files->lock, &flags);
    struct file *f = t->files->fds[n->fd];
    if (f) {
        memcpy(pbuf, f->path, sizeof(pbuf));
        pbuf[sizeof(pbuf) - 1] = 0;
        have = true;
    }
    spin_unlock_irqrestore(&t->files->lock, flags);
    if (!have) return LNXRM_ENOENT;
    seq_printf(m, "%s\n", pbuf);
    return 0;
}

static int show_hostname(struct seq_file *m)
{
    seq_printf(m, "%s\n", proc_hostname);
    return 0;
}

static int show_osrelease(struct seq_file *m)
{
    seq_printf(m, "%s\n", LNXRM_OSRELEASE);
    return 0;
}

static int show_single(struct seq_file *m, struct proc_node *n)
{
    switch (n->file) {
    case PF_MEMINFO: return show_meminfo(m);
    case PF_STAT: return show_stat(m);
    case PF_UPTIME: return show_uptime(m);
    case PF_VERSION: return show_version(m);
    case PF_CMDLINE: return show_cmdline(m);
    case PF_MOUNTS: return show_mounts(m);
    case PF_FILESYSTEMS: return show_filesystems(m);
    case PF_DEVICES: return show_devices(m);
    case PF_PARTITIONS: return show_partitions(m);
    case PF_INTERRUPTS: return show_interrupts(m);
    case PF_IRQ_AFFINITY: return show_irq_affinity(m);
    case PF_DISKSTATS: return show_diskstats(m);
    case PF_IOSTAT: return show_iostat(m);
    case PF_BUDDYINFO: return show_buddyinfo(m);
    case PF_LOCKSTAT: return show_lockstat(m);
    case PF_HOSTNAME: return show_hostname(m);
    case PF_OSRELEASE: return show_osrelease(m);
    case PF_PID_STATUS:
    case PF_PID_STAT:
    case PF_PID_CMDLINE:
    case PF_PID_CWD:
    case PF_PID_FD: {
        struct task *t = find_task(n->pid);
        if (!t) return LNXRM_ENOENT;
        if (n->file == PF_PID_STATUS) return show_pid_status(m, t);
        if (n->file == PF_PID_STAT) return show_pid_stat(m, t);
        if (n->file == PF_PID_CMDLINE) return show_pid_cmdline(m, t);
        if (n->file == PF_PID_CWD) return show_pid_cwd(m, t);
        return show_pid_fd(m, n, t);
    }
    default: return LNXRM_ENOENT;
    }
}

static void *proc_seq_start(struct seq_file *m, u64 *pos)
{
    if (*pos) return NULL;
    return m->priv;
}

static void *proc_seq_next(struct seq_file *m, void *v, u64 *pos)
{
    (void)m;
    (void)v;
    (*pos)++;
    return NULL;
}

static void proc_seq_stop(struct seq_file *m, void *v)
{
    (void)m;
    (void)v;
}

static int proc_seq_show(struct seq_file *m, void *v)
{
    (void)v;
    return show_single(m, m->priv);
}

static struct seq_operations proc_seq_ops = {
    .start = proc_seq_start,
    .next = proc_seq_next,
    .stop = proc_seq_stop,
    .show = proc_seq_show,
};

/* ---- maps: one VMA per record ---- */

static void *proc_maps_start(struct seq_file *m, u64 *pos)
{
    struct proc_node *n = m->priv;
    struct task *t = find_task(n->pid);
    if (!t || !t->mm) return NULL;
    struct mm_struct *mm = t->mm;
    struct vma *v;
    u64 flags;
    spin_lock_irqsave(&mm->lock, &flags);
    v = mm->vmas;
    for (u64 i = 0; v && i < *pos; i++) v = v->next;
    if (v) {
        n->snap = *v;
        n->snap_path[0] = 0;
        if (v->file) {
            strncpy(n->snap_path, v->file->path, sizeof(n->snap_path) - 1);
            n->snap_path[sizeof(n->snap_path) - 1] = 0;
        }
    }
    spin_unlock_irqrestore(&mm->lock, flags);
    return v ? &n->snap : NULL;
}

static void *proc_maps_next(struct seq_file *m, void *v, u64 *pos)
{
    (void)v;
    (*pos)++;
    return proc_maps_start(m, pos);
}

static int proc_maps_show(struct seq_file *m, void *vp)
{
    struct proc_node *n = m->priv;
    struct vma *v = vp;
    char prot[5];
    prot[0] = (v->prot & LNXRM_PROT_READ) ? 'r' : '-';
    prot[1] = (v->prot & LNXRM_PROT_WRITE) ? 'w' : '-';
    prot[2] = (v->prot & LNXRM_PROT_EXEC) ? 'x' : '-';
    prot[3] = (v->flags & LNXRM_MAP_SHARED) ? 's' : 'p';
    prot[4] = 0;
    seq_printf(m, "%lx-%lx %s %08lx 00:00 0 %s\n", v->start, v->end, prot,
               v->file_off, n->snap_path);
    return 0;
}

static struct seq_operations proc_maps_ops = {
    .start = proc_maps_start,
    .next = proc_maps_next,
    .stop = proc_seq_stop,
    .show = proc_maps_show,
};

/* ---------------- fs_ops doors ---------------- */

static int proc_open_node(void *mnt, void *node, void **ctx, int flags)
{
    (void)mnt;
    (void)flags;
    struct proc_node *n = node;
    if (n->kind != PK_FILE) return 0;
    struct seq_operations *op = n->file == PF_PID_MAPS ? &proc_maps_ops
                                                       : &proc_seq_ops;
    struct seq_file *m = seq_open(op, n);
    if (!m) return LNXRM_ENOMEM;
    *ctx = m;
    return 0;
}

static long proc_read_ctx(void *mnt, void *node, void *ctx, u64 off, void *buf,
                          size_t n)
{
    (void)mnt;
    (void)node;
    return seq_read(ctx, off, buf, n);
}

static long proc_write_ctx(void *mnt, void *node, void *ctx, u64 off,
                           const void *buf, size_t n)
{
    (void)mnt;
    (void)ctx;
    struct proc_node *pn = node;
    if (pn->file == PF_IRQ_AFFINITY) {
        /* One hex CPU mask, the shape Linux accepts.  The line is
         * re-routed immediately: mask -> reprogram -> unmask, so no
         * interrupt in flight is delivered to the old CPU. */
        if (off != 0 || !buf || !n || n >= 32) return LNXRM_EINVAL;
        char tmp[32];
        memcpy(tmp, buf, n);
        tmp[n] = 0;
        size_t len = n;
        while (len && (tmp[len - 1] == '\n' || tmp[len - 1] == '\r' ||
                       tmp[len - 1] == ' '))
            tmp[--len] = 0;
        if (!len) return LNXRM_EINVAL;
        size_t i = 0;
        if (len > 1 && tmp[0] == '0' && (tmp[1] == 'x' || tmp[1] == 'X')) i = 2;
        if (i >= len) return LNXRM_EINVAL;
        u64 mask = 0;
        for (; i < len; i++) {
            char ch = tmp[i];
            u32 v;
            if (ch >= '0' && ch <= '9') v = (u32)(ch - '0');
            else if (ch >= 'a' && ch <= 'f') v = (u32)(ch - 'a' + 10);
            else if (ch >= 'A' && ch <= 'F') v = (u32)(ch - 'A' + 10);
            else return LNXRM_EINVAL;
            mask = (mask << 4) | v;
        }
        int rc = irq_set_affinity(pn->fd, mask);
        return rc ? rc : (long)n;
    }
    if (pn->file != PF_HOSTNAME) return LNXRM_EACCES;
    if (off != 0) return LNXRM_EINVAL;
    if (!buf || !n || n >= PROC_HOSTNAME_MAX) return LNXRM_EINVAL;
    char tmp[PROC_HOSTNAME_MAX];
    memcpy(tmp, buf, n);
    tmp[n] = 0;
    size_t len = n;
    while (len && (tmp[len - 1] == '\n' || tmp[len - 1] == '\r')) tmp[--len] = 0;
    if (!len) return LNXRM_EINVAL;
    memcpy(proc_hostname, tmp, len + 1);
    return (long)n;
}

static void proc_close_ctx(void *mnt, void *node, void *ctx)
{
    (void)mnt;
    (void)node;
    seq_close(ctx);
}

struct fs_ops procfs_ops = {
    .lookup = proc_lookup,
    .getdent = proc_getdent,
    .close_node = proc_close_node,
    .open_node = proc_open_node,
    .read_ctx = proc_read_ctx,
    .write_ctx = proc_write_ctx,
    .close_ctx = proc_close_ctx,
    .name = "proc",
};
