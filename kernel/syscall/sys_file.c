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
#include <sys/sched.h>
#include <sys/cred.h>
#include <mm/swapfile.h> /* sys_swapon/sys_swapoff */
#include <console.h>
#include <uapi/lnxrm_abi.h>
#include <internal/syscall_internal.h>

long h_chmod(struct intr_frame *f, u64 a3)
{
    char path[128];
    if (copy_user_str(path, f->rdi, sizeof(path)) != 0) return LNXRM_EFAULT;
    (void)a3;
    return sys_chmod(path, (u32)f->rsi);
}

long h_fchmod(struct intr_frame *f, u64 a3)
{
    (void)a3;
    return sys_fchmod((int)f->rdi, (u32)f->rsi);
}

long h_chown(struct intr_frame *f, u64 a3)
{
    char path[128];
    if (copy_user_str(path, f->rdi, sizeof(path)) != 0) return LNXRM_EFAULT;
    return sys_chown(path, (u32)f->rsi, (u32)a3);
}

long h_lchown(struct intr_frame *f, u64 a3)
{
    char path[128];
    if (copy_user_str(path, f->rdi, sizeof(path)) != 0) return LNXRM_EFAULT;
    return sys_lchown(path, (u32)f->rsi, (u32)a3);
}

long h_fchown(struct intr_frame *f, u64 a3)
{
    return sys_fchown((int)f->rdi, (u32)f->rsi, (u32)a3);
}

long h_access(struct intr_frame *f, u64 a3)
{
    char path[128];
    if (copy_user_str(path, f->rdi, sizeof(path)) != 0) return LNXRM_EFAULT;
    (void)a3;
    return sys_access(path, (int)f->rsi);
}

long h_faccessat(struct intr_frame *f, u64 a3)
{
    char path[128];
    if (copy_user_str(path, f->rsi, sizeof(path)) != 0) return LNXRM_EFAULT;
    if ((int)f->rdi != LNXRM_AT_FDCWD) return LNXRM_ENOSYS;
    if (f->r10 & ~(u64)LNXRM_AT_SYMLINK_NOFOLLOW) return LNXRM_EINVAL;
    if (f->r10 & LNXRM_AT_SYMLINK_NOFOLLOW) return LNXRM_EINVAL;
    return sys_access(path, (int)a3);
}

long h_fstat(struct intr_frame *f, u64 a3)
{
    (void)a3;
    return sys_fstat((int)f->rdi, (struct lnxrm_stat *)f->rsi);
}

long h_openat(struct intr_frame *f, u64 a3)
{
    char path[128];
    if (copy_user_str(path, f->rsi, sizeof(path)) != 0) return LNXRM_EFAULT;
    return sys_openat((int)f->rdi, path, (int)a3, (u32)f->r10);
}


/* ---- stat(31): one file's metadata, no descriptor involved */
static long stat_common(const char *path, struct lnxrm_stat *buf, bool follow)
{
    struct vfs_attr a;
    struct lnxrm_stat st;

    if (!path || !buf) return LNXRM_EFAULT;
    long err = follow ? vfs_stat_path(path, &a) : vfs_stat_path_nofollow(path, &a);
    if (err < 0) return err;

    memset(&st, 0, sizeof(st));
    st.st_dev = a.dev;
    st.st_ino = a.ino;
    st.st_size = a.size;
    st.st_blksize = 512;                    /* one sector, what the fs reads */
    st.st_blocks = (a.size + 511) / 512;    /* rounded up, like every df */
    st.st_nlink = a.nlink;                  /* ext2: real count; FAT32: 1 */
    st.st_uid = a.uid;                      /* owner: ext2 stores it, FAT32
                                             * and /dev synthesise 0 */
    st.st_gid = a.gid;
    if (a.mode) {
        st.st_mode = a.mode;
    } else {
        switch (a.type) {
        case V_DIR:
            st.st_mode = LNXRM_S_IFDIR | (a.ro ? 0555 : 0755);
            break;
        case V_CHR:
            st.st_mode = LNXRM_S_IFCHR | 0666;
            break;
        case V_LNK:
            st.st_mode = LNXRM_S_IFLNK | 0777;
            break;
        case V_REG:
            st.st_mode = LNXRM_S_IFREG | (a.ro ? 0444 : 0644);
            break;
        }
    }
    if (copy_to_user(buf, &st, sizeof(st)) < 0) return LNXRM_EFAULT;
    return 0;
}

