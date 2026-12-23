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
#include <sys/pipe.h>
#include <sys/shm.h>
#include <sys/sched.h>
#include <cpu.h>
#include <console.h>
#include <uapi/lnxrm_abi.h>
#include <internal/syscall_internal.h>

int blk_list_all(void *ubuf, int max);

long h_pipe(struct intr_frame *f, u64 a3) { return sys_pipe((int *)f->rdi); }
long h_diskinfo(struct intr_frame *f, u64 a3)
{
    return blk_list_all((void *)f->rdi, (int)f->rsi);
}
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

long h_shm_open(struct intr_frame *f, u64 a3)
{
    char name[128];
    if (copy_user_str(name, f->rdi, sizeof(name)) != 0) return LNXRM_EFAULT;
    return sys_shm_open(name, (int)f->rsi, a3);
}
long h_shm_unlink(struct intr_frame *f, u64 a3) { return path_syscall(f->rdi, sys_shm_unlink); }

long h_arch_prctl(struct intr_frame *f, u64 a3)
{
    int code = (int)f->rdi;
    u64 addr = f->rsi;
    u64 val;

    switch (code) {
    case LNXRM_ARCH_SET_FS:
        if (addr >= USER_MAX_VMA) return LNXRM_EACCES;
        current->user_fs = addr;
        wrmsr(MSR_IA32_FS_BASE, addr);
        return 0;
    case LNXRM_ARCH_SET_GS:
        if (addr >= USER_MAX_VMA) return LNXRM_EACCES;
        current->user_gs = addr;
        wrmsr(MSR_IA32_KERNEL_GS_BASE, addr);
        return 0;
    case LNXRM_ARCH_GET_FS:
        if (addr >= USER_MAX_VMA) return LNXRM_EACCES;
        val = rdmsr(MSR_IA32_FS_BASE);
        return copy_to_user((void *)addr, &val, sizeof(val)) < 0 ? LNXRM_EFAULT : 0;
    case LNXRM_ARCH_GET_GS:
        if (addr >= USER_MAX_VMA) return LNXRM_EACCES;
        val = current->user_gs;
        return copy_to_user((void *)addr, &val, sizeof(val)) < 0 ? LNXRM_EFAULT : 0;
    default:
        return LNXRM_EINVAL;
    }
}
