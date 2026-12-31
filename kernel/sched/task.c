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

#include <sys/sched.h>
#include <io.h>
#include <sys/vfs.h>
#include <console.h>
#include <framebuffer.h>
#include <mm/mm.h>
#include <mm/pagefault.h>
#include <elf.h>
#include <cpu.h>
#include <sys/ps2.h>
#include <sys/spinlock.h>

LNXRM_STATIC_ASSERT((int)LNXRM_TS_RUNNABLE == (int)T_RUNNABLE &&
                        (int)LNXRM_TS_RUNNING == (int)T_RUNNING &&
                        (int)LNXRM_TS_SLEEPING == (int)T_SLEEPING &&
                        (int)LNXRM_TS_ZOMBIE == (int)T_ZOMBIE &&
                        (int)LNXRM_TS_STOPPED == (int)T_STOPPED,
                    "lnxrm_task_state must match enum task_state");


#include <internal/task_internal.h>
int kernel_spawn(const char *path)
{
    struct task *t = task_alloc_slot();
    if (!t) return LNXRM_EFAIL;

    t->kstack = kstack_alloc();
    if (!t->kstack) {
        task_free_slot(t);
        return LNXRM_EFAIL;
    }
    t->kstack_top = t->kstack + KSTACK_SIZE;
    t->pid = next_pid();
    t->tgid = t->pid; /* a spawned program is its own thread group */
    strncpy(t->name, path, TASK_NAME_LEN - 1);
    memset(t->exe, 0, sizeof(t->exe));
    strncpy(t->exe, path, sizeof(t->exe) - 1);
    size_t pl = strlen(path);
    if (pl >= sizeof(t->cmdline) - 1) pl = sizeof(t->cmdline) - 1;
    memcpy(t->cmdline, path, pl);
    t->cmdline[pl] = 0;
    t->cmdline_len = (u32)(pl + 1);
    t->cred.kind = CRED_ROOT;
    t->cred.uid = CRED_UID_PRIV;
    t->cred.ruid = CRED_UID_PRIV;
    t->cred.suid = CRED_UID_PRIV;
    t->cred.gid = CRED_UID_PRIV;
    t->cred.rgid = CRED_UID_PRIV;
    t->cred.sgid = CRED_UID_PRIV;
    t->cred.umask = 022;
    t->state = T_EMBRYO;
    t->mm = mm_alloc();
    t->files = files_alloc();
    t->fs = fs_alloc();
    t->sig = sig_alloc();
    if (!t->mm || !t->files || !t->fs || !t->sig) goto fail_res;
    t->mm->pml4 = vmm_new_user_aspace();
    if (!t->mm->pml4) goto fail_res;
    { /* P2 KPTI: user-only CR3 root for the new image */
        extern bool g_pti_on;
        t->mm->uroot = vmm_new_uroot(t->mm->pml4);
        if (g_pti_on && !t->mm->uroot) goto fail_res;
    }

    u64 stack_top = exec_stack_top();
    if (user_stack_map(t->mm->pml4, stack_top) < 0) goto fail_res;

    struct exec_images im;
    memset(&im, 0, sizeof im);
    long ierr = exec_load_images(t->mm->pml4, path, &im);
    if (ierr < 0) {
        files_put(t->files);
        t->files = NULL;
        fs_put(t->fs);
        t->fs = NULL;
        sig_put(t->sig);
        t->sig = NULL;
        mm_put(t->mm);
        t->mm = NULL;
        kstack_free(t->kstack);
        task_free_slot(t);
        return ierr;
    }
    t->mm->brk_base = (void *)im.brk;
    t->mm->mmap_top = exec_mmap_top();

    { /* P1: first entry into this fresh space -- tag it. */
        extern void vmm_switch_to_pcid(u64 root, u16 pcid);
        vmm_switch_to_pcid(t->mm->pml4, t->mm->pcid);
    }
    u64 sp = stack_top - 256;
    u64 ac_sp = smap_enter();
    strcpy((char *)sp, path);
    u64 argp[2] = {sp, 0};
    u64 ap = sp - 18 * 8;
    ((u64 *)ap)[0] = 1;            /* argc */
    ((u64 *)ap)[1] = argp[0];      /* argv[0] */
    ((u64 *)ap)[2] = 0;            /* argv[1] NULL */
    ((u64 *)ap)[3] = 0;            /* envp NULL */
    ((u64 *)ap)[4] = LNXRM_AT_PHDR;
    ((u64 *)ap)[5] = im.ph.vaddr + im.pbias;
    ((u64 *)ap)[6] = LNXRM_AT_PHENT;
    ((u64 *)ap)[7] = im.ph.entsize;
    ((u64 *)ap)[8] = LNXRM_AT_PHNUM;
    ((u64 *)ap)[9] = im.ph.count;
    ((u64 *)ap)[10] = LNXRM_AT_PAGESZ;
    ((u64 *)ap)[11] = PAGE_SIZE;
    ((u64 *)ap)[12] = LNXRM_AT_ENTRY;
    ((u64 *)ap)[13] = im.entry;
    ((u64 *)ap)[14] = LNXRM_AT_BASE;
    ((u64 *)ap)[15] = im.ibias;
    ((u64 *)ap)[16] = LNXRM_AT_NULL;
    ((u64 *)ap)[17] = 0;
    smap_leave(ac_sp);

    vmm_switch_to(master_pml4_phys()); /* untagged: PCID 0, kernel only */
    t->mm->brk_base = (void *)ALIGN_UP((uptr)t->mm->brk_base, PAGE_SIZE);
    t->mm->brk_cur = t->mm->brk_base;
    t->ustack_lo = stack_top - 0x4000;
    t->mm->mem_pages = vmm_count_user_pages(t->mm->pml4);
    t->mm->mem_peak = t->mm->mem_pages;

    struct intr_frame *tf = (struct intr_frame *)(t->kstack_top - sizeof(struct intr_frame));
    memset(tf, 0, sizeof(*tf));
    tf->rip = im.start;
    tf->ussp = ap;
    tf->cs = 0x28 | 3;
    tf->usss = 0x20 | 3;
    tf->rflags = 0x202;
    t->tf = tf;

    u64 *area = (u64 *)((char *)tf - 7 * 8);
    memset(area, 0, 6 * 8);
    area[6] = (u64)glue_first;
    t->ctx.sp = (u64)area;

    t->cpu_id = -1;
    t->rq_cpu = -1;
    t->rq_next = NULL;
    t->state = T_RUNNABLE;
    runqueue_add(t);
    kprintf("[task] spawned pid=%u (%s) entry=%#lx sp=%#lx\n", t->pid, path, im.start, ap);
    return t->pid;

fail_res:
    if (t->sig) {
        sig_put(t->sig);
        t->sig = NULL;
    }
    if (t->files) {
        files_put(t->files);
        t->files = NULL;
    }
    if (t->fs) {
        fs_put(t->fs);
        t->fs = NULL;
    }
    if (t->mm) {
        mm_put(t->mm);
        t->mm = NULL;
    }
    kstack_free(t->kstack);
    task_free_slot(t);
    return LNXRM_ENOMEM;
}
