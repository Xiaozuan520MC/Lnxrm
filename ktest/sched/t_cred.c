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

/* The capability gates, proved against synthetic creds.
 *
 * On a live boot the interesting half of these gates never runs: every
 * task starts as root (kernel_spawn, then fork inheritance), so
 * cred_capable() answers "yes" from `kind >= CRED_ROOT` and the refusal
 * path would stay untested until something drops a cred.  These cases
 * build the creds by hand and assert both halves -- allow and refuse --
 * on every boot, before user space exists to be one of them.
 *
 * Pure functions on a struct cred, no allocator: KTEST_EARLY. */
#include <sys/ktest.h>
#include <sys/cred.h>
#include <sys/protect.h>
#include <sys/sched.h> /* struct task, for the kxld kill rules */
#include <sys/vfs.h>  /* struct vfs_attr, for the exec set-id cases */
#include <console.h>   /* memset */

static struct cred mk_user(u64 caps)
{
    struct cred c;
    memset(&c, 0, sizeof(c));
    c.kind = CRED_USER;
    c.uid = c.ruid = c.suid = CRED_UID_USER;
    c.gid = c.rgid = c.sgid = CRED_UID_USER;
    c.umask = 022;
    c.caps = caps;
    return c;
}

static struct cred mk_root(void)
{
    struct cred c;
    memset(&c, 0, sizeof(c));
    c.kind = CRED_ROOT;
    c.uid = c.ruid = c.suid = CRED_UID_PRIV;
    c.umask = 022;
    c.caps = ~0ULL; /* root's mask is ignored: kind answers for it */
    return c;
}

static void test_user_without_caps_is_refused_everywhere(void)
{
    struct cred u = mk_user(0);
    K_ASSERT_EQ(cap_check(&u, CAP_KILL), LNXRM_EACCES);
    K_ASSERT_EQ(cap_check(&u, CAP_SYS_ADMIN), LNXRM_EACCES);
    K_ASSERT_EQ(cap_check(&u, CAP_FB), LNXRM_EACCES);
    /* no cred at all is never a privilege */
    K_ASSERT_EQ(cap_check(NULL, CAP_FB), LNXRM_EACCES);
}

static void test_a_granted_bit_grants_only_that_bit(void)
{
    struct cred u = mk_user(CAP_FB);
    K_ASSERT_EQ(cap_check(&u, CAP_FB), 0);
    K_ASSERT_EQ(cap_check(&u, CAP_SYS_ADMIN), LNXRM_EACCES);
    K_ASSERT_EQ(cap_check(&u, CAP_KILL), LNXRM_EACCES);
}

static void test_root_and_kxld_hold_every_cap(void)
{
    struct cred r = mk_root();
    struct cred k = mk_root();
    k.kind = CRED_KXLD;
    K_ASSERT_EQ(cap_check(&r, CAP_KILL), 0);
    K_ASSERT_EQ(cap_check(&r, CAP_SYS_ADMIN), 0);
    K_ASSERT_EQ(cap_check(&r, CAP_FB), 0);
    K_ASSERT_EQ(cap_check(&k, CAP_KILL), 0);
    K_ASSERT_EQ(cap_check(&k, CAP_SYS_ADMIN), 0);
    K_ASSERT_EQ(cap_check(&k, CAP_FB), 0);
}

static void test_setuid_drop_takes_the_tier_and_the_caps(void)
{
    struct cred r = mk_root();
    K_ASSERT_EQ(cred_setuid(&r, CRED_UID_USER), 0);
    K_ASSERT_EQ((u64)r.kind, (u64)CRED_USER);
    K_ASSERT_EQ(r.uid, CRED_UID_USER);
    K_ASSERT_EQ(r.caps, 0); /* the mask goes with the tier, not after it */

    /* ... and every gated operation is refused from here on */
    K_ASSERT_EQ(cap_check(&r, CAP_SYS_ADMIN), LNXRM_EACCES);
    K_ASSERT_EQ(cap_check(&r, CAP_FB), LNXRM_EACCES);
    K_ASSERT_EQ(cap_check(&r, CAP_KILL), LNXRM_EACCES);
}

