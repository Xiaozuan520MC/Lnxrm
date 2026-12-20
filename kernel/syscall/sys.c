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

/* uname/gettimeofday/ps: the small system-information syscalls.  Split
 * out of kernel/syscall.c (Linux keeps these in kernel/sys.c). */
#include <sys/sched.h>
#include <sys/rtc.h>
#include <sys/vfs.h> /* sys_sync */
#include <console.h>
#include <io.h>
#include <acpi.h>
#include <uapi/lnxrm_abi.h>
#include <internal/syscall_internal.h>
/* ---- uname() ---- */
long sys_uname(struct lnxrm_utsname *u)
{
    struct lnxrm_utsname k;

    if (!u) return LNXRM_EFAULT;
    memset(&k, 0, sizeof(k));
    strncpy(k.sysname, "lnxrm", sizeof(k.sysname) - 1);
    strncpy(k.nodename, "lnxrm", sizeof(k.nodename) - 1);
    strncpy(k.release, "v0.09", sizeof(k.release) - 1);
    strncpy(k.version, "Lnxrm v0.09 " __DATE__ " " __TIME__, sizeof(k.version) - 1);
    strncpy(k.machine, "x86-64", sizeof(k.machine) - 1);
    if (copy_to_user(u, &k, sizeof(k)) < 0) return LNXRM_EFAULT;
    return 0;
}

/* ---- gettimeofday(32): the wall clock ----
 *
 * Two arguments, exactly as Linux has them, with Linux's answer to the
 * second one: the timezone struct is written as zeros (this kernel has no
 * DST rule and the RTC reads as UTC -- see kernel/rtc.c).  Either
 * pointer may be NULL; both NULL is EINVAL, because a call that asks for
 * nothing is a mistake rather than a request to be satisfied.  The clock
 * itself is wall_clock()'s: an RTC sample advanced by the calibrated TSC,
 * so it never waits after the first call and never steps backwards. */
long sys_gettimeofday(struct lnxrm_timeval *tv, struct lnxrm_timezone *tz)
{
    if (!tv && !tz) return LNXRM_EINVAL;

    if (tz) {
        struct lnxrm_timezone z = {0, 0};
        if (copy_to_user(tz, &z, sizeof(z)) < 0) return LNXRM_EFAULT;
    }
    if (tv) {
        i64 sec = 0, usec = 0;
        int rc = wall_clock(&sec, &usec);
        if (rc < 0) return rc;
        struct lnxrm_timeval v = {sec, usec};
        if (copy_to_user(tv, &v, sizeof(v)) < 0) return LNXRM_EFAULT;
    }
    return 0;
}

long h_uname(struct intr_frame *f, u64 a3)
{
    return sys_uname((struct lnxrm_utsname *)f->rdi);
}
long h_gettimeofday(struct intr_frame *f, u64 a3)
{
    return sys_gettimeofday((struct lnxrm_timeval *)f->rdi,
                            (struct lnxrm_timezone *)f->rsi);
}
long h_ps(struct intr_frame *f, u64 a3)
{
    return sys_ps((struct lnxrm_ps_entry *)f->rdi, (int)f->rsi);
}
long sys_ps(struct lnxrm_ps_entry *ubuf, int max)
{
    int i = 0;
    int n = 0;

    if (max < 0) return LNXRM_EINVAL;
    if (max > NR_TASKS) max = NR_TASKS;
    if (max && !ubuf) return LNXRM_EFAULT;

    for (struct task *t = task_iter(&i); t && n < max; t = task_iter(&i)) {
        struct lnxrm_ps_entry e;

        if (t->state == T_UNUSED || t->state == T_EMBRYO) continue;
        memset(&e, 0, sizeof(e));
        e.pid = (int32_t)t->pid;
        e.ppid = (int32_t)t->parent_pid; /* pid half of the link */
        e.cpu = (int32_t)t->cpu_id;
        e.state = (int32_t)t->state;
        e.kind = (int32_t)t->cred.kind;
        e.uid = (int32_t)t->cred.uid;
        /* what this task's user space costs. Read without the task
         * lock -- the counters are plain u64s, so a snapshot taken while
         * the owner is mid-brk is at worst one page out of date. */
        e.mem_kib = (int32_t)(t->mm->mem_pages * (PAGE_SIZE / 1024));
        e.peak_kib = (int32_t)(t->mm->mem_peak * (PAGE_SIZE / 1024));
        strncpy(e.name, t->name, sizeof(e.name) - 1);
        if (copy_to_user(ubuf + n, &e, sizeof(e)) < 0) return LNXRM_EFAULT;
        n++;
    }
    return n;
}

