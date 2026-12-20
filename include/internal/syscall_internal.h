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

/* Dispatcher-facing entries that live outside kernel/syscall.c.  The table
 * in syscall.c names one handler per row; the handlers for the mm, kill,
 * system-information and reboot families sit in their subsystem files, so
 * their prototypes are shared here (and nowhere else). */
#pragma once
#include <sys/sched.h>

#ifdef __cplusplus
extern "C" {
#endif

long h_brk(struct intr_frame *f, u64 a3);
long h_mmap(struct intr_frame *f, u64 a3);
long h_munmap(struct intr_frame *f, u64 a3);
long h_mprotect(struct intr_frame *f, u64 a3);
long h_kill(struct intr_frame *f, u64 a3);
long h_uname(struct intr_frame *f, u64 a3);
long h_ps(struct intr_frame *f, u64 a3);
long h_gettimeofday(struct intr_frame *f, u64 a3);
long h_reboot(struct intr_frame *f, u64 a3);
long h_shutdown(struct intr_frame *f, u64 a3);


/* ---- handlers defined in the per-family files ---- */
long h_access(struct intr_frame *f, u64 a3);
long h_arch_prctl(struct intr_frame *f, u64 a3);
long h_chdir(struct intr_frame *f, u64 a3);
long h_chmod(struct intr_frame *f, u64 a3);
long h_chown(struct intr_frame *f, u64 a3);
long h_clone(struct intr_frame *f, u64 a3);
long h_close(struct intr_frame *f, u64 a3);
long h_diskinfo(struct intr_frame *f, u64 a3);
long h_dup2(struct intr_frame *f, u64 a3);
long h_execve(struct intr_frame *f, u64 a3);
long h_exit(struct intr_frame *f, u64 a3);
long h_faccessat(struct intr_frame *f, u64 a3);
long h_fchmod(struct intr_frame *f, u64 a3);
long h_fchown(struct intr_frame *f, u64 a3);
long h_fork(struct intr_frame *f, u64 a3);
long h_fstat(struct intr_frame *f, u64 a3);
long h_futex(struct intr_frame *f, u64 a3);
long h_getcwd(struct intr_frame *f, u64 a3);
long h_getdent(struct intr_frame *f, u64 a3);
long h_getegid(struct intr_frame *f, u64 a3);
long h_geteuid(struct intr_frame *f, u64 a3);
long h_getgid(struct intr_frame *f, u64 a3);
long h_getgroups(struct intr_frame *f, u64 a3);
long h_getpid(struct intr_frame *f, u64 a3);
long h_getppid(struct intr_frame *f, u64 a3);
long h_getuid(struct intr_frame *f, u64 a3);
long h_ioctl(struct intr_frame *f, u64 a3);
long h_lchown(struct intr_frame *f, u64 a3);
long h_link(struct intr_frame *f, u64 a3);
long h_lseek(struct intr_frame *f, u64 a3);
long h_lstat(struct intr_frame *f, u64 a3);
long h_mkdir(struct intr_frame *f, u64 a3);
long h_mount(struct intr_frame *f, u64 a3);
long h_nanosleep(struct intr_frame *f, u64 a3);
long h_open(struct intr_frame *f, u64 a3);
long h_openat(struct intr_frame *f, u64 a3);
long h_pipe(struct intr_frame *f, u64 a3);
long h_read(struct intr_frame *f, u64 a3);
long h_readlink(struct intr_frame *f, u64 a3);
long h_rename(struct intr_frame *f, u64 a3);
long h_rmdir(struct intr_frame *f, u64 a3);
long h_setegid(struct intr_frame *f, u64 a3);
long h_seteuid(struct intr_frame *f, u64 a3);
long h_setgid(struct intr_frame *f, u64 a3);
long h_setgroups(struct intr_frame *f, u64 a3);
long h_setregid(struct intr_frame *f, u64 a3);
long h_setresgid(struct intr_frame *f, u64 a3);
long h_setresuid(struct intr_frame *f, u64 a3);
long h_setreuid(struct intr_frame *f, u64 a3);
long h_setuid(struct intr_frame *f, u64 a3);
long h_shm_open(struct intr_frame *f, u64 a3);
long h_shm_unlink(struct intr_frame *f, u64 a3);
long h_sigaction(struct intr_frame *f, u64 a3);
long h_sigprocmask(struct intr_frame *f, u64 a3);
long h_sigreturn(struct intr_frame *f, u64 a3);
long h_stat(struct intr_frame *f, u64 a3);
long h_symlink(struct intr_frame *f, u64 a3);
long h_sync(struct intr_frame *f, u64 a3);
long h_umask(struct intr_frame *f, u64 a3);
long h_umount(struct intr_frame *f, u64 a3);
long h_unlink(struct intr_frame *f, u64 a3);
long h_wait4(struct intr_frame *f, u64 a3);
long h_write(struct intr_frame *f, u64 a3);

/* ---- helpers the family files share with the dispatcher ---- */
long cap_gate(u64 cap, const char *capname, const char *what);
long path_syscall(u64 upath, long (*fn)(const char *));
long path2_syscall(u64 upath, u64 upath2,
                   long (*fn)(const char *, const char *));

#ifdef __cplusplus
}
#endif
