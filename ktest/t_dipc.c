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

/* dipc_open/recv/send -- driver IPC channels (kernel/ipc/dipc.c), driven
 * through the same kernel entry points /dev/dipc-kbd and /dev/dipc-mouse use.
 * NOTHING HERE MAY PARK (no LAPIC timer at KTEST_LATE): every recv passes
 * LNXRM_DIPC_NONBLOCK and the park protocol is walked with fake tasks.  Cases
 * start on vmas==NULL and restore it, the page counters and filepage cache. */
#include <sys/ktest.h>
#include <sys/dipc.h>
#include <sys/vfs.h>
#include <sys/sched.h>
#include <console.h> /* memset / memcpy / memcmp / strlen */
#include <mm/mm.h>
#include <mm/vma.h>
#include <mm/filepage.h>
#include <mm/pagefault.h>
#include "kfault.h" /* PF_NP_R / pf_frame / map_in, shared with t_shm */

/* ---- the two user pages every case below writes through ---- */

static u64 name_va; /* holds the name a syscall is pointed at */
static u64 buf_va;  /* holds what recv writes / send reads */

/* Map one anonymous page and fault it in.  On ANY failure it unmaps what it
 * made and answers false, so a caller that returns on `false` leaves the
 * address space exactly as it found it. */
static bool upage(u64 *slot)
{
    if (*slot) return true;

    long p = syscall_probe6(SYS_mmap, 0, PAGE_SIZE, LNXRM_PROT_READ | LNXRM_PROT_WRITE,
                            0, (u64)-1, 0);
    u64 va = p > 0 ? (u64)p : 0;
    if (va) {
        struct intr_frame f;
        pf_frame(&f, PF_NP_R);
        if (!page_fault_try_fix(&f, va)) va = 0;
    }
    if (!va) {
        if (p > 0) syscall_probe(SYS_munmap, (u64)p, PAGE_SIZE, 0);
        K_EXPECT(va != 0);
        return false;
    }
    *slot = va;
    return true;
}

/* Hand both pages back.  Every case calls this before its last check. */
static void pages_done(void)
{
    if (name_va) {
        K_EXPECT_EQ(syscall_probe(SYS_munmap, name_va, PAGE_SIZE, 0), 0);
        name_va = 0;
    }
    if (buf_va) {
        K_EXPECT_EQ(syscall_probe(SYS_munmap, buf_va, PAGE_SIZE, 0), 0);
        buf_va = 0;
    }
}

/* The frame behind a user address, through the high-half alias.  copy_*_user
 * does NOT fault a page in -- it refuses a range that is not mapped -- so
 * both pages are always faulted in before anybody reads them back.  NULL is
 * possible (a translate that failed), so nothing below dereferences without
 * asking. */
static void *uat(u64 va)
{
    u64 pa = vmm_translate_in(current->mm->pml4, va);
    K_EXPECT(pa != 0);
    return pa ? (void *)PHYS_TO_VIRT(pa) : NULL;
}

static void set_bytes(u64 va, const void *src, size_t n)
{
    void *p = uat(va);
    if (p) memcpy(p, src, n);
}

/* What a syscall wrote into `va`, compared.  Answers false (and records the
 * failed translate) instead of dereferencing NULL. */
static bool got_bytes(u64 va, const void *expect, size_t n)
{
    void *p = uat(va);
    return p && memcmp(p, expect, n) == 0;
}

/* dipc_open takes the name already copied out of user space, so these
 * cases do that one copy themselves and hand the kernel-side entry point
 * the same NUL-terminated string. */
static long d_open(u64 va, u64 flags)
{
    /* A bad pointer is one of the answers under test here, so this must
     * NOT go through uat(): that helper asserts "mapped", and d_open is
     * handed 0xdeadbeef on purpose.  Translate once and refuse with EFAULT,
     * exactly as the kernel-side copy would. */
    u64 pa = vmm_translate_in(current->mm->pml4, va);
    if (!pa) return LNXRM_EFAULT;
    const char *p = (const char *)PHYS_TO_VIRT(pa);
    char name[64];
    size_t i = 0;
    for (; i < sizeof(name) - 1 && p[i]; i++) name[i] = p[i];
    name[i] = 0;
    return sys_dipc_open(name, flags);
}