/* ---- shutdown(40): halt / power off / reset the machine ----
 *
 * One call, three commands (values match Linux's RB_*):
 *   LNXRM_RB_HALT      (0):  cli; hlt forever -- stop, do not reset
 *   LNXRM_RB_REBOOT    (1):  pulse the chipset reset line -- soft reset
 *   LNXRM_RB_POWER_OFF (2):  write SLP_TYP=5|SLP_EN to the ACPI PM1a_CNT
 *                            port from the FADT, asking the platform to
 *                            switch off; QEMU honours it and exits cleanly
 *
 * The CAP_SYS_ADMIN gate lives on the dispatch row, so only root ever
 * reaches here.  sys_sync() runs first so cached dirty sectors hit the
 * disk before anything powers down.  No path returns on success -- the
 * gate is the only refusal a caller can ever see. */
static void machine_halt(void)
{
    kprintf("[sys] shutdown: halt\n");
    for (;;) __asm__ volatile("cli; hlt");
}

static void machine_power_off(void)
{
    kprintf("[sys] shutdown: power off\n");
    u32 port = acpi_pm1a_cnt();
    if (port) {
        /* SLP_TYP = 5 (S5/soft off) at bits 10..12, SLP_EN = 1 at bit 13.
         * The high word must be the SLPTYP value; QEMU reads this and
         * exits with status 0 instead of resetting. */
        acpi_enable_pm();
        u8 typ = acpi_slp_typ() & 7;
        u16 cur = inw(port);
        u16 val = (u16)((cur & ~(0x7u << 10)) | ((u16)typ << 10));
        kprintf("[sys] shutdown: PM1a_CNT=%#x SLP_TYP=%u SCI_EN=%u\n",
                port, typ, cur & 1);
        outw(port, val);                     /* SLP_TYP, SLP_EN=0 */
        outw(port, (u16)(val | (1u << 13))); /* then SLP_EN */
        /* If the platform did not take it, nothing else to try: halt. */
    } else {
        kprintf("[sys] shutdown: no ACPI PM1a_CNT, halting\n");
    }
    for (;;) __asm__ volatile("cli; hlt");
}

/* ~10 ms of I/O-port reads: lets a reset command take effect before the
 * next (stronger) door fires. */
static void reset_delay(void)
{
    for (int i = 0; i < 10000; i++)
        (void)inb(0x80);
}

static void machine_reset(void)
{
    kprintf("[sys] shutdown: reboot\n");
    /* Warm reset first: wait for the 8042 input buffer (a full one drops
     * the command), pulse 0xFE, and give the controller time to act.
     * Without that gap the 0xCF9 hard reset below wins the race, which on
     * real boards can look like a power-off + power-on instead of a
     * reboot.  0x02 is the soft reset; 0x06 (SYS_RST|RST_CPU) is the last
     * door for boards with no 8042. */
    for (int i = 0; i < 100000 && (inb(0x64) & 0x02); i++)
        ;
    outb(0x64, 0xFE);
    reset_delay();
    outb(0xCF9, 0x02);
    reset_delay();
    outb(0xCF9, 0x06);
    for (;;) __asm__ volatile("cli; hlt");
}

static long sys_shutdown(int cmd)
{
    kprintf("[sys] shutdown: pid %u requested cmd %d\n", (unsigned)current->pid, cmd);
    sys_sync(); /* FAT32 writes sit in blk_cache; powering off would drop them */
    switch (cmd) {
    case LNXRM_RB_HALT:    machine_halt();    break;
    case LNXRM_RB_REBOOT:  machine_reset();   break;
    case LNXRM_RB_POWER_OFF: machine_power_off(); break;
    default: return LNXRM_EINVAL;
    }
    return LNXRM_EFAIL; /* not reached: success paths do not return */
}
/* reboot(34): by the time this runs the row's gate has already said yes,
 * and the machine is on its way out instead of back here. */
long h_reboot(struct intr_frame *f, u64 a3) { return sys_shutdown(LNXRM_RB_REBOOT); }
/* shutdown(40): gate already passed, just dispatch on the command in rdi. */
long h_shutdown(struct intr_frame *f, u64 a3) { return sys_shutdown((int)f->rdi); }
