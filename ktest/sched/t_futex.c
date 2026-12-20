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

/* futex REQUEUE / CMP_REQUEUE -- the queue mechanics behind a condition
 * variable's broadcast.  This case drives them with fake waiters pinned onto
 * a bucket by the KTEST hook, so nothing ever sleeps: LATE cannot schedule.
 * Only nr_wake == 0 paths run here on purpose -- waking one of these tasks
 * would put a slot that is not running onto a runqueue.  The "wake on the
 * other word" half is proved with a real thread in systest. */
#include <sys/ktest.h>
#include <sys/sched.h>
#include <sys/vfs.h> /* syscall_probe/syscall_probe6 (ktest dispatch) */
#include <mm/mm.h>
#include <mm/vma.h>
#include <mm/pagefault.h>
#include "kfault.h"

static u64 uword_a;
static u64 uword_b;

/* One anonymous page, faulted in: the futex syscall validates its words
 * against the live address space, so both ends must be real mappings. */
static u64 upage(void)
{
    long p = syscall_probe6(SYS_mmap, 0, PAGE_SIZE,
                            LNXRM_PROT_READ | LNXRM_PROT_WRITE, 0, (u64)-1, 0);
    K_EXPECT(p > 0);
    if (p <= 0) return 0;
    if (!map_in(p)) {
        syscall_probe(SYS_munmap, (u64)p, PAGE_SIZE, 0);
        K_EXPECT(false);
        return 0;
    }
    return (u64)p;
}

static void test_futex_requeue(void)
{
    K_EXPECT(current->mm->vmas == NULL);

    uword_a = upage();
    uword_b = upage();
    if (!uword_a || !uword_b) {
        if (uword_a) syscall_probe(SYS_munmap, uword_a, PAGE_SIZE, 0);
        if (uword_b) syscall_probe(SYS_munmap, uword_b, PAGE_SIZE, 0);
        return;
    }

    static struct task fake[3];
    memset(fake, 0, sizeof(fake));

    for (u32 i = 0; i < 3; i++) futex_test_enqueue(&fake[i], current->mm, uword_a);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_a), 3);

    /* ---- a partial requeue moves exactly the count it is given ---- */
    K_EXPECT_EQ(sys_futex(uword_a, LNXRM_FUTEX_REQUEUE, 0, 2, uword_b, 0), 0);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_a), 1);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_b), 2);

    /* ... and the rest go with the next one, keyed on the NEW word */
    K_EXPECT_EQ(sys_futex(uword_a, LNXRM_FUTEX_REQUEUE, 0, 8, uword_b, 0), 0);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_a), 0);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_b), 3);
    K_EXPECT(fake[0].futex_va == uword_b && fake[1].futex_va == uword_b &&
             fake[2].futex_va == uword_b);

    /* ---- CMP_REQUEUE refuses when the user word no longer says so ---- */
    K_EXPECT_EQ(sys_futex(uword_a, LNXRM_FUTEX_CMP_REQUEUE, 0, 1, uword_b, 0xdead),
                LNXRM_EAGAIN);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_b), 3);

    /* ---- ... and moves one when it does ---- */
    futex_cleanup(&fake[0]);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_b), 2);
    futex_test_enqueue(&fake[0], current->mm, uword_a);
    u64 pa_a = vmm_translate_in(current->mm->pml4, uword_a);
    K_EXPECT(pa_a != 0);
    *(u32 *)PHYS_TO_VIRT(pa_a) = 0x42;
    K_EXPECT_EQ(sys_futex(uword_a, LNXRM_FUTEX_CMP_REQUEUE, 0, 1, uword_b, 0x42), 0);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_a), 0);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_b), 3);

    /* ---- the refusals a caller can provoke move nobody ---- */
    K_EXPECT_EQ(sys_futex(uword_a, LNXRM_FUTEX_REQUEUE, 0, 1, uword_a, 0),
                LNXRM_EINVAL); /* same word: no "over there" to move to */
    K_EXPECT_EQ(sys_futex(uword_a + 1, LNXRM_FUTEX_REQUEUE, 0, 1, uword_b, 0),
                LNXRM_EINVAL); /* unaligned */
    K_EXPECT_EQ(sys_futex(0xdeadb000, LNXRM_FUTEX_REQUEUE, 0, 1, uword_b, 0),
                LNXRM_EFAULT);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_b), 3);

    /* ---- exit-time cleanup hashes the word the task sits on NOW ---- */
    for (u32 i = 0; i < 3; i++) futex_cleanup(&fake[i]);
    K_EXPECT_EQ(futex_test_waiters(current->mm, uword_b), 0);
    K_EXPECT(fake[0].futex_mm == NULL && fake[0].futex_va == 0);
    K_EXPECT(fake[2].futex_mm == NULL && fake[2].futex_va == 0);

    K_EXPECT_EQ(syscall_probe(SYS_munmap, uword_a, PAGE_SIZE, 0), 0);
    K_EXPECT_EQ(syscall_probe(SYS_munmap, uword_b, PAGE_SIZE, 0), 0);
    uword_a = uword_b = 0;
    K_EXPECT(current->mm->vmas == NULL);
}
KTEST("futex", KTEST_LATE, test_futex_requeue);