/* ---- the sink one channel is created with ---- */
static u8 sink_buf[64];
static u32 sink_len;
static u32 sink_calls;

static long t_sink(const u8 *buf, u32 len)
{
    if (len <= sizeof(sink_buf)) {
        memcpy(sink_buf, buf, len);
        sink_len = len;
    }
    sink_calls++;
    return (long)len; /* the value dipc_send must hand straight back */
}

/* ================= the gate and the refusals ================= */
static void test_dipc_gate(void)
{
    K_EXPECT(current->mm->vmas == NULL);
    u32 live0 = dipc_live_objects();

    if (!upage(&name_va)) return;
    if (!upage(&buf_va)) {
        pages_done();
        return;
    }

    /* ---- the CAP_SYS_ADMIN gate moved to the /dev open with the /dev
     * work (devf_admin_gate); userland/systest owns that answer.  What is
     * still kernel-side here is the name contract below. ---- */

    set_bytes(name_va, "dipc_gate", 10);

    /* ---- a pointer ring 3 could not have named ---- */
    K_EXPECT_EQ(d_open(0xdeadbeef, 0), LNXRM_EFAULT);
    K_EXPECT_EQ(dipc_live_objects(), live0);

    /* ---- names that are not names (each costs nothing) ---- */
    set_bytes(name_va, "", 1);
    K_EXPECT_EQ(d_open(name_va, 0), LNXRM_EINVAL);
    set_bytes(name_va, "////", 5);
    K_EXPECT_EQ(d_open(name_va, 0), LNXRM_EINVAL);
    set_bytes(name_va, "a/b", 4); /* an interior slash: this is not a path */
    K_EXPECT_EQ(d_open(name_va, 0), LNXRM_EINVAL);
    set_bytes(name_va, "01234567890123456789012345678901", 33); /* 32 + NUL */
    K_EXPECT_EQ(d_open(name_va, 0), LNXRM_ENAMETOOLONG);
    K_EXPECT_EQ(dipc_live_objects(), live0);

    /* ---- a flag, on a name that does not exist: the flag is refused
     * before the lookup, so the answer is EINVAL either way ---- */
    set_bytes(name_va, "dipc_fl", 8);
    K_EXPECT_EQ(d_open(name_va, 1), LNXRM_EINVAL);
    K_EXPECT_EQ(dipc_live_objects(), live0);

    /* ---- a channel nobody created ---- */
    set_bytes(name_va, "dipc_none", 10);
    K_EXPECT_EQ(d_open(name_va, 0), LNXRM_ENOENT);
    K_EXPECT_EQ(dipc_live_objects(), live0);

    /* ---- recv's bounds, in the order it checks them ---- */
    K_EXPECT_EQ(sys_dipc_recv(-1, (void *)buf_va, 0, 0), LNXRM_EINVAL);
    K_EXPECT_EQ(sys_dipc_recv(-1, (void *)buf_va, LNXRM_DIPC_RECV_MAX + 1, 0),
                LNXRM_EINVAL);
    K_EXPECT_EQ(sys_dipc_recv(-1, (void *)buf_va, 4, 0x100), LNXRM_EINVAL);
    K_EXPECT_EQ(sys_dipc_recv(-1, (void *)0, 4, 0), LNXRM_EFAULT);
    /* ... then "is that a channel at all" */
    K_EXPECT_EQ(sys_dipc_recv(-1, (void *)buf_va, 4, 0), LNXRM_EBADF);
    K_EXPECT_EQ(sys_dipc_recv(NR_FDS, (void *)buf_va, 4, 0), LNXRM_EBADF);

    /* ---- and send's ---- */
    K_EXPECT_EQ(sys_dipc_send(-1, (void *)buf_va, 4, 1), LNXRM_EINVAL);
    K_EXPECT_EQ(sys_dipc_send(-1, (void *)buf_va, 0, 0), LNXRM_EINVAL);
    K_EXPECT_EQ(sys_dipc_send(-1, (void *)buf_va, LNXRM_DIPC_SEND_MAX + 1, 0),
                LNXRM_EINVAL);
    K_EXPECT_EQ(sys_dipc_send(-1, (void *)buf_va, 4, 0), LNXRM_EBADF);
    K_EXPECT_EQ(sys_dipc_send(NR_FDS, (void *)buf_va, 4, 0), LNXRM_EBADF);

    pages_done();
    K_EXPECT(current->mm->vmas == NULL);
}
KTEST("dipc", KTEST_LATE, test_dipc_gate);

