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

/* System call dispatch (nr in rax, args in rdi rsi rdx r10 r8 r9 -- the
 * Linux six-register layout).  Two doors reach it: the `syscall`
 * instruction through entry_SYSCALL_64 (the one userland uses) and
 * `int 0x80` through isr128, kept as the compatibility gate.  Both build
 * the same struct intr_frame, which is why nothing below knows or cares
 * which one it was entered from. */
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

/* ================= dispatch =================
 *
 * One row per system call: the entry point, the gates that must answer
 * before it runs, and the name those gates print when they refuse.  The
 * h_* functions live in the family files beside this one (sys_file.c,
 * sys_proc.c, sys_cred.c, sys_misc.c) and are only the frame-to-C
 * translation -- one call wide, no dispatch logic of their own.
 *
 * Adding a call: a number in lnxrm_syscalls.def, one wrapper, one row
 * here.  LNXRM_SYSCALL_LAST is the table's bound, so every number above
 * it still answers ENOSYS without needing a row of its own. */
typedef long (*sys_fn)(struct intr_frame *f, u64 a3);

enum {
    /* the process table and the block-device list enumerate
     * everyone else's state, and so does every raw device surface that
     * names a kernel object -- one CAP_SYS_ADMIN receipt each, printed by
     * cap_gate naming the row that said no. */
    GATE_ADMIN = 1u << 0,
};

struct sysent {
    sys_fn fn;        /* NULL: a number this kernel does not implement */
    u8 gates;         /* GATE_* bits, applied in the order listed above */
    const char *name; /* what a refused gate reports */
};

/* The table itself, in lnxrm_syscalls.def order.  Rows are complete on
 * purpose: clang's -Wmissing-field-initializers (under -Wextra) flags a
 * partial one, so the two zero fields are spelled out rather than left. */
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
    /* 37/38: no gate.  Sharing memory is not a privileged act, and unlike
     * open/unlink these never name anything on a volume -- the table they
     * look in is their own (kernel/fs/shm.c), so there is no path a caller
     * could aim at /etc to worry about. */
    [SYS_shm_open]  = { h_shm_open, 0, NULL },
    [SYS_shm_unlink] = { h_shm_unlink, 0, NULL },
    /* 39: no gate.  arch_prctl names nothing but the CALLER's own segment
     * bases, every address it accepts is confined to ring 3 by
     * USER_MAX_VMA, and there is no object here another process could aim
     * at -- so the only thing a "capability" would be gating is a program
     * editing its own TLS. */
    [SYS_arch_prctl] = { h_arch_prctl, 0, NULL },
    [SYS_clone]       = { h_clone,       0, NULL },
    [SYS_futex]       = { h_futex,       0, NULL },
    /* 40: GATE_ADMIN.  Halting, powering off or resetting the machine is an
     * administrative act -- root passes, a plain user answers -EACCES. */
    [SYS_shutdown]   = { h_shutdown,   GATE_ADMIN, "shutdown" },
    /* 41/42: GATE_ADMIN.  A mount changes what every path in the system
     * resolves through (and umount takes a subtree away); the root volume
     * stays "/" -- neither call can detach it. */
    [SYS_mount]      = { h_mount,      GATE_ADMIN, "mount" },
    [SYS_umount]     = { h_umount,     GATE_ADMIN, "umount" },
    /* 43..46: no gate.  Creating or inspecting a name is the same
     * administrative surface open/unlink/stat already expose. */
    [SYS_symlink]     = { h_symlink,     0, NULL },
    [SYS_link]        = { h_link,        0, NULL },
    [SYS_readlink]    = { h_readlink,    0, NULL },
    [SYS_lstat]       = { h_lstat,       0, NULL },
    /* 47: no gate.  The device decides what a request means and whether it
     * is allowed; the dispatcher hands it both scalars untouched. */
    [SYS_ioctl]       = { h_ioctl,       0, NULL },
    /* 50..72: the permission model.  No dispatcher gate on any of them:
     * each call applies its own credential rule (the set-id transitions in
     * cred_*, the owner checks in the VFS), and a blanket capability gate
     * here would make chmod/chown root-only instead of owner-only. */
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
};

/* Look the row up, refuse what the gates refuse, then run it.  Register
 * ABI plumbing lives in syscall_entry(); everything after that is this. */
static long syscall_do(struct intr_frame *f, u64 nr, u64 a3)
{
    const struct sysent *e = nr <= (u64)LNXRM_SYSCALL_LAST ? &sysents[nr] : NULL;

    if (!e || !e->fn) {
        /* Anything the table does not name: numbers above LNXRM_SYSCALL_LAST. */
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

void syscall_entry(struct intr_frame *f)
{
    /* Same ring-0 entry contract as isr_common: a user-set EFLAGS.AC must
     * not survive into the kernel (it would disable SMAP for everything
     * below), while the iretq frame restores the user's flags later. */
    if (g_smap) __asm__ volatile("clac" ::: "memory");

    /* kxld exists to protect the kernel and never acts as a
     * user-side client; reaching the syscall path as kxld means a
     * privilege invariant broke. */
    BUG_ON(current && current->cred.kind == CRED_KXLD);

    if (current) current->tf = f;

    /* Third argument = rdx, the third slot of the Linux layout.  It is a
     * separate parameter only because sysent rows take (frame, a3); the
     * other five are read out of the frame by the handler that wants them. */
    long ret = syscall_do(f, f->rax, f->rdx);

    f->rax = (u64)(long)ret;
    f->rflags |= 0x200;
    /* Handle pending SIGSTOP/SIGCONT/SIGKILL and default-terminate signals
     * before iretq back to user mode. */
    if (current && (f->cs & 3) == 3) do_signal_check(current);
}

#ifdef CONFIG_KTEST
/* ktest hook: run the dispatch table against caller-built arguments.
 *
 * syscall_entry()'s half of the contract -- CLAC, the kxld BUG_ON, the tf
 * save, the signal check -- is ring-0 *user-entry* plumbing and starts
 * with a ring-3 `syscall` or `int 0x80`, neither of which a kernel
 * self-test can raise on itself.  The other half -- the capability/owner
 * gates, the pointer validation, the per-syscall error codes -- is what the
 * self-test wants, and this calls exactly that half: syscall_do() with a
 * zeroed frame.  Not reachable from user space (it is not a syscall of its
 * own) and built only when CONFIG_KTEST is defined. */
long syscall_probe(u64 nr, u64 a1, u64 a2, u64 a3)
{
    /* The three-argument shape every existing call uses.  mmap is wider
     * than this now, so its last three arguments default to "no file, no
     * flags, no offset" -- which is exactly what an anonymous mapping is --
     * and a test that wants a real descriptor goes through
     * syscall_probe6().  Zeroing them rather than reading a fresh frame
     * is what keeps the two-argument callers of SYS_mmap honest. */
    return syscall_probe6(nr, a1, a2, a3, 0, (u64)-1, 0);
}

long syscall_probe6(u64 nr, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    struct intr_frame f;

    /* Lay the six arguments out exactly where a real entry would have
     * left them: rdi rsi rdx r10 r8 r9, the Linux six-register layout the
     * `syscall` instruction's caller uses. */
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
