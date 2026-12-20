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

/* Credential handlers (50..63) and the capability-gate receipt.  Split out
 * of syscall.c. */
#include <sys/sched.h>
#include <sys/cred.h>
#include <console.h>
#include <uapi/lnxrm_abi.h>
#include <internal/syscall_internal.h>

/* ---- capability gates ----
 * One receipt per refusal, in the shape sys_kill already prints: which
 * call said no, who asked, which capability was missing.  Silence here
 * would make "ps printed nothing" indistinguishable from "ps is broken". */
long cap_gate(u64 cap, const char *capname, const char *what)
{
    if (cred_capable(&current->cred, cap)) return 0;
    kprintf("[cap] denied %s: pid %u (uid %u) lacks %s\n", what,
            (unsigned)current->pid, (unsigned)current->cred.uid, capname);
    return LNXRM_EACCES;
}

/* ---- setuid(uid): the drop that makes the gates above testable ----
 * Every task starts life root (kernel_spawn, then fork inheritance), so
 * without a way down there would be no process on the system any of
 * these gates could refuse.  cred_setuid() decides what the call means;
 * the kernel side only reports a refusal. */
static long sys_setuid(u32 uid)
{
    long err = cred_setuid(&current->cred, uid);
    if (err) {
        kprintf("[cap] denied setuid: pid %u (uid %u) -> uid %u\n",
                (unsigned)current->pid, (unsigned)current->cred.uid, (unsigned)uid);
        return err;
    }
    return 0;
}

/* ---- identity read-back and the POSIX credential transitions ----
 *
 * Thin doors: every rule lives in cred_* (kernel/cred.c), so the syscall
 * layer only moves registers and reports the answer. */
long h_getuid(struct intr_frame *f, u64 a3) { return (long)current->cred.ruid; }
long h_geteuid(struct intr_frame *f, u64 a3) { return (long)current->cred.uid; }
long h_getgid(struct intr_frame *f, u64 a3) { return (long)current->cred.rgid; }
long h_getegid(struct intr_frame *f, u64 a3) { return (long)current->cred.gid; }

long h_setgid(struct intr_frame *f, u64 a3)
{ (void)a3; return cred_setgid(&current->cred, (u32)f->rdi); }
long h_seteuid(struct intr_frame *f, u64 a3)
{ (void)a3; return cred_seteuid(&current->cred, (u32)f->rdi); }
long h_setegid(struct intr_frame *f, u64 a3)
{ (void)a3; return cred_setegid(&current->cred, (u32)f->rdi); }
long h_setreuid(struct intr_frame *f, u64 a3)
{ return cred_setreuid(&current->cred, (u32)f->rdi, (u32)a3); }
long h_setregid(struct intr_frame *f, u64 a3)
{ return cred_setregid(&current->cred, (u32)f->rdi, (u32)a3); }
long h_setresuid(struct intr_frame *f, u64 a3)
{ return cred_setresuid(&current->cred, (u32)f->rdi, (u32)f->rsi, (u32)a3); }
long h_setresgid(struct intr_frame *f, u64 a3)
{ return cred_setresgid(&current->cred, (u32)f->rdi, (u32)f->rsi, (u32)a3); }

/* getgroups(61): size 0 asks for the count; a buffer too small is EINVAL
 * (never a truncated list, which would silently drop a group). */
long h_getgroups(struct intr_frame *f, u64 a3)
{
    int size = (int)f->rdi;
    (void)a3;
    if (size < 0) return LNXRM_EINVAL;
    struct cred *c = &current->cred;
    if (size == 0) return (long)c->ngroups;
    if (size < (int)c->ngroups) return LNXRM_EINVAL;
    if (c->ngroups &&
        copy_to_user((void *)f->rsi, c->groups,
                     (u64)c->ngroups * sizeof(u32)) < 0)
        return LNXRM_EFAULT;
    return (long)c->ngroups;
}

/* setgroups(62): root only, bounded by CRED_NGROUPS.  The list is copied
 * to a local first, so a bad pointer leaves the credential untouched. */
long h_setgroups(struct intr_frame *f, u64 a3)
{
    int size = (int)f->rdi;
    u32 list[CRED_NGROUPS];
    (void)a3;
    if (!cred_root(&current->cred)) return LNXRM_EACCES;
    if (size < 0 || size > CRED_NGROUPS) return LNXRM_EINVAL;
    if (size && copy_from_user(list, (const void *)f->rsi,
                               (u64)size * sizeof(u32)) < 0)
        return LNXRM_EFAULT;
    if (size) memcpy(current->cred.groups, list, (size_t)size * sizeof(u32));
    current->cred.ngroups = (u16)size;
    return 0;
}

/* umask(63): set and return the previous mask.  Only the nine permission
 * bits are meaningful; the rest is masked off. */
long h_umask(struct intr_frame *f, u64 a3)
{
    u32 old = current->cred.umask;
    (void)a3;
    current->cred.umask = (u32)f->rdi & 0777u;
    return (long)old;
}

long h_setuid(struct intr_frame *f, u64 a3) { return sys_setuid((u32)f->rdi); }
