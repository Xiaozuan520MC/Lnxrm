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

/* Process, clone/futex and signal handlers.  Split out of syscall.c. */
#include <sys/sched.h>
#include <console.h>
#include <uapi/lnxrm_abi.h>
#include <internal/syscall_internal.h>

/* futex: uaddr, op, val, timeout, uaddr2, val3.  All six arguments matter:
 * REQUEUE carries its second count in the `timeout` slot (r10) and its
 * target word in r8, exactly as Linux's six-argument futex does. */
long h_futex(struct intr_frame *f, u64 a3)
{
    (void)a3;
    return sys_futex(f->rdi, f->rsi, f->rdx, f->r10, f->r8, f->r9);
}

/* clone: flags, stack, ptid, ctid, tls -- five arguments.  a3 is rdx (the
 * dispatcher's third-argument slot), so ctid and tls are read from r10 and
 * r8 directly; using a3 for the fourth would pass ptid twice. */
long h_clone(struct intr_frame *f, u64 a3)
{
    (void)a3;
    return sys_clone(f->rdi, f->rsi, f->rdx, f->r10, f->r8);
}
long h_nanosleep(struct intr_frame *f, u64 a3)
{
    return sys_nanosleep(f->rdi, (struct lnxrm_timespec *)a3);
}
long h_getpid(struct intr_frame *f, u64 a3) { return current->pid; }
long h_fork(struct intr_frame *f, u64 a3) { return sys_fork(); }
long h_execve(struct intr_frame *f, u64 a3)
{
    return sys_execve((const char *)f->rdi, (char *const *)f->rsi, (char *const *)a3);
}
/* sys_exit is noreturn, so this row never comes back -- wait4 is its own
 * row rather than a fall-through target. */
long h_exit(struct intr_frame *f, u64 a3) { sys_exit((int)f->rdi); }
long h_wait4(struct intr_frame *f, u64 a3)
{
    return sys_waitpid((int)f->rdi, (int *)f->rsi, (int)a3);
}
long h_sigaction(struct intr_frame *f, u64 a3)
{
    return sys_sigaction((int)f->rdi, (const struct lnxrm_sigaction *)f->rsi,
                         (struct lnxrm_sigaction *)a3);
}
long h_sigprocmask(struct intr_frame *f, u64 a3)
{
    return sys_sigprocmask((int)f->rdi, (const u64 *)f->rsi, (u64 *)a3);
}
/* the stored pid half of the link; 0 when there is no parent
 * (init, or an orphan whose parent was reaped before reparenting). */
long h_getppid(struct intr_frame *f, u64 a3) { return (int32_t)current->parent_pid; }
long h_sigreturn(struct intr_frame *f, u64 a3) { return sys_sigreturn(); }
