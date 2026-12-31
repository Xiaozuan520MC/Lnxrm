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
#include <sys/vfs.h>
#include <mm/mm.h>
#include <mm/vma.h>
#include <console.h> /* memset/strcpy */


struct mm_struct *mm_alloc(void)
{
    struct mm_struct *mm = kmalloc(sizeof(*mm));
    if (!mm) return NULL;
    memset(mm, 0, sizeof(*mm));
    mm->refcnt = 1;
    { /* P1: tag this address space so switches keep other pcids warm. */
        extern bool g_pcid_on;
        extern u16 pcid_alloc(void);
        mm->pcid = g_pcid_on ? pcid_alloc() : 0;
    }
    return mm;
}

struct mm_struct *mm_dup(const struct mm_struct *src)
{
    if (!src) return NULL;
    struct mm_struct *mm = mm_alloc();
    if (!mm) return NULL;

    mm->brk_base = src->brk_base;
    mm->brk_cur = src->brk_cur;
    mm->mmap_top = src->mmap_top;

    if (!src->pml4) {
        mm->mem_pages = 0;
        mm->mem_peak = 0;
        return mm;
    }

    mm->pml4 = vmm_new_user_aspace();
    if (!mm->pml4) goto fail;
    { /* P2 KPTI: user-only CR3 root for the child */
        extern bool g_pti_on;
        mm->uroot = vmm_new_uroot(mm->pml4);
        if (g_pti_on && !mm->uroot) {
            vmm_destroy_user_aspace(mm, mm->pml4);
            mm->pml4 = 0;
            goto fail;
        }
    }
    if (dup_user_aspace(src->pml4, mm->pml4) < 0) {
        vmm_destroy_user_aspace(mm, mm->pml4);
        mm->pml4 = 0;
        goto fail;
    }
    vmm_uroot_sync(mm); /* dup_user_aspace moved the USER_SLOT anchor */
    mm->mem_pages = vmm_count_user_pages(mm->pml4);
    mm->mem_peak = mm->mem_pages;
    return mm;

fail:
    kfree(mm);
    return NULL;
}

/* Drop one reference.  The last drop tears the space down, but only after
 * the vmas are unlinked from rmap: a swapper walking the anon_vma list can
 * still take a reference while the vmas are linked, and that reference owns
 * the teardown instead. */
void mm_put(struct mm_struct *mm)
{
    if (!mm) return;
    if (__sync_sub_and_fetch(&mm->refcnt, 1) != 0) return;
    vma_free_list(mm->vmas);
    mm->vmas = NULL;
    if (__atomic_load_n(&mm->refcnt, __ATOMIC_ACQUIRE) != 0) return;
    if (mm->pml4) {
        vmm_destroy_user_aspace(mm, mm->pml4);
        mm->pml4 = 0;
    }
    if (mm->pcid) {
        /* P1: drop every stale translation for this tag on every cpu before
         * the tag may be handed to a new mm (sync broadcast, see tlb.c). */
        extern void tlb_flush_pcid_all_cpus(u16 pcid);
        extern void pcid_free(u16 p);
        tlb_flush_pcid_all_cpus(mm->pcid);
        pcid_free(mm->pcid);
        mm->pcid = 0;
    }
    kfree(mm);
}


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
    for (int i = 0; i < NR_FDS; i++)
        if (f->fds[i]) __sync_fetch_and_add(&f->fds[i]->refcnt, 1);
    return f;
}

void files_put(struct files_struct *files)
{
    if (!files) return;
    if (__sync_sub_and_fetch(&files->refcnt, 1) != 0) return;
    files_close_all(files);
    kfree(files);
}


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
    s->pending = 0;
    return s;
}

void sig_put(struct sighand *sig)
{
    if (!sig) return;
    if (__sync_sub_and_fetch(&sig->refcnt, 1) != 0) return;
    kfree(sig);
}

/* ---- kernel stacks with a guard page */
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