static void test_setuid_drop_is_one_way(void)
{
    struct cred r = mk_root();
    K_ASSERT_EQ(cred_setuid(&r, CRED_UID_USER), 0);

    /* naming uid 0 must not hand root back */
    K_ASSERT_EQ(cred_setuid(&r, CRED_UID_PRIV), LNXRM_EACCES);
    K_ASSERT_EQ(r.uid, CRED_UID_USER); /* and the failed call changed nothing */
    K_ASSERT_EQ((u64)r.kind, (u64)CRED_USER);

    /* neither may a user walk sideways into someone else's uid */
    K_ASSERT_EQ(cred_setuid(&r, 1001), LNXRM_EACCES);
    K_ASSERT_EQ(r.uid, CRED_UID_USER);

    /* asking for the uid you already hold is always fine (and is the
     * no-op every task would otherwise need privileges for) */
    K_ASSERT_EQ(cred_setuid(&r, CRED_UID_USER), 0);
}

static void test_root_may_set_any_uid(void)
{
    struct cred r = mk_root();
    K_ASSERT_EQ(cred_setuid(&r, 0), 0); /* already root: no-op */
    K_ASSERT_EQ((u64)r.kind, (u64)CRED_ROOT);

    K_ASSERT_EQ(cred_setuid(&r, 42), 0);
    K_ASSERT_EQ(r.uid, 42);
    K_ASSERT_EQ((u64)r.kind, (u64)CRED_USER); /* non-zero uid = plain user */
    K_ASSERT_EQ(cred_setuid(&r, CRED_UID_PRIV), LNXRM_EACCES); /* one way */
    K_ASSERT_EQ(cred_setuid(NULL, 0), LNXRM_EACCES);           /* no cred */
}

static void test_kxld_protect_kill_rules(void)
{
    struct task t;

    K_ASSERT(kxld_protect_kill(NULL)); /* no target = no permission */

    memset(&t, 0, sizeof(t));
    t.pid = 1; /* init: untouchable even for root */
    t.cred.kind = CRED_ROOT;
    K_ASSERT(kxld_protect_kill(&t));

    t.pid = 7; /* a kxld task: untouchable for the same reason */
    t.cred.kind = CRED_KXLD;
    K_ASSERT(kxld_protect_kill(&t));

    t.cred.kind = CRED_ROOT; /* an ordinary root task: the regular gate */
    K_ASSERT(!kxld_protect_kill(&t));
    t.cred.kind = CRED_USER;
    K_ASSERT(!kxld_protect_kill(&t));
}

/* the brk ceiling comes from the tier, and from nowhere else.
 *
 * sys_brk() calls cred_mem_quota() on every growth attempt, so this is
 * the whole of "who may map how much": a plain user is capped at 64 MiB
 * of address space (image + stack + heap counted together), root and kxld
 * are not, and a missing cred gets the cap rather than the exemption.
 * Holding the number here also pins the policy: changing the 64 MiB
 * means changing this expectation. The last assertion is the point
 * setuid() moves the tier in place, so the ceiling follows it, and there
 * is no second piece of bookkeeping left to disagree with it. */
static void test_mem_quota_follows_the_tier(void)
{
    struct cred u = mk_user(0), r = mk_root(), k = mk_root();
    k.kind = CRED_KXLD;

    K_EXPECT_EQ(CRED_USER_MEM_QUOTA_PAGES, (u64)((64ULL << 20) / PAGE_SIZE));
    K_ASSERT_EQ(cred_mem_quota(&u), CRED_USER_MEM_QUOTA_PAGES);
    K_EXPECT_EQ(cred_mem_quota(&r), (u64)0); /* root: no ceiling */
    K_EXPECT_EQ(cred_mem_quota(&k), (u64)0); /* kxld: no ceiling */
    K_EXPECT_EQ(cred_mem_quota(NULL), CRED_USER_MEM_QUOTA_PAGES); /* fail closed */

    K_ASSERT_EQ(cred_setuid(&r, CRED_UID_USER), 0);
    K_ASSERT_EQ((u64)r.kind, (u64)CRED_USER);
    K_EXPECT_EQ(cred_mem_quota(&r), CRED_USER_MEM_QUOTA_PAGES);
}

/* ---- the permission rule: owner, group, other, and root ---- */

