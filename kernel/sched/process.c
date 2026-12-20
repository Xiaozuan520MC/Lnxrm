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

/* Process resources: the address space (mm), the descriptor table (files) and
 * the working directory (fs).  They are separate objects so that a second
 * execution context can SHARE them instead of owning a copy; fork() duplicates
 * every one of them, clone(CLONE_*) shares them by bumping the reference
 * count.
 *
 * The whole lifetime is the reference count.  A task owns one reference and
 * nothing but the last put destroys an object:
 *
 *   fork    mm_dup()/files_dup()/fs_dup()  -- a fresh object, refcnt 1
 *   clone   ++refcnt                       -- the same object, two owners
 *   reap    mm_put()/files_put()/fs_put()  -- drop, free on the last one
 *
 * mm_put() is therefore the only place that destroys a page table, and
 * files_put() the only place that closes a descriptor table: a task that
 * exits stops using its resources at once (sys_exit) but they stay alive
 * until the zombie is reaped, which is what keeps a thread group's address
 * space valid while another thread still runs in it.
 *
 * Locking: the counts are atomic.  Corpus-wide serialization is deliberately
 * absent -- creating or dropping a resource touches nothing another CPU can
 * see except through the count, and the objects are private until published
 * by fork/clone returning. */
#include <sys/sched.h>
#include <sys/vfs.h>
#include <mm/mm.h>
#include <mm/vma.h>
#include <console.h> /* memset/strcpy */

/* ---- address space ---- */

struct mm_struct *mm_alloc(void)
{
    struct mm_struct *mm = kmalloc(sizeof(*mm));
    if (!mm) return NULL;
    memset(mm, 0, sizeof(*mm));
    mm->refcnt = 1;
    return mm;
}

struct mm_struct *mm_dup(const struct mm_struct *src)
{
    if (!src) return NULL;
    struct mm_struct *mm = mm_alloc();
    if (!mm) return NULL;

    /* brk is bookkeeping, not memory: the child starts with the same heap
     * window and its own account (measured from its own tables below). */
    mm->brk_base = src->brk_base;
    mm->brk_cur = src->brk_cur;
    mm->mmap_top = src->mmap_top;

    /* A task with no address space of its own (an idle parked on the kernel
     * master table) has nothing to copy: there is no user half at all. */
    if (!src->pml4) {
        mm->mem_pages = 0;
        mm->mem_peak = 0;
        return mm;
    }

    mm->pml4 = vmm_new_user_aspace();
    if (!mm->pml4) goto fail;
    if (dup_user_aspace(src->pml4, mm->pml4) < 0) {
        vmm_destroy_user_aspace(mm->pml4);
        mm->pml4 = 0;
        goto fail;
    }
    /* The tables are the authority on what is mapped: a fresh count, never a
     * copy of the parent's number (the two accounts move apart from here). */
    mm->mem_pages = vmm_count_user_pages(mm->pml4);
    mm->mem_peak = mm->mem_pages;
    return mm;

fail:
    kfree(mm);
    return NULL;
}

void mm_put(struct mm_struct *mm)
{
    if (!mm) return;
    if (__sync_sub_and_fetch(&mm->refcnt, 1) != 0) return;
    /* Last reference: the user half goes first (it owns frames and page
     * tables), then the VMA nodes (they own file references), then the
     * bookkeeping.  pml4 == 0 is an idle's kernel-table parking spot: the
     * master page table is not ours to destroy. */
    if (mm->pml4) vmm_destroy_user_aspace(mm->pml4);
    vma_free_list(mm->vmas);
    mm->vmas = NULL;
    kfree(mm);
}

/* ---- descriptor table ---- */

struct files_struct *files_alloc(void)
{
    struct files_struct *f = kmalloc(sizeof(*f));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    f->refcnt = 1;
    return f;
}

struct files_struct *files_dup(const struct files_struct *src)
{
    if (!src) return NULL;
    struct files_struct *f = files_alloc();
    if (!f) return NULL;
    memcpy(f->fds, src->fds, sizeof(f->fds));
    /* One reference per descriptor: closing either table closes its own
     * handle, and the file dies with the last one. */
    for (int i = 0; i < NR_FDS; i++)
        if (f->fds[i]) __sync_fetch_and_add(&f->fds[i]->refcnt, 1);
    return f;
}

void files_put(struct files_struct *files)
{
    if (!files) return;
    if (__sync_sub_and_fetch(&files->refcnt, 1) != 0) return;
    /* sys_exit already closed what it owned; a table reached here with live
     * descriptors belongs to a task that died without one (a fault on the
     * kernel side), so closing them is the same sweep, not a second policy. */
    files_close_all(files);
    kfree(files);
}

/* ---- working directory ---- */

struct fs_struct *fs_alloc(void)
{
    struct fs_struct *fs = kmalloc(sizeof(*fs));
    if (!fs) return NULL;
    memset(fs, 0, sizeof(*fs));
    fs->refcnt = 1;
    fs->cwd[0] = '/';
    fs->cwd[1] = 0;
    return fs;
}

struct fs_struct *fs_dup(const struct fs_struct *src)
{
    if (!src) return NULL;
    struct fs_struct *fs = fs_alloc();
    if (!fs) return NULL;
    strcpy(fs->cwd, src->cwd);
    return fs;
}

void fs_put(struct fs_struct *fs)
{
    if (!fs) return;
    if (__sync_sub_and_fetch(&fs->refcnt, 1) != 0) return;
    kfree(fs);
}

