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

#include <sys/vfs.h>
#include <sys/dev.h>
#include <sys/pipe.h>
#include <sys/shm.h>
#include <sys/sched.h>
#include <cpu.h>
#include <sys/protect.h>
#include <sys/rtc.h>
#include <console.h>
#include <io.h> /* outb/inb — reset line and ACPI PM1 port */
#include <acpi.h> /* acpi_pm1a_cnt() — ACPI S5 power-off */
#include <mm/mm.h>
#include <mm/vma.h>
#include <internal/syscall_internal.h>

typedef long (*sys_fn)(struct intr_frame *f, u64 a3);

enum {
    GATE_ADMIN = 1u << 0,
};

struct sysent {
    sys_fn fn;        /* NULL: a number this kernel does not implement */
    u8 gates;         /* GATE_* bits, applied in the order listed above */
    const char *name; /* what a refused gate reports */
};

static const struct sysent sysents[LNXRM_SYSCALL_LAST + 1] = {
    [SYS_read]      = { h_read, 0, NULL },
    [SYS_write]     = { h_write, 0, NULL },
    [SYS_open]      = { h_open, 0, NULL },
    [SYS_close]     = { h_close, 0, NULL },
    [SYS_lseek]     = { h_lseek, 0, NULL },
    [SYS_brk]       = { h_brk, 0, NULL },
    [SYS_getdent]   = { h_getdent, 0, NULL },
    [SYS_dup2]      = { h_dup2, 0, NULL },
    [SYS_nanosleep] = { h_nanosleep, 0, NULL },
    [SYS_getpid]    = { h_getpid, 0, NULL },
    [SYS_fork]      = { h_fork, 0, NULL },
    [SYS_execve]    = { h_execve, 0, NULL },
    [SYS_exit]      = { h_exit, 0, NULL },
    [SYS_wait4]     = { h_wait4, 0, NULL },
    [SYS_kill]      = { h_kill, 0, NULL },
    [SYS_uname]     = { h_uname, 0, NULL },
    [SYS_sigaction] = { h_sigaction, 0, NULL },
    [SYS_sigprocmask] = { h_sigprocmask, 0, NULL },
    [SYS_getppid]   = { h_getppid, 0, NULL },
    [SYS_ps]        = { h_ps, GATE_ADMIN, "ps" },
    [SYS_sigreturn] = { h_sigreturn, 0, NULL },
    [SYS_diskinfo]  = { h_diskinfo, GATE_ADMIN, "diskinfo" },
    [SYS_mkdir]     = { h_mkdir, 0, NULL },
    [SYS_unlink]    = { h_unlink, 0, NULL },
    [SYS_rmdir]     = { h_rmdir, 0, NULL },
    [SYS_rename]    = { h_rename, 0, NULL },
    [SYS_setuid]    = { h_setuid, 0, NULL },
    [SYS_sync]      = { h_sync, 0, NULL },
    [SYS_mmap]      = { h_mmap, 0, NULL },
    [SYS_munmap]    = { h_munmap, 0, NULL },
    [SYS_mprotect]  = { h_mprotect, 0, NULL },
    [SYS_stat]      = { h_stat, 0, NULL },
    [SYS_gettimeofday] = { h_gettimeofday, 0, NULL },
    [SYS_pipe]      = { h_pipe, 0, NULL },
    [SYS_reboot]    = { h_reboot, GATE_ADMIN, "reboot" },
    [SYS_chdir]     = { h_chdir, 0, NULL },
    [SYS_getcwd]    = { h_getcwd, 0, NULL },
    [SYS_shm_open]  = { h_shm_open, 0, NULL },
    [SYS_shm_unlink] = { h_shm_unlink, 0, NULL },
    [SYS_arch_prctl] = { h_arch_prctl, 0, NULL },
    [SYS_clone]       = { h_clone,       0, NULL },
    [SYS_futex]       = { h_futex,       0, NULL },
    [SYS_shutdown]   = { h_shutdown,   GATE_ADMIN, "shutdown" },
    [SYS_mount]      = { h_mount,      GATE_ADMIN, "mount" },
    [SYS_umount]     = { h_umount,     GATE_ADMIN, "umount" },
    [SYS_symlink]     = { h_symlink,     0, NULL },
    [SYS_link]        = { h_link,        0, NULL },
    [SYS_readlink]    = { h_readlink,    0, NULL },
    [SYS_lstat]       = { h_lstat,       0, NULL },
    [SYS_ioctl]       = { h_ioctl,       0, NULL },
    [SYS_getuid]      = { h_getuid,      0, NULL },
    [SYS_geteuid]     = { h_geteuid,     0, NULL },
    [SYS_getgid]      = { h_getgid,      0, NULL },
    [SYS_getegid]     = { h_getegid,     0, NULL },
    [SYS_setgid]      = { h_setgid,      0, NULL },
    [SYS_seteuid]     = { h_seteuid,     0, NULL },
    [SYS_setegid]     = { h_setegid,     0, NULL },
    [SYS_setreuid]    = { h_setreuid,    0, NULL },
    [SYS_setregid]    = { h_setregid,    0, NULL },
    [SYS_setresuid]   = { h_setresuid,   0, NULL },
    [SYS_setresgid]   = { h_setresgid,   0, NULL },
    [SYS_getgroups]   = { h_getgroups,   0, NULL },
    [SYS_setgroups]   = { h_setgroups,   0, NULL },
    [SYS_umask]       = { h_umask,       0, NULL },
    [SYS_chmod]       = { h_chmod,       0, NULL },
    [SYS_fchmod]      = { h_fchmod,      0, NULL },
    [SYS_chown]       = { h_chown,       0, NULL },
    [SYS_fchown]      = { h_fchown,      0, NULL },
    [SYS_lchown]      = { h_lchown,      0, NULL },
    [SYS_access]      = { h_access,      0, NULL },
    [SYS_fstat]       = { h_fstat,       0, NULL },
    [SYS_openat]      = { h_openat,      0, NULL },
    [SYS_faccessat]   = { h_faccessat,   0, NULL },
    [SYS_swapon]      = { h_swapon,      0, NULL },
    [SYS_swapoff]     = { h_swapoff,     0, NULL },
};