static void test_cred_perm_classes(void)
{
    struct cred u = mk_user(0);

    /* owner class: 0600 */
    K_ASSERT(cred_perm(&u, 1000, 1000, LNXRM_S_IFREG | 0600, CRED_MAY_READ));
    K_ASSERT(cred_perm(&u, 1000, 1000, LNXRM_S_IFREG | 0600, CRED_MAY_WRITE));
    K_ASSERT(!cred_perm(&u, 1000, 1000, LNXRM_S_IFREG | 0600, CRED_MAY_EXEC));

    /* group class: 0640 -- write is denied even though "other" has none */
    K_ASSERT(cred_perm(&u, 2000, 1000, LNXRM_S_IFREG | 0640, CRED_MAY_READ));
    K_ASSERT(!cred_perm(&u, 2000, 1000, LNXRM_S_IFREG | 0640, CRED_MAY_WRITE));

    /* other class: 0004 */
    K_ASSERT(cred_perm(&u, 2000, 2000, LNXRM_S_IFREG | 0004, CRED_MAY_READ));
    K_ASSERT(!cred_perm(&u, 2000, 2000, LNXRM_S_IFREG | 0004, CRED_MAY_WRITE));

    /* a supplementary group joins the group class */
    u.ngroups = 1;
    u.groups[0] = 3000;
    K_ASSERT(cred_perm(&u, 2000, 3000, LNXRM_S_IFREG | 0640, CRED_MAY_READ));
    K_ASSERT(!cred_perm(&u, 2000, 3000, LNXRM_S_IFREG | 0640, CRED_MAY_WRITE));

    /* classes are exclusive: the owner is judged by the owner bits alone,
     * so an owner-only-execute file is not readable through "other" */
    K_ASSERT(!cred_perm(&u, 1000, 1000, LNXRM_S_IFREG | 0004, CRED_MAY_READ));

    /* searching a directory needs its x bit in the matching class */
    K_ASSERT(cred_perm(&u, 1000, 1000, LNXRM_S_IFDIR | 0700, CRED_MAY_EXEC));
    K_ASSERT(!cred_perm(&u, 1000, 1000, LNXRM_S_IFDIR | 0600, CRED_MAY_EXEC));

    /* an unknown request bit is never silently granted */
    K_ASSERT(!cred_perm(&u, 1000, 1000, LNXRM_S_IFREG | 0777, 8));
}

static void test_root_bypasses_dac_but_not_the_exec_bit(void)
{
    struct cred r = mk_root();

    K_ASSERT(cred_perm(&r, 1000, 1000, LNXRM_S_IFREG | 0000, CRED_MAY_READ));
    K_ASSERT(cred_perm(&r, 1000, 1000, LNXRM_S_IFREG | 0000, CRED_MAY_WRITE));
    /* root may not execute a regular file that carries no x bit... */
    K_ASSERT(!cred_perm(&r, 1000, 1000, LNXRM_S_IFREG | 0644, CRED_MAY_EXEC));
    K_ASSERT(cred_perm(&r, 1000, 1000, LNXRM_S_IFREG | 0744, CRED_MAY_EXEC));
    /* ...but a directory needs no x bit for root. */
    K_ASSERT(cred_perm(&r, 1000, 1000, LNXRM_S_IFDIR | 0600, CRED_MAY_EXEC));

    /* no cred at all is never a privilege */
    K_ASSERT(!cred_perm(NULL, 0, 0, LNXRM_S_IFREG | 0777, CRED_MAY_READ));
}

/* ---- the full triple transitions ---- */

static void test_setresuid_keeps_a_non_root_inside_its_triple(void)
{
    struct cred r = mk_root();
    K_ASSERT_EQ(cred_setresuid(&r, 1000, 1000, 1000), 0);
    K_ASSERT_EQ(r.uid, 1000);
    K_ASSERT_EQ((u64)r.kind, (u64)CRED_USER);

    /* every slot already says 1000: re-naming it is allowed */
    K_ASSERT_EQ(cred_setresuid(&r, 1000, 1000, 1000), 0);
    /* anything outside the triple is not */
    K_ASSERT_EQ(cred_setresuid(&r, 0, (u32)-1, (u32)-1), LNXRM_EACCES);
    K_ASSERT_EQ(cred_setresuid(&r, (u32)-1, 0, (u32)-1), LNXRM_EACCES);
    K_ASSERT_EQ(r.uid, 1000);
    K_ASSERT_EQ((u64)r.kind, (u64)CRED_USER);

    /* root may move the whole triple; only a 0 euid keeps the tier */
    struct cred s = mk_root();
    K_ASSERT_EQ(cred_setresuid(&s, 1000, 0, 1000), 0);
    K_ASSERT_EQ(s.uid, 0);
    K_ASSERT_EQ((u64)s.kind, (u64)CRED_ROOT);
    K_ASSERT_EQ(cred_setresuid(&s, 1000, 1000, 1000), 0);
    K_ASSERT_EQ((u64)s.kind, (u64)CRED_USER);
}

