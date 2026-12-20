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

/* Credential state, the DAC rule and the set-id transitions. */
#include <sys/cred.h>
#include <sys/vfs.h>
#include <sys/protect.h>
#include <sys/sched.h>
#include <sys/spinlock.h>

/* Serialises every credential mutation and every decision read.  A set-id
 * call rewrites the whole thread group, so a sibling must never observe a
 * half-copied cred. */
static spinlock_t cred_lock = SPINLOCK_INIT;

static bool root_raw(const struct cred *c)
{ return c && c->uid == CRED_UID_PRIV; }

static bool in_group_raw(const struct cred *c, u32 gid)
{
    if (!c) return false;
    if (c->gid == gid) return true;
    for (u16 i = 0; i < c->ngroups && i < CRED_NGROUPS; i++)
        if (c->groups[i] == gid) return true;
    return false;
}

bool cred_capable(const struct cred *c, u64 cap)
{
    if (!c) return false;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    bool r = c->kind >= CRED_ROOT || (c->caps & cap) != 0;
    spin_unlock_irqrestore(&cred_lock, fl);
    return r;
}

bool cred_root(const struct cred *c)
{
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    bool r = root_raw(c);
    spin_unlock_irqrestore(&cred_lock, fl);
    return r;
}

bool cred_in_group(const struct cred *c, u32 gid)
{
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    bool r = in_group_raw(c, gid);
    spin_unlock_irqrestore(&cred_lock, fl);
    return r;
}

bool cred_same_uid(const struct cred *a, const struct cred *b)
{
    if (!a || !b) return false;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    bool r = a->uid == b->uid;
    spin_unlock_irqrestore(&cred_lock, fl);
    return r;
}

bool cred_may_chmod(const struct cred *c, u32 owner)
{
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    bool r = root_raw(c) || (c && c->uid == owner);
    spin_unlock_irqrestore(&cred_lock, fl);
    return r;
}

long cred_chown_check(const struct cred *c, u32 owner, u32 uid, u32 gid)
{
    if (!c) return LNXRM_EACCES;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    long rc = 0;
    if (!root_raw(c)) {
        if (c->uid != owner)
            rc = LNXRM_EACCES;
        else if (uid != (u32)-1 && uid != owner)
            rc = LNXRM_EACCES;
        else if (gid != (u32)-1 && !in_group_raw(c, gid))
            rc = LNXRM_EACCES;
    }
    spin_unlock_irqrestore(&cred_lock, fl);
    return rc;
}

u64 cred_mem_quota(const struct cred *c)
{
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    bool unlimited = c && c->kind >= CRED_ROOT;
    spin_unlock_irqrestore(&cred_lock, fl);
    return unlimited ? 0 : CRED_USER_MEM_QUOTA_PAGES;
}

bool cred_perm(const struct cred *c, u32 uid, u32 gid, u32 mode, int want)
{
    if (!c) return false;
    if (!want) return true;
    if ((u32)want & ~(CRED_MAY_READ | CRED_MAY_WRITE | CRED_MAY_EXEC))
        return false;

    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    bool ok;
    if (root_raw(c)) {
        ok = !(((u32)want & CRED_MAY_EXEC) &&
               (mode & LNXRM_S_IFMT) != LNXRM_S_IFDIR && !(mode & 0111));
    } else {
        int have;
        if (c->uid == uid) have = (int)((mode >> 6) & 7);
        else if (in_group_raw(c, gid)) have = (int)((mode >> 3) & 7);
        else have = (int)(mode & 7);
        ok = (have & want) == want;
    }
    spin_unlock_irqrestore(&cred_lock, fl);
    return ok;
}

bool kxld_protect_kill(const struct task *tgt)
{
    if (!tgt) return true;
    if (tgt->pid == 1) return true;
    if (tgt->cred.kind == CRED_KXLD) return true;
    return false;
}

long cap_check(const struct cred *c, u64 cap)
{
    return cred_capable(c, cap) ? 0 : LNXRM_EACCES;
}

static void cred_apply_uid(struct cred *c)
{
    c->kind = (c->uid == CRED_UID_PRIV) ? CRED_ROOT : CRED_USER;
    c->caps = 0;
}

/* POSIX credentials belong to the process, so the change reaches every
 * thread of the group (cred_lock keeps a reader from seeing half of it). */
static void cred_commit(struct cred *c)
{
    if (!current || c != &current->cred) return;
    int i = 0;
    for (struct task *t = task_iter(&i); t; t = task_iter(&i)) {
        if (t == current || t->cred.kind == CRED_KXLD) continue;
        if (t->tgid != current->tgid) continue;
        t->cred = *c;
    }
}

long cred_setuid(struct cred *c, u32 uid)
{
    if (!c || c->kind == CRED_KXLD) return LNXRM_EACCES;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    long rc = 0;
    if (c->uid == CRED_UID_PRIV) {
        c->ruid = c->uid = c->suid = uid;
    } else if (uid == c->ruid || uid == c->suid) {
        c->uid = uid;
    } else if (uid != c->uid) {
        rc = LNXRM_EACCES;
    }
    if (!rc) {
        cred_apply_uid(c);
        cred_commit(c);
    }
    spin_unlock_irqrestore(&cred_lock, fl);
    return rc;
}

long cred_seteuid(struct cred *c, u32 uid)
{
    if (!c || c->kind == CRED_KXLD) return LNXRM_EACCES;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    long rc = 0;
    if (c->uid != CRED_UID_PRIV && uid != c->ruid && uid != c->suid &&
        uid != c->uid)
        rc = LNXRM_EACCES;
    else {
        c->uid = uid;
        cred_apply_uid(c);
        cred_commit(c);
    }
    spin_unlock_irqrestore(&cred_lock, fl);
    return rc;
}

