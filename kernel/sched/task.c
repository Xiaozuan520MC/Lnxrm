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

/* Init's bring-up: build pid 1's address space and entry frame from an
 * image on disk.  The rest of process management lives next door (fork.c,
 * exec.c, exit.c, pid.c). */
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

/* The user-visible state numbering in <uapi/lnxrm_abi.h> is what `ps`
 * hands out; it must stay identical to the kernel's enum. */
LNXRM_STATIC_ASSERT((int)LNXRM_TS_RUNNABLE == (int)T_RUNNABLE &&
                        (int)LNXRM_TS_RUNNING == (int)T_RUNNING &&
                        (int)LNXRM_TS_SLEEPING == (int)T_SLEEPING &&
                        (int)LNXRM_TS_ZOMBIE == (int)T_ZOMBIE &&
                        (int)LNXRM_TS_STOPPED == (int)T_STOPPED,
                    "lnxrm_task_state must match enum task_state");


#include <internal/task_internal.h>
/* ================= first user process ================= */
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
    /* init has no argv beyond its path: publish both /proc descriptions
     * here, since spawn builds the entry frame directly instead of going
     * through exec_commit(). */
    memset(t->exe, 0, sizeof(t->exe));
    strncpy(t->exe, path, sizeof(t->exe) - 1);
    size_t pl = strlen(path);
    if (pl >= sizeof(t->cmdline) - 1) pl = sizeof(t->cmdline) - 1;
    memcpy(t->cmdline, path, pl);
    t->cmdline[pl] = 0;
    t->cmdline_len = (u32)(pl + 1);
    /* what kernel_spawn starts (init) runs as root. */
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

    u64 stack_top = exec_stack_top();
    if (user_stack_map(t->mm->pml4, stack_top) < 0) goto fail_res;

    /* Read both images, place them and map them -- the same helper
     * sys_execve() uses, so init and every execve'd program get the same
     * placement rule, the same overlap proof and the same auxiliary
     * vector.  elf_load*() fills frames through the high-half alias and an
     * explicit `t->mm->pml4` root, so CR3 need not point there yet -- and must
     * not: this runs as the idle task, whose own root is
     * master_pml4_phys(), so switching here would hold
     * CR3 != current->mm->pml4 across the whole load.  The switch moves down to
     * the first direct user-VA store. */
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

    /* Initial user stack: path string + argc/argv/NULL + auxv.  Direct
     * user-VA stores, so they need their own SMAP window -- and CR3 has
     * to name the new address space while they run.  The auxv describes
     * the MODULE, so it carries the module's own bias in AT_PHDR and the
     * interpreter's in AT_BASE. */
    vmm_switch_to(t->mm->pml4);
    u64 sp = stack_top - 256;
    u64 ac_sp = smap_enter();
    strcpy((char *)sp, path);
    u64 argp[2] = {sp, 0};
    /* argc + argv[0] + NULL + envp NULL + auxv 6 pairs + AT_NULL pair = 18 words */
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

    vmm_switch_to(master_pml4_phys());
    t->mm->brk_base = (void *)ALIGN_UP((uptr)t->mm->brk_base, PAGE_SIZE);
    t->mm->brk_cur = t->mm->brk_base;
    /* init's stack is the same 16 KiB window; record its low-watermark. */
    t->ustack_lo = stack_top - 0x4000;
    /* the spawn twin of sys_execve's refresh -- stack, restorer and
     * image, counted from the tables rather than added up by hand. */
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
    /* Whatever part of the quartet exists is dropped; each put is the same
     * last-reference rule the rest of the lifetime follows. */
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