static void test_setgid_and_groups(void)
{
    struct cred r = mk_root();

    K_ASSERT_EQ(cred_setgid(&r, 1000), 0);
    K_ASSERT_EQ(r.gid, 1000);
    K_ASSERT_EQ(r.rgid, 1000);
    K_ASSERT_EQ(r.sgid, 1000);
    K_ASSERT(cred_in_group(&r, 1000));

    r.ngroups = 1;
    r.groups[0] = 42;
    K_ASSERT(cred_in_group(&r, 42));
    K_ASSERT(!cred_in_group(&r, 43));

    /* A non-root caller may not name a group outside its triple: the
     * euid drop is what makes the gid rule apply at all. */
    K_ASSERT_EQ(cred_setuid(&r, 1000), 0);
    K_ASSERT_EQ(cred_setgid(&r, 43), LNXRM_EACCES);
    K_ASSERT_EQ(r.gid, 1000);
}

/* Root's gid transition re-aims the whole triple. */
static void test_root_setgid_moves_the_triple(void)
{
    struct cred r = mk_root();
    K_ASSERT_EQ(cred_setgid(&r, 43), 0);
    K_ASSERT_EQ(r.gid, 43);
    K_ASSERT_EQ(r.rgid, 43);
    K_ASSERT_EQ(r.sgid, 43);
}

static void test_exec_setid_bits_move_the_effective_ids(void)
{
    struct cred r = mk_root();
    struct vfs_attr img;
    memset(&img, 0, sizeof(img));
    img.uid = 1000;
    img.gid = 1000;
    img.mode = LNXRM_S_IFREG | 06755; /* SUID + SGID + rwx */

    cred_exec(&r, &img);
    K_ASSERT_EQ(r.uid, 1000);
    K_ASSERT_EQ(r.suid, 1000);
    K_ASSERT_EQ(r.gid, 1000);
    K_ASSERT_EQ(r.sgid, 1000);
    K_ASSERT_EQ((u64)r.kind, (u64)CRED_USER);
    K_ASSERT(cred_in_group(&r, 1000));

    /* no set-id bit: nothing moves */
    struct cred u = mk_user(0);
    img.mode = LNXRM_S_IFREG | 0755;
    cred_exec(&u, &img);
    K_ASSERT_EQ(u.uid, CRED_UID_USER);
    K_ASSERT_EQ((u64)u.kind, (u64)CRED_USER);

    /* a kxld task never execs, so its ids are never touched */
    struct cred k = mk_root();
    k.kind = CRED_KXLD;
    img.mode = LNXRM_S_IFREG | 04755;
    cred_exec(&k, &img);
    K_ASSERT_EQ((u64)k.kind, (u64)CRED_KXLD);
    K_ASSERT_EQ(k.uid, CRED_UID_PRIV);
}

KTEST("cred", KTEST_EARLY, test_user_without_caps_is_refused_everywhere);
KTEST("cred", KTEST_EARLY, test_a_granted_bit_grants_only_that_bit);
KTEST("cred", KTEST_EARLY, test_root_and_kxld_hold_every_cap);
KTEST("cred", KTEST_EARLY, test_setuid_drop_takes_the_tier_and_the_caps);
KTEST("cred", KTEST_EARLY, test_setuid_drop_is_one_way);
KTEST("cred", KTEST_EARLY, test_root_may_set_any_uid);
KTEST("cred", KTEST_EARLY, test_kxld_protect_kill_rules);
KTEST("cred", KTEST_EARLY, test_mem_quota_follows_the_tier);
KTEST("cred", KTEST_EARLY, test_cred_perm_classes);
KTEST("cred", KTEST_EARLY, test_root_bypasses_dac_but_not_the_exec_bit);
KTEST("cred", KTEST_EARLY, test_setresuid_keeps_a_non_root_inside_its_triple);
KTEST("cred", KTEST_EARLY, test_setgid_and_groups);
KTEST("cred", KTEST_EARLY, test_root_setgid_moves_the_triple);
KTEST("cred", KTEST_EARLY, test_exec_setid_bits_move_the_effective_ids);
