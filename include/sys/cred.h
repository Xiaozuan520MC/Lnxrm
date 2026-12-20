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

/* process privilege tiers. Every task carries a struct cred:
 *
 *   CRED_USER  a plain process; no privileges of its own
 *   CRED_ROOT  administrative user (init starts here, fork inherits it);
 *              can do anything a user can, but still cannot damage kxld
 *              state or the kxld system files the kernel needs to boot
 *   CRED_KXLD  the highest tier: protects the kernel and those system
 *              files from everyone below, root included.  Nothing can
 *              climb into it, and a kxld task never enters the syscall
 *              path (syscall_entry BUG_ONs on that).
 *
 * Ordering is by power: USER < ROOT < KXLD, so `kind >= CRED_ROOT`
 * reads as "at least root".  The values are the ABI's (ps prints them
 * straight through), so kernel and user space cannot drift apart.
 *
 * `kind` is DERIVED from the effective uid: euid 0 means CRED_ROOT, any
 * other euid means CRED_USER.  A task cannot hold a capability its euid
 * does not justify, which is what keeps the two pieces of state (tier and
 * uid) from disagreeing after a setuid().
 *
 * The rest of the struct is the POSIX credential triple:
 *   uid/ruid/suid  effective, real and saved user id
 *   gid/rgid/sgid  effective, real and saved group id
 *   groups         supplementary groups (at most CRED_NGROUPS)
 *   umask          creation mask applied to a new file/directory mode
 * `uid` (not a separate euid field) is the effective id everywhere the
 * kernel asks "who is this": ps reports it, the kill gate compares it,
 * and the VFS permission check runs as it. */
#pragma once
#include <types.h>

enum cred_kind {
    CRED_USER = LNXRM_CRED_USER,
    CRED_ROOT = LNXRM_CRED_ROOT,
    CRED_KXLD = LNXRM_CRED_KXLD,
};

/* uid 0 = privileged (root and kxld alike); a plain user is 1000. */
#define CRED_UID_PRIV 0u
#define CRED_UID_USER 1000u

/* Supplementary groups a task can carry.  A fixed array, not a list: the
 * permission check runs on every open and must not allocate. */
#define CRED_NGROUPS 8

/* Permission bits, matching the low three bits of an inode mode -- the
 * same values access(2) and a file mode spell. */
#define CRED_MAY_EXEC  1u
#define CRED_MAY_WRITE 2u
#define CRED_MAY_READ  4u

/* Capability bits, checked as a mask against one CAP_*.
 * root and kxld own every capability by construction (`kind >=
 * CRED_ROOT` -- the enum ascends with power, so this really is "at
 * least root"); a plain user holds only the bits in cred->caps, and
 * dropping a root task to the user tier (sys_setuid) clears them all. */
#define CAP_KILL       (1ULL << 0) /* signal tasks outside one's own uid */
#define CAP_SYS_ADMIN  (1ULL << 1) /* ps / diskinfo: enumerate tasks, disks */
#define CAP_FB         (1ULL << 2) /* draw on the framebuffer */

struct cred {
    enum cred_kind kind;
    u32 uid;  /* effective uid (euid); 0 = privileged */
    u32 ruid; /* real uid */
    u32 suid; /* saved uid */
    u32 gid;  /* effective gid */
    u32 rgid; /* real gid */
    u32 sgid; /* saved gid */
    u32 umask;
    u16 ngroups;
    u32 groups[CRED_NGROUPS];
    u64 caps; /* CAP_* mask; 0 for a default user */
};

/* Does `c` hold the capability mask `cap`? */
bool cred_capable(const struct cred *c, u64 cap);

/* uid 0 (root and kxld alike). */
bool cred_root(const struct cred *c);

/* Is `gid` the effective group or a supplementary group? */
bool cred_in_group(const struct cred *c, u32 gid);

/* Both credentials name the same effective uid (kill's same-uid rule). */
bool cred_same_uid(const struct cred *a, const struct cred *b);

/* chmod: root or the file's owner.  chown: 0 or -EACCES. */
bool cred_may_chmod(const struct cred *c, u32 owner);
long cred_chown_check(const struct cred *c, u32 owner, u32 uid, u32 gid);

/* Traditional Unix permission check: may `c` do `want` (a CRED_MAY_*
 * mask) on an inode owned by (uid, gid) with full mode `mode`?
 *
 * The owner class is tried first, then the group class (effective gid or
 * a supplementary group), then other -- never the union, so a file owned
 * by the caller but not group-readable does not become readable through
 * a shared group.  Root bypasses the class check for read and write;
 * execute still requires at least one x bit (on a regular file) because
 * "root may run anything" would make the bit meaningless, while a
 * directory needs no x bit for root (root already traverses it).
 *
 * `mode` carries the type bits (LNXRM_S_IFDIR / _IFREG / ...) so the
 * execute rule can tell the two apart. */
bool cred_perm(const struct cred *c, u32 uid, u32 gid, u32 mode, int want);

/* ---- uid/gid transitions (kernel/cred.c) ----
 *
 * These answer 0 or a negative LNXRM error and only ever modify the
 * struct on success.  `cred_setuid` is both real and effective uid --
 * this kernel's historical one-argument call -- while the setres* pair
 * takes the full POSIX triple with (u32)-1 meaning "leave as is".
 * Every successful transition re-derives `kind` from the new euid. */
long cred_setuid(struct cred *c, u32 uid);
long cred_setgid(struct cred *c, u32 gid);
long cred_seteuid(struct cred *c, u32 uid);
long cred_setegid(struct cred *c, u32 gid);
long cred_setreuid(struct cred *c, u32 r, u32 e);
long cred_setregid(struct cred *c, u32 r, u32 e);
long cred_setresuid(struct cred *c, u32 r, u32 e, u32 s);
long cred_setresgid(struct cred *c, u32 r, u32 e, u32 s);

/* Apply the set-user/group-ID bits of a newly exec'd image: euid/gid
 * move to the file's owner when the mode carries S_ISUID/S_ISGID, and
 * the saved ids follow.  A no-op for a kxld task. */
struct vfs_attr;
void cred_exec(struct cred *c, const struct vfs_attr *img);

/* how many user pages may `c` have mapped at once? 0 = no ceiling.
 *
 * The tier answers, not a number stored beside it: sys_setuid() changes
 * `kind` in place, so a per-task copy of the quota could be made to
 * disagree with the tier it was derived from -- two pieces of bookkeeping
 * for one fact is exactly what made the block cache's victim choice wrong
 *. root and kxld already hold every capability, so a ceiling they
 * could lift would only add a second thing to keep straight.
 *
 * The ceiling exists because this kernel has no reclaim and no OOM
 * killer: a process that maps until the buddy runs dry leaves every later
 * allocation -- page tables, task stacks, file buffers -- failing forever.
 * 64 MiB is a quarter of the machine and an absurd amount for the
 * programs that live here; root is exempt because it is the tier that
 * could fix the problem it caused (and the tier tests run as). */
#define CRED_USER_MEM_QUOTA_PAGES ((64ULL << 20) / PAGE_SIZE)

u64 cred_mem_quota(const struct cred *c);