/* ================= name, file, frame: the whole lifetime ================= */
static void test_dipc_lifecycle(void)
{
    K_EXPECT(current->mm->vmas == NULL);
    u64 fp0 = filepage_resident();
    u64 pages0 = vmm_count_user_pages(current->mm->pml4);
    u64 free0 = pmm_free_bytes();
    /* The kernel heap carves each fresh bin straight out of the buddy and
     * keeps that page for good (kfree only returns chunks to its free list).
     * One of the allocations below lands in a bin nobody has used yet, so the
     * frame tally has to count the heap's cached bytes as "still ours" --
     * otherwise the refill reads as a leaked page. */
    u64 cached0 = kheap_cached_bytes();
    u64 used0 = kheap_used_bytes();
    u32 live0 = dipc_live_objects();

    if (!upage(&name_va)) return;

    /* ---- create: the leading slash is not part of the name ---- */
    K_EXPECT_EQ(dipc_create("/dipc_lc", NULL), 0);
    K_EXPECT_EQ(dipc_live_objects(), live0 + 1);
    K_EXPECT_EQ(dipc_create("dipc_lc", NULL), LNXRM_EEXIST);
    K_EXPECT_EQ(dipc_live_objects(), live0 + 1); /* EEXIST allocated nothing */
    K_EXPECT_EQ(dipc_destroy("a/b"), LNXRM_EINVAL);
    K_EXPECT_EQ(dipc_destroy(""), LNXRM_EINVAL);
    K_EXPECT_EQ(dipc_destroy("dipc_absent"), LNXRM_ENOENT);

    /* ---- the capacity valve: eight channels, the ninth refused ---- */
    static const char *const extra[] = {"dipc_x1", "dipc_x2", "dipc_x3",
                                        "dipc_x4", "dipc_x5", "dipc_x6", "dipc_x7"};
    for (u32 i = 0; i < sizeof(extra) / sizeof(extra[0]); i++) {
        K_EXPECT_EQ(dipc_create(extra[i], NULL), 0);
        K_EXPECT_EQ(dipc_live_objects(), live0 + 2 + i);
    }
    K_EXPECT_EQ(dipc_live_objects(), (u32)(live0 + 8));
    K_EXPECT_EQ(dipc_create("dipc_x9", NULL), LNXRM_ENOSPC);
    K_EXPECT_EQ(dipc_live_objects(), (u32)(live0 + 8));
    for (u32 i = 0; i < sizeof(extra) / sizeof(extra[0]); i++)
        K_EXPECT_EQ(dipc_destroy(extra[i]), 0);
    K_EXPECT_EQ(dipc_live_objects(), live0 + 1);

    /* ---- two INDEPENDENT opens share one struct file, which is the whole
     * reason two mappings cannot end up on two frames ---- */
    set_bytes(name_va, "/dipc_lc", 9);
    long fd1 = d_open(name_va, 0);
    K_EXPECT(fd1 >= 0);
    long fd2 = fd1 >= 0 ? d_open(name_va, 0) : -1;
    K_EXPECT(fd2 >= 0);

    long m1 = -1, m2 = -1;
    if (fd1 >= 0 && fd2 >= 0) {
        K_EXPECT(fd1 != fd2);
        K_EXPECT(current->files->fds[fd1] == current->files->fds[fd2]);

        m1 = syscall_probe6(SYS_mmap, 0, PAGE_SIZE, LNXRM_PROT_READ | LNXRM_PROT_WRITE,
                            LNXRM_MAP_SHARED, (u64)fd1, 0);
        m2 = syscall_probe6(SYS_mmap, 0, PAGE_SIZE, LNXRM_PROT_READ | LNXRM_PROT_WRITE,
                            LNXRM_MAP_SHARED, (u64)fd2, 0);
        K_EXPECT(m1 > 0 && m2 > 0 && m1 != m2);
    }

    if (m1 > 0 && m2 > 0) {
        u64 pa1 = map_in(m1);
        u64 pa2 = map_in(m2);
        K_EXPECT(pa1 != 0);
        K_EXPECT_EQ(pa2, pa1);                                    /* ONE frame */
        K_EXPECT_EQ(filepage_resident(), fp0 + 1);                /* one entry */
        K_EXPECT(vmm_user_pte(current->mm->pml4, (u64)m1) & PG_W);     /* shared */
        K_EXPECT(!(vmm_user_pte(current->mm->pml4, (u64)m1) & PG_COW)); /* not COW */
    }

    /* ---- teardown on every path, in one place ---- */
    if (m1 > 0) K_EXPECT_EQ(syscall_probe(SYS_munmap, (u64)m1, PAGE_SIZE, 0), 0);
    if (m2 > 0) K_EXPECT_EQ(syscall_probe(SYS_munmap, (u64)m2, PAGE_SIZE, 0), 0);
    if (fd1 >= 0) K_EXPECT_EQ(syscall_probe(SYS_close, (u64)fd1, 0, 0), 0);
    if (fd2 >= 0) K_EXPECT_EQ(syscall_probe(SYS_close, (u64)fd2, 0, 0), 0);

    /* Everything is closed but the name still holds the channel: the entry's
     * own reference is the one only dipc_destroy drops. */
    K_EXPECT_EQ(dipc_live_objects(), live0 + 1);
    K_EXPECT_EQ(filepage_resident(), fp0 + 1);

    /* ... and now it goes, frame and all. */
    K_EXPECT_EQ(dipc_destroy("dipc_lc"), 0);
    K_EXPECT_EQ(dipc_live_objects(), live0);
    K_EXPECT_EQ(dipc_destroy("dipc_lc"), LNXRM_ENOENT);
    K_EXPECT_EQ(d_open(name_va, 0), LNXRM_ENOENT);

    pages_done();
    K_EXPECT_EQ(filepage_resident(), fp0);
    K_EXPECT(current->mm->vmas == NULL);
    K_EXPECT_EQ(vmm_count_user_pages(current->mm->pml4), pages0);
    K_EXPECT_EQ(current->mm->mem_pages, pages0);
    /* Every frame the case took is back in the buddy or still cached by the
     * heap in one piece, and no chunk stayed allocated: together the two
     * checks say "nothing was lost", not merely "nothing was unmapped". */
    K_EXPECT_EQ(kheap_used_bytes(), used0);
    K_EXPECT_EQ(pmm_free_bytes() + kheap_cached_bytes(), free0 + cached0);
}
KTEST("dipc", KTEST_LATE, test_dipc_lifecycle);

