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

#pragma once
#include <types.h>

enum cred_kind {
    CRED_USER = LNXRM_CRED_USER,
    CRED_ROOT = LNXRM_CRED_ROOT,
    CRED_KXLD = LNXRM_CRED_KXLD,
};

#define CRED_UID_PRIV 0u
#define CRED_UID_USER 1000u

#define CRED_NGROUPS 8

#define CRED_MAY_EXEC  1u
#define CRED_MAY_WRITE 2u
#define CRED_MAY_READ  4u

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

bool cred_root(const struct cred *c);

bool cred_in_group(const struct cred *c, u32 gid);

bool cred_same_uid(const struct cred *a, const struct cred *b);

/* chmod: root or the file's owner.  chown: 0 or -EACCES. */
bool cred_may_chmod(const struct cred *c, u32 owner);
long cred_chown_check(const struct cred *c, u32 owner, u32 uid, u32 gid);

bool cred_perm(const struct cred *c, u32 uid, u32 gid, u32 mode, int want);

/* ---- uid/gid transitions (kernel/cred.c) */
long cred_setuid(struct cred *c, u32 uid);
long cred_setgid(struct cred *c, u32 gid);
long cred_seteuid(struct cred *c, u32 uid);
long cred_setegid(struct cred *c, u32 gid);
long cred_setreuid(struct cred *c, u32 r, u32 e);
long cred_setregid(struct cred *c, u32 r, u32 e);
long cred_setresuid(struct cred *c, u32 r, u32 e, u32 s);
long cred_setresgid(struct cred *c, u32 r, u32 e, u32 s);

struct vfs_attr;
void cred_exec(struct cred *c, const struct vfs_attr *img);

#define CRED_USER_MEM_QUOTA_PAGES ((64ULL << 20) / PAGE_SIZE)

u64 cred_mem_quota(const struct cred *c);