static long syscall_do(struct intr_frame *f, u64 nr, u64 a3)
{
    const struct sysent *e = nr <= (u64)LNXRM_SYSCALL_LAST ? &sysents[nr] : NULL;

    if (!e || !e->fn) {
        kprintf("[sys] unknown syscall %lu from pid %u\n", (unsigned long)nr,
                current ? current->pid : 0);
        return LNXRM_ENOSYS;
    }

    long ret;
    if (e->gates & GATE_ADMIN) {
        if ((ret = cap_gate(CAP_SYS_ADMIN, "CAP_SYS_ADMIN", e->name)) != 0) return ret;
    }
    return e->fn(f, a3);
}

const char *syscall_name(u64 nr)
{
    static const char *const names[] = {
#define LNXRM_SYS(name, n) [n] = #name,
#include <lnxrm_syscalls.def>
#undef LNXRM_SYS
    };
    if (nr >= sizeof(names) / sizeof(names[0]) || !names[nr]) return "?";
    return names[nr];
}

void syscall_entry(struct intr_frame *f)
{
    if (g_smap) __asm__ volatile("clac" ::: "memory");

    __asm__ volatile("sti" ::: "memory");

    BUG_ON(current && current->cred.kind == CRED_KXLD);

    if (current) {
        current->tf = f;
        current->last_sys = (u32)f->rax;
    }

    /* "diag" boot: the first calls of the first processes say what an unknown
     * userland expects from this kernel.  Bounded, and off by default. */
    extern bool diag;
    static u32 trace_left = 48;
    if (diag && current && current->pid && trace_left) {
        trace_left--;
        kprintf("[sys] p%u nr=%lu %s\n", current->pid, (unsigned long)f->rax,
                syscall_name(f->rax));
    }

    long ret = syscall_do(f, f->rax, f->rdx);

    f->rax = (u64)(long)ret;
    f->rflags |= 0x200;
    if (current && (f->cs & 3) == 3) do_signal_check(current);
}

#ifdef CONFIG_KTEST
long syscall_probe(u64 nr, u64 a1, u64 a2, u64 a3)
{
    return syscall_probe6(nr, a1, a2, a3, 0, (u64)-1, 0);
}

long syscall_probe6(u64 nr, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    struct intr_frame f;

    memset(&f, 0, sizeof(f));
    f.rax = nr;
    f.rdi = a1;
    f.rsi = a2;
    f.rdx = a3;     /* third:  prot / len             */
    f.r10 = a4;     /* fourth: mmap flags              */
    f.r8 = a5;      /* fifth:  mmap fd                */
    f.r9 = a6;      /* sixth:  mmap offset            */
    return syscall_do(&f, nr, a3);
}
#endif