long cred_setreuid(struct cred *c, u32 r, u32 e)
{
    if (!c || c->kind == CRED_KXLD) return LNXRM_EACCES;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    long rc = 0;
    if (r != (u32)-1 && c->uid != CRED_UID_PRIV && r != c->ruid && r != c->uid)
        rc = LNXRM_EACCES;
    else if (e != (u32)-1 && c->uid != CRED_UID_PRIV && e != c->ruid &&
             e != c->uid && e != c->suid)
        rc = LNXRM_EACCES;
    if (!rc) {
        if (r != (u32)-1) c->ruid = r;
        if (e != (u32)-1) c->uid = e;
        if (r != (u32)-1 || e != (u32)-1) c->suid = c->uid;
        cred_apply_uid(c);
        cred_commit(c);
    }
    spin_unlock_irqrestore(&cred_lock, fl);
    return rc;
}

long cred_setresuid(struct cred *c, u32 r, u32 e, u32 s)
{
    if (!c || c->kind == CRED_KXLD) return LNXRM_EACCES;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    long rc = 0;
    if (c->uid != CRED_UID_PRIV) {
        if (r != (u32)-1 && r != c->ruid && r != c->uid && r != c->suid)
            rc = LNXRM_EACCES;
        else if (e != (u32)-1 && e != c->ruid && e != c->uid && e != c->suid)
            rc = LNXRM_EACCES;
        else if (s != (u32)-1 && s != c->ruid && s != c->uid && s != c->suid)
            rc = LNXRM_EACCES;
    }
    if (!rc) {
        if (r != (u32)-1) c->ruid = r;
        if (e != (u32)-1) c->uid = e;
        if (s != (u32)-1) c->suid = s;
        cred_apply_uid(c);
        cred_commit(c);
    }
    spin_unlock_irqrestore(&cred_lock, fl);
    return rc;
}

long cred_setgid(struct cred *c, u32 gid)
{
    if (!c || c->kind == CRED_KXLD) return LNXRM_EACCES;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    long rc = 0;
    if (c->uid == CRED_UID_PRIV) {
        c->rgid = c->gid = c->sgid = gid;
    } else if (gid == c->rgid || gid == c->sgid) {
        c->gid = gid;
    } else if (gid != c->gid) {
        rc = LNXRM_EACCES;
    }
    if (!rc) cred_commit(c);
    spin_unlock_irqrestore(&cred_lock, fl);
    return rc;
}

long cred_setegid(struct cred *c, u32 gid)
{
    if (!c || c->kind == CRED_KXLD) return LNXRM_EACCES;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    long rc = 0;
    if (c->uid != CRED_UID_PRIV && gid != c->rgid && gid != c->sgid &&
        gid != c->gid)
        rc = LNXRM_EACCES;
    else {
        c->gid = gid;
        cred_commit(c);
    }
    spin_unlock_irqrestore(&cred_lock, fl);
    return rc;
}

long cred_setregid(struct cred *c, u32 r, u32 e)
{
    if (!c || c->kind == CRED_KXLD) return LNXRM_EACCES;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    long rc = 0;
    if (r != (u32)-1 && c->uid != CRED_UID_PRIV && r != c->rgid && r != c->gid)
        rc = LNXRM_EACCES;
    else if (e != (u32)-1 && c->uid != CRED_UID_PRIV && e != c->rgid &&
             e != c->gid && e != c->sgid)
        rc = LNXRM_EACCES;
    if (!rc) {
        if (r != (u32)-1) c->rgid = r;
        if (e != (u32)-1) c->gid = e;
        if (r != (u32)-1 || e != (u32)-1) c->sgid = c->gid;
        cred_commit(c);
    }
    spin_unlock_irqrestore(&cred_lock, fl);
    return rc;
}

long cred_setresgid(struct cred *c, u32 r, u32 e, u32 s)
{
    if (!c || c->kind == CRED_KXLD) return LNXRM_EACCES;
    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    long rc = 0;
    if (c->uid != CRED_UID_PRIV) {
        if (r != (u32)-1 && r != c->rgid && r != c->gid && r != c->sgid)
            rc = LNXRM_EACCES;
        else if (e != (u32)-1 && e != c->rgid && e != c->gid && e != c->sgid)
            rc = LNXRM_EACCES;
        else if (s != (u32)-1 && s != c->rgid && s != c->gid && s != c->sgid)
            rc = LNXRM_EACCES;
    }
    if (!rc) {
        if (r != (u32)-1) c->rgid = r;
        if (e != (u32)-1) c->gid = e;
        if (s != (u32)-1) c->sgid = s;
        cred_commit(c);
    }
    spin_unlock_irqrestore(&cred_lock, fl);
    return rc;
}

void cred_exec(struct cred *c, const struct vfs_attr *img)
{
    if (!c || !img) return;
    if (c->kind == CRED_KXLD) return;

    u64 fl;
    spin_lock_irqsave(&cred_lock, &fl);
    if ((img->mode & 04000) && c->uid != img->uid) {
        c->uid = img->uid;
        c->suid = img->uid;
        cred_apply_uid(c);
    }
    if ((img->mode & 02000) && c->gid != img->gid) {
        c->gid = img->gid;
        c->sgid = img->gid;
        if (!in_group_raw(c, img->gid) && c->ngroups < CRED_NGROUPS)
            c->groups[c->ngroups++] = img->gid;
    }
    spin_unlock_irqrestore(&cred_lock, fl);
}
