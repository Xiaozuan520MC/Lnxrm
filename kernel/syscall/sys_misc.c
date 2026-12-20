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

/* Pipe/shm/diskinfo/arch_prctl and mount/umount handlers.  Split out of
 * syscall.c. */
#include <sys/vfs.h>
#include <sys/pipe.h>
#include <sys/shm.h>
#include <sys/sched.h>
#include <cpu.h>
#include <console.h>
#include <uapi/lnxrm_abi.h>
#include <internal/syscall_internal.h>

int blk_list_all(void *ubuf, int max);

/* pipe is the one call whose single argument is a pointer to TWO slots the
 * kernel fills, so it reads rdi and never touches a3 -- the register
 * contract every other row already has. */
long h_pipe(struct intr_frame *f, u64 a3) { return sys_pipe((int *)f->rdi); }
long h_diskinfo(struct intr_frame *f, u64 a3)
{
    /* Listing the block devices is all this call does; the table row owns
     * the CAP_SYS_ADMIN gate. */
    return blk_list_all((void *)f->rdi, (int)f->rsi);
}
/* mount(41)/umount(42): both names arrive as USER addresses.  mount is
 * (device, dir) in rdi/rsi; umount is (dir) in rdi.  The table row owns the
 * CAP_SYS_ADMIN gate.  "/" is the boot root: vfs_mount_dev() refuses to
 * replace it, and the check here keeps umount from detaching it. */
long h_mount(struct intr_frame *f, u64 a3)
{
    char dev[32];
    char dir[128];
    if (copy_user_str(dev, f->rdi, sizeof(dev)) != 0) return LNXRM_EFAULT;
    if (copy_user_str(dir, f->rsi, sizeof(dir)) != 0) return LNXRM_EFAULT;
    return vfs_mount_dev(dev, dir);
}
long h_umount(struct intr_frame *f, u64 a3)
{
    char dir[128];
    if (copy_user_str(dir, f->rdi, sizeof(dir)) != 0) return LNXRM_EFAULT;
    if (strcmp(dir, "/") == 0) return LNXRM_EINVAL;
    return vfs_umount(dir);
}

/* shm_open(37) / shm_unlink(38): the name arrives as a USER address, so it
 * is copied out here exactly as open(2)/unlink(2) copy theirs -- copy_user_str
 * answers EFAULT for a pointer ring 3 could not have named, and truncates a
 * too-long one rather than failing it, which sys_shm_open's own bound then
 * answers ENAMETOOLONG for (31 usable bytes is far inside its 128).  shm_unlink
 * is one argument and a plain path function, so it reuses path_syscall. */
long h_shm_open(struct intr_frame *f, u64 a3)
{
    char name[128];
    if (copy_user_str(name, f->rdi, sizeof(name)) != 0) return LNXRM_EFAULT;
    return sys_shm_open(name, (int)f->rsi, a3);
}
long h_shm_unlink(struct intr_frame *f, u64 a3) { return path_syscall(f->rdi, sys_shm_unlink); }

/* arch_prctl(39) -- the TLS door.  The syscall register layout puts
 * `code` in rdi and `addr` in rsi, so this row reads the frame directly and
 * takes no third argument.
 *
 * One comparison gates every case, and it does both jobs at once:
 *   USER_MAX_VMA is the top of ring 3, so `addr >= it` covers kernel
 *   addresses and non-canonical ones together (the window's top sits well
 *   under 0x0000800000000000, so everything below it is canonical already).
 *   Accepting anything else would let a program aim its OWN segment base at
 *   kernel memory and read it from ring 3 -- and SMAP is no help there:
 *   SMAP governs explicit data accesses to user pages, not what a ring-3
 *   segment-relative load resolves to.  This check is the thing standing
 *   between arch_prctl and a read-anywhere primitive.
 *
 * The two halves are not symmetric, which is the whole reason for the
 * comment on ARCH_SET_GS/ARCH_GET_GS below. */
long h_arch_prctl(struct intr_frame *f, u64 a3)
{
    int code = (int)f->rdi;
    u64 addr = f->rsi;
    u64 val;

    switch (code) {
    case LNXRM_ARCH_SET_FS:
        if (addr >= USER_MAX_VMA) return LNXRM_EACCES;
        /* Ring 0 never dereferences FS in this kernel, so IA32_FS_BASE IS
         * the thread pointer whether we are in ring 0 or ring 3 -- there is
         * no shadow to route around and the write can go straight down. */
        current->user_fs = addr;
        wrmsr(MSR_IA32_FS_BASE, addr);
        return 0;
    case LNXRM_ARCH_SET_GS:
        if (addr >= USER_MAX_VMA) return LNXRM_EACCES;
        /* NOT IA32_GS_BASE.  Ring 0 is executing right now, and in ring 0
         * that cell is this CPU's per-CPU block: writing it would feed every
         * [gs:...] below -- including entry_SYSCALL_64's own stack switch on
         * the next call -- and the next SWAPGS would hand ring 3 the kernel
         * address instead of this one.  IA32_KERNEL_GS_BASE is the cell
         * SWAPGS exchanges FROM, i.e. where a ring-3 GS value is supposed to
         * live; struct task::user_gs is the same fact in a form switch_to()
         * can carry to whichever CPU this task runs on next. */
        current->user_gs = addr;
        wrmsr(MSR_IA32_KERNEL_GS_BASE, addr);
        return 0;
    case LNXRM_ARCH_GET_FS:
        if (addr >= USER_MAX_VMA) return LNXRM_EACCES;
        /* Read the MSR, not the field: for FS they are the same cell, so
         * this answers from the hardware state a ring-3 %fs: load would
         * actually resolve against. */
        val = rdmsr(MSR_IA32_FS_BASE);
        return copy_to_user((void *)addr, &val, sizeof(val)) < 0 ? LNXRM_EFAULT : 0;
    case LNXRM_ARCH_GET_GS:
        if (addr >= USER_MAX_VMA) return LNXRM_EACCES;
        /* The mirror of ARCH_SET_GS: reading IA32_GS_BASE here would return
         * this CPU's per-CPU block straight into user memory -- the one leak
         * the swapgs discipline exists to prevent.  current->user_gs is the
         * user's value by construction (switch_to() and ARCH_SET_GS are its
         * only writers). */
        val = current->user_gs;
        return copy_to_user((void *)addr, &val, sizeof(val)) < 0 ? LNXRM_EFAULT : 0;
    default:
        /* An unknown code is answered as an unknown code, before any address
         * is looked at: which of the two checks fires is part of what a
         * caller can distinguish, so it must not depend on rsi. */
        return LNXRM_EINVAL;
    }
}