long sys_stat(const char *path, struct lnxrm_stat *buf)
{ return stat_common(path, buf, true); }

long sys_lstat(const char *path, struct lnxrm_stat *buf)
{ return stat_common(path, buf, false); }

long path_syscall(u64 upath, long (*fn)(const char *))
{
    char path[128];
    if (copy_user_str(path, upath, sizeof(path)) != 0) return LNXRM_EFAULT;
    return fn(path);
}

long path2_syscall(u64 upath, u64 upath2, long (*fn)(const char *, const char *))
{
    char path[128], path2[128];
    if (copy_user_str(path, upath, sizeof(path)) != 0) return LNXRM_EFAULT;
    if (copy_user_str(path2, upath2, sizeof(path2)) != 0) return LNXRM_EFAULT;
    return fn(path, path2);
}

/* ---- argument marshalling: trap-frame fields -> C types ---- */
long h_read(struct intr_frame *f, u64 a3)
{
    return sys_read((int)f->rdi, (void *)f->rsi, a3);
}
long h_write(struct intr_frame *f, u64 a3)
{
    return sys_write((int)f->rdi, (const void *)f->rsi, a3);
}
long h_ioctl(struct intr_frame *f, u64 a3)
{
    return sys_ioctl((int)f->rdi, f->rsi, a3);
}
long h_open(struct intr_frame *f, u64 a3)
{
    char path[128];
    return copy_user_str(path, f->rdi, sizeof(path)) == 0 ? sys_open(path, (int)f->rsi)
                                                          : LNXRM_EFAULT;
}
long h_close(struct intr_frame *f, u64 a3) { return sys_close((int)f->rdi); }
long h_lseek(struct intr_frame *f, u64 a3)
{
    return sys_lseek((int)f->rdi, (long)f->rsi, (int)a3);
}
long h_getdent(struct intr_frame *f, u64 a3)
{
    return sys_getdent((int)f->rdi, (void *)f->rsi, a3);
}
long h_dup2(struct intr_frame *f, u64 a3) { return sys_dup2((int)f->rdi, (int)f->rsi); }
long h_mkdir(struct intr_frame *f, u64 a3) { return path_syscall(f->rdi, sys_mkdir); }
long h_unlink(struct intr_frame *f, u64 a3) { return path_syscall(f->rdi, sys_unlink); }
long h_swapon(struct intr_frame *f, u64 a3) { return path_syscall(f->rdi, sys_swapon); }
long h_swapoff(struct intr_frame *f, u64 a3) { return sys_swapoff(); }
long h_rmdir(struct intr_frame *f, u64 a3) { return path_syscall(f->rdi, sys_rmdir); }
long h_rename(struct intr_frame *f, u64 a3)
{
    return path2_syscall(f->rdi, f->rsi, sys_rename);
}
long h_stat(struct intr_frame *f, u64 a3)
{
    char path[128];
    if (copy_user_str(path, f->rdi, sizeof(path)) != 0) return LNXRM_EFAULT;
    return sys_stat(path, (struct lnxrm_stat *)f->rsi);
}
long h_symlink(struct intr_frame *f, u64 a3)
{
    char target[128], path[128];
    if (copy_user_str(target, f->rdi, sizeof(target)) != 0) return LNXRM_EFAULT;
    if (copy_user_str(path, f->rsi, sizeof(path)) != 0) return LNXRM_EFAULT;
    return sys_symlink(target, path);
}
long h_link(struct intr_frame *f, u64 a3)
{
    return path2_syscall(f->rdi, f->rsi, sys_link);
}
long h_readlink(struct intr_frame *f, u64 a3)
{
    char path[128];
    if (copy_user_str(path, f->rdi, sizeof(path)) != 0) return LNXRM_EFAULT;
    return sys_readlink(path, (char *)f->rsi, (size_t)a3);
}
long h_lstat(struct intr_frame *f, u64 a3)
{
    char path[128];
    if (copy_user_str(path, f->rdi, sizeof(path)) != 0) return LNXRM_EFAULT;
    return sys_lstat(path, (struct lnxrm_stat *)f->rsi);
}
long h_sync(struct intr_frame *f, u64 a3) { return sys_sync(); }


long h_chdir(struct intr_frame *f, u64 a3) { return path_syscall(f->rdi, sys_chdir); }
long h_getcwd(struct intr_frame *f, u64 a3)
{
    return sys_getcwd((char *)f->rdi, (size_t)f->rsi);
}