/* ---- signal dispositions (process-wide) ---- */

struct sighand *sig_alloc(void)
{
    struct sighand *s = kmalloc(sizeof(*s));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    s->refcnt = 1;
    return s;
}

struct sighand *sig_dup(const struct sighand *src)
{
    if (!src) return NULL;
    struct sighand *s = sig_alloc();
    if (!s) return NULL;
    memcpy(s->handlers, src->handlers, sizeof(s->handlers));
    memcpy(s->masks, src->masks, sizeof(s->masks));
    /* A forked child starts with no pending signal of its own; a shared
     * sighand (CLONE_SIGHAND) never goes through here. */
    s->pending = 0;
    return s;
}

void sig_put(struct sighand *sig)
{
    if (!sig) return;
    if (__sync_sub_and_fetch(&sig->refcnt, 1) != 0) return;
    kfree(sig);
}

/* ---- kernel stacks with a guard page ----
 *
 * Every stack is 32 KiB of RAM behind one UNMAPPED page, so the first store
 * past the bottom takes a #PF on the guard -- and #DF (IST1, arch/x86_64/cpu.c)
 * still has a stack to report it from.  Without the guard an overflow walks
 * into whatever the heap put next door and surfaces later, somewhere else,
 * as corruption.
 *
 * The window is two 2 MiB PD slots of the high-half alias (144..145), split
 * into 36 KiB slots: 8 frames of stack behind 1 page of hole, 116 slots --
 * comfortably more than NR_TASKS (64).  The guard is created by mapping a
 * frame there (which splits the PD entry) and then taking it away again, so
 * the hole costs one frame for the duration of the setup, not for the life
 * of the slot. */
#define KSTACK_SLOT_SIZE ((u64)KSTACK_SIZE + PAGE_SIZE)
#define KSTACK_SLOTS     (2 * 0x200000UL / KSTACK_SLOT_SIZE)
#define KSTACK_PAGES     (KSTACK_SIZE / PAGE_SIZE)

static u64 kstack_bits[(KSTACK_SLOTS + 63) / 64];

char *kstack_alloc(void)
{
    int slot = -1;
    for (int i = 0; i < (int)KSTACK_SLOTS; i++) {
        u64 bit = 1ULL << (i & 63);
        if (__sync_fetch_and_or(&kstack_bits[i >> 6], bit) & bit) continue;
        slot = i;
        break;
    }
    if (slot < 0) return NULL;

    u64 base = KSTACK_VMA + (u64)slot * KSTACK_SLOT_SIZE;
    u64 g = pmm_alloc();
    if (!g) goto fail;
    /* map then unmap: the map is what splits the 2 MiB entry into a 4 KiB
     * page table, the unmap is what leaves the hole. */
    vmm_map_kernel_page(base, g, PG_P | PG_W | PG_NX);
    vmm_unmap_kernel_page(base);
    pmm_free(g);

    for (int p = 1; p <= (int)KSTACK_PAGES; p++) {
        u64 pa = pmm_alloc();
        if (!pa) {
            for (int q = 1; q < p; q++) {
                u64 old = vmm_unmap_kernel_page(base + (u64)q * PAGE_SIZE);
                if (old) pmm_free(old);
            }
            goto fail;
        }
        vmm_map_kernel_page(base + (u64)p * PAGE_SIZE, pa, PG_P | PG_W);
    }
    return (char *)(base + PAGE_SIZE);

fail:
    __sync_fetch_and_and(&kstack_bits[slot >> 6], ~(1ULL << (slot & 63)));
    return NULL;
}

void kstack_free(char *ks)
{
    if (!ks) return;
    u64 base = (u64)ks - PAGE_SIZE;
    if (base < KSTACK_VMA) return; /* not one of ours (idle never has one) */
    for (u64 p = 0; p <= KSTACK_PAGES; p++) {
        u64 pa = vmm_unmap_kernel_page(base + p * PAGE_SIZE);
        if (pa) pmm_free(pa);
    }
    int i = (int)((base - KSTACK_VMA) / KSTACK_SLOT_SIZE);
    if (i >= 0 && i < (int)KSTACK_SLOTS)
        __sync_fetch_and_and(&kstack_bits[i >> 6], ~(1ULL << (i & 63)));
}

/* A dying task keeps running after it turns into a zombie: sys_exit sets
 * T_ZOMBIE, calls schedule() and is only switched away inside swtch().  The
 * outgoing cpu_id is cleared by the INCOMING side (switch_finish()), so
 * "cpu_id == -1" is the one signal that the switch has completed and this
 * stack is genuinely idle.  Freeing before that handshake is what produced
 * the observed #DF: vmm_switch_to's ret landing on an rsp inside a stack
 * pmm_free() had already recycled.  The wait is a handful of instructions on
 * the other CPU; on the (impossible) timeout, leak rather than pull a live
 * stack out from under it. */
void kstack_free_off_cpu(struct task *t)
{
    if (!t || !t->kstack) return;
    for (u64 spins = 0; spins < 10000000ULL; spins++) {
        if (__atomic_load_n(&t->cpu_id, __ATOMIC_ACQUIRE) == (u32)-1) {
            kstack_free(t->kstack);
            return;
        }
        __asm__ volatile("pause");
    }
    kprintf("[sched] pid %u stuck on cpu %u; leaking its kernel stack\n",
            t->pid, t->cpu_id);
}