/* ================= bytes in, bytes out, bytes refused ================= */
static void test_dipc_data(void)
{
    K_EXPECT(current->mm->vmas == NULL);
    u64 fp0 = filepage_resident();
    u64 pages0 = vmm_count_user_pages(current->mm->pml4);
    u64 free0 = pmm_free_bytes();
    u32 live0 = dipc_live_objects();

    if (!upage(&name_va)) return;
    if (!upage(&buf_va)) {
        pages_done();
        return;
    }

    sink_calls = 0;
    sink_len = 0;
    K_EXPECT_EQ(dipc_create("dipc_dt", t_sink), 0);
    set_bytes(name_va, "dipc_dt", 8);
    long fd = d_open(name_va, 0);
    K_EXPECT(fd >= 0);
    if (fd < 0) {
        K_EXPECT_EQ(dipc_destroy("dipc_dt"), 0);
        pages_done();
        return;
    }

    /* ---- an empty channel answers EAGAIN rather than parking ---- */
    K_EXPECT_EQ(dipc_pending("dipc_dt"), 0);
    K_EXPECT_EQ(sys_dipc_recv((int)fd, (void *)buf_va, 64, LNXRM_DIPC_NONBLOCK),
                LNXRM_EAGAIN);

    /* ---- round trip: push on the kernel side, read on the descriptor ---- */
    static const u8 hi[] = {'H', 'i'};
    K_EXPECT_EQ(dipc_push("dipc_dt", hi, 2), 2);
    K_EXPECT_EQ(dipc_pending("dipc_dt"), 2);
    K_EXPECT_EQ(sys_dipc_recv((int)fd, (void *)buf_va, 64, LNXRM_DIPC_NONBLOCK), 2);
    K_EXPECT(got_bytes(buf_va, "Hi", 2));
    K_EXPECT_EQ(dipc_pending("dipc_dt"), 0);

    /* ---- THE assertion: the ring and the mapping a driver gets are the
     * same physical frame.  The bytes pushed from ring 0 show up, unasked,
     * at the READ index of a MAP_SHARED mapping of the descriptor -- pay[rd],
     * not pay[0]: this ring has already moved, so its live bytes sit where
     * the header says they do, and the header itself must read back exactly
     * as the kernel last wrote it (rd=2 after the "Hi" read, wr=4 after
     * this push). ---- */
    static const u8 ab[] = {'A', 'B'};
    K_EXPECT_EQ(dipc_push("dipc_dt", ab, 2), 2);
    long m1 = syscall_probe6(SYS_mmap, 0, PAGE_SIZE, LNXRM_PROT_READ | LNXRM_PROT_WRITE,
                             LNXRM_MAP_SHARED, (u64)fd, 0);
    K_EXPECT(m1 > 0);
    if (m1 > 0) {
        u64 pa = map_in(m1);
        K_EXPECT(pa != 0);
        K_EXPECT_EQ(filepage_resident(), fp0 + 1); /* the one create made */
        if (pa) {
            const u8 *page = (const u8 *)PHYS_TO_VIRT(pa);
            const struct dipc_hdr *h = (const struct dipc_hdr *)page;
            K_EXPECT_EQ(h->rd, 2); /* read and write indices are shared too */
            K_EXPECT_EQ(h->wr, 4);
            if (h->rd == 2 && h->wr == 4) /* bounds before indexing the frame */
                K_EXPECT_EQ(memcmp(page + LNXRM_DIPC_HDR_SIZE + h->rd, "AB", 2), 0);
        }
        K_EXPECT_EQ(syscall_probe(SYS_munmap, (u64)m1, PAGE_SIZE, 0), 0);
    }
    K_EXPECT_EQ(sys_dipc_recv((int)fd, (void *)buf_va, 64, LNXRM_DIPC_NONBLOCK), 2);
    K_EXPECT(got_bytes(buf_va, "AB", 2));

    /* ---- a bad destination costs the caller nothing ---- */
    K_EXPECT_EQ(dipc_push("dipc_dt", hi, 2), 2);
    K_EXPECT_EQ(sys_dipc_recv((int)fd, (void *)0xdeadbeef, 64, LNXRM_DIPC_NONBLOCK),
                LNXRM_EFAULT);
    K_EXPECT_EQ(dipc_pending("dipc_dt"), 2); /* rd did not move */

    /* ... and now that stream is drained, so the flood below starts from an
     * empty ring and its drop count is the flood's and nothing else's. */
    K_EXPECT_EQ(sys_dipc_recv((int)fd, (void *)buf_va, 64, LNXRM_DIPC_NONBLOCK), 2);
    K_EXPECT_EQ(dipc_pending("dipc_dt"), 0);
    K_EXPECT_EQ(dipc_dropped("dipc_dt"), 0);

    /* ---- flood: a full ring drops, counts, and never wraps into the
     * header -- push 4096 bytes into a ring that holds 4087 ---- */
    static u8 flood[LNXRM_DIPC_RECV_MAX];
    memset(flood, 'x', sizeof(flood));
    u32 cap = LNXRM_DIPC_CAPACITY;
    K_EXPECT_EQ(dipc_push("dipc_dt", flood, sizeof(flood)), cap);
    K_EXPECT_EQ(dipc_pending("dipc_dt"), cap);
    K_EXPECT_EQ(dipc_dropped("dipc_dt"), sizeof(flood) - (u64)cap);
    K_EXPECT_EQ(dipc_push("dipc_dt", flood, 1), 0); /* full: stored nothing */
    K_EXPECT_EQ(dipc_dropped("dipc_dt"), sizeof(flood) - (u64)cap + 1);
    K_EXPECT_EQ(dipc_pending("dipc_dt"), cap);
    K_EXPECT_EQ(sys_dipc_recv((int)fd, (void *)buf_va, LNXRM_DIPC_RECV_MAX, LNXRM_DIPC_NONBLOCK),
                (long)cap);
    K_EXPECT_EQ(dipc_pending("dipc_dt"), 0);
    K_EXPECT_EQ(dipc_dropped("dipc_dt"), sizeof(flood) - (u64)cap + 1); /* kept */

    /* ---- send: straight through to the sink, return value included ---- */
    set_bytes(buf_va, "KEY!", 5);
    K_EXPECT_EQ(sys_dipc_send((int)fd, (void *)buf_va, 4, 0), 4);
    K_EXPECT_EQ(sink_calls, 1);
    K_EXPECT_EQ(sink_len, 4);
    K_EXPECT_EQ(memcmp(sink_buf, "KEY!", 4), 0);

    /* ---- and every refusal in front of it, none of which reaches the
     * sink -- the call counter is the proof ---- */
    K_EXPECT_EQ(sys_dipc_send((int)fd, (void *)buf_va, 0, 0), LNXRM_EINVAL);
    K_EXPECT_EQ(sys_dipc_send((int)fd, (void *)buf_va, LNXRM_DIPC_SEND_MAX + 1, 0),
                LNXRM_EINVAL);
    K_EXPECT_EQ(sys_dipc_send((int)fd, (void *)buf_va, 4, 0x100), LNXRM_EINVAL);
    K_EXPECT_EQ(sys_dipc_send((int)fd, (void *)0xdeadbeef, 4, 0), LNXRM_EFAULT);
    K_EXPECT_EQ(sink_calls, 1);

    /* ---- a descriptor that is NOT a channel: shm's file has the same V_REG
     * vnode and the same reg_close door, and still is not one of ours ---- */
    set_bytes(name_va, "dipc_sf", 8);
    long shmfd = syscall_probe(SYS_shm_open, name_va, LNXRM_O_CREAT | LNXRM_O_EXCL, PAGE_SIZE);
    K_EXPECT(shmfd >= 0);
    if (shmfd >= 0) {
        K_EXPECT_EQ(sys_dipc_recv((int)shmfd, (void *)buf_va, 4, LNXRM_DIPC_NONBLOCK),
                    LNXRM_EBADF);
        K_EXPECT_EQ(sys_dipc_send((int)shmfd, (void *)buf_va, 4, 0), LNXRM_EBADF);
        K_EXPECT_EQ(syscall_probe(SYS_close, (u64)shmfd, 0, 0), 0);
        K_EXPECT_EQ(syscall_probe(SYS_shm_unlink, name_va, 0, 0), 0);
    }

    /* ---- a channel with no sink: accepted, and refused at send time ---- */
    K_EXPECT_EQ(dipc_create("dipc_ns", NULL), 0);
    set_bytes(name_va, "dipc_ns", 8);
    long fd2 = d_open(name_va, 0);
    K_EXPECT(fd2 >= 0);
    if (fd2 >= 0) {
        K_EXPECT_EQ(sys_dipc_send((int)fd2, (void *)buf_va, 4, 0), LNXRM_EINVAL);
        K_EXPECT_EQ(syscall_probe(SYS_close, (u64)fd2, 0, 0), 0);
    }
    K_EXPECT_EQ(dipc_destroy("dipc_ns"), 0);

    K_EXPECT_EQ(syscall_probe(SYS_close, (u64)fd, 0, 0), 0);
    K_EXPECT_EQ(dipc_destroy("dipc_dt"), 0);
    K_EXPECT_EQ(dipc_live_objects(), live0);

    pages_done();
    K_EXPECT_EQ(filepage_resident(), fp0);
    K_EXPECT(current->mm->vmas == NULL);
    K_EXPECT_EQ(vmm_count_user_pages(current->mm->pml4), pages0);
    K_EXPECT_EQ(current->mm->mem_pages, pages0);
    K_EXPECT_EQ(pmm_free_bytes(), free0);
}
KTEST("dipc", KTEST_LATE, test_dipc_data);

/* ================= the wait list: link shapes, then the REAL wake ========
 *
 * The blocking half of dipc_recv cannot run here -- no timer, so a task
 * that parks stays parked -- but the list it would park on and the wake
 * that would let it out are exactly these operations, driven directly. */
static void test_dipc_waiters(void)
{
    K_EXPECT(current->mm->vmas == NULL);
    u32 live0 = dipc_live_objects();

    K_EXPECT_EQ(dipc_create("dipc_wq", NULL), 0);

    /* Two fake sleepers, never on any runqueue (t_pipe.c's pattern).
     * sleep_until is "never" so no tick -- were one running -- could
     * mistake them for timed sleepers and wake them behind our back. */
    struct task *t1 = task_alloc_slot();
    struct task *t2 = task_alloc_slot();
    K_ASSERT(t1 != NULL && t2 != NULL);
    t1->state = T_SLEEPING;
    t1->wait_next = NULL;
    t1->sleep_until = ~0ULL;
    t2->state = T_SLEEPING;
    t2->wait_next = NULL;
    t2->sleep_until = ~0ULL;

    u64 f;
    struct dipc *d;
    spin_lock_irqsave(&dipc_lock, &f);
    d = dipc_find("dipc_wq");
    spin_unlock_irqrestore(&dipc_lock, f);
    K_ASSERT(d != NULL);
    K_EXPECT(d->waiters == NULL);

    /* push-front, asserted OUTSIDE the lock: the checks print, and a
     * kprintf under dipc_lock is a lock-order accident waiting to happen. */
    struct task *head;
    spin_lock_irqsave(&dipc_lock, &f);
    t1->wait_next = d->waiters;
    d->waiters = t1;
    t2->wait_next = d->waiters;
    d->waiters = t2;
    head = d->waiters;
    spin_unlock_irqrestore(&dipc_lock, f);
    K_EXPECT_EQ(head, t2);  /* last one in is the head */
    K_EXPECT_EQ(t2->wait_next, t1);
    K_EXPECT(t1->wait_next == NULL);

    /* unlink is idempotent: the second attempt finds nothing and leaves the
     * chain alone rather than corrupting what it already removed */
    spin_lock_irqsave(&dipc_lock, &f);
    {
        struct task **p = &d->waiters;
        while (*p && *p != t1) p = &(*p)->wait_next;
        if (*p == t1) *p = t1->wait_next;
        t1->wait_next = NULL;
    }
    head = d->waiters;
    spin_unlock_irqrestore(&dipc_lock, f);
    K_EXPECT_EQ(head, t2); /* t2 no longer links to a removed node */

    spin_lock_irqsave(&dipc_lock, &f);
    {
        struct task **p = &d->waiters;
        while (*p && *p != t1) p = &(*p)->wait_next;
        if (*p == t1) *p = t1->wait_next;
        t1->wait_next = NULL;
    }
    head = d->waiters;
    spin_unlock_irqrestore(&dipc_lock, f);
    K_EXPECT_EQ(head, t2);

    /* put t1 back so both are queued for the wake */
    spin_lock_irqsave(&dipc_lock, &f);
    t1->wait_next = d->waiters;
    d->waiters = t1;
    spin_unlock_irqrestore(&dipc_lock, f);
    K_EXPECT_EQ(d->waiters, t1);

    /* THE wake path, through the real producer: the list is detached under
     * the lock and woken outside it, because sched_wake_task takes runq_lock
     * and must never nest under a queue lock. */
    K_EXPECT_EQ(dipc_push("dipc_wq", (const u8 *)"x", 1), 1);
    K_EXPECT(d->waiters == NULL);
    K_EXPECT_EQ(t1->state, T_RUNNABLE);
    K_EXPECT_EQ(t2->state, T_RUNNABLE);
    K_EXPECT(t1->wait_next == NULL);
    K_EXPECT(t2->wait_next == NULL);
    K_EXPECT(t1->rq_cpu != -1); /* a runqueue entry behind each wake */
    K_EXPECT(t2->rq_cpu != -1);
    task_free_slot(t1); /* pulls them off that runqueue again */
    task_free_slot(t2);

    /* The byte the wake carried is still there for whoever opens the
     * channel, and destroy drops the whole thing in one step. */
    K_EXPECT_EQ(dipc_pending("dipc_wq"), 1);
    K_EXPECT_EQ(dipc_destroy("dipc_wq"), 0);
    K_EXPECT_EQ(dipc_live_objects(), live0);
}
KTEST("dipc", KTEST_LATE, test_dipc_waiters);
