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

#include <mm/mm.h>
#include <mm/swapfile.h>
#include <boot.h>
#include <console.h>
#include <framebuffer.h>
#include <cpu.h>
#include <sys/sched.h> /* current: dup_user_aspace's live-parent check */

#define PD_M   0x52000UL /* identity 0..1 GiB, 2 MiB pages (entry64.S PDPT_M[0]) */
#define PD_M2  0x57000UL /* identity 1..2 GiB, 2 MiB pages (entry64.S PDPT_M[1]) */
#define PD_HI  0x54000UL /* keep in sync with entry64.S */
#define PD_HI2 0x58000UL /* high-half alias of 1..2 GiB (entry64.S PDPT_HI[511]) */
#define ACPI_SCRATCH_PD 108 /* ACPI_SCRATCH_VA in sys/acpi.h — keep in sync */

#define USER_SLOT  255

/* P2 KPTI: user page tables carry only the user subtree plus a tiny
 * trampoline window, so kernel memory is unreachable from ring 3 even
 * through stale TLB entries.  g_pti_on defaults on; "nopti"/"pti=off"
 * (main.c) forces the legacy single-CR3 path. */
bool g_pti_on = true;
static u64 tramp_pdpt_phys, tramp_pd_phys;

/* cpu.c private arrays the CPU reads through the LIVE page tables on every
 * ring3<->ring0 door (IDT gate fetch, GDT descriptor fetch, TSS rsp0/ist
 * fetch), so they must be mapped in the user CR3 too.  Exported as
 * address/size pairs to keep the struct types private to cpu.c. */
extern char *const idt_va;
extern const u64 idt_bytes;
extern char *const gdt_tab_va;
extern const u64 gdt_tab_bytes;
extern char *const df_istack_va;
extern const u64 df_istack_bytes;

extern u8 entry_tramp[MAX_CPUS][4096]; /* smp_percpu.c: per-cpu trampoline stack */
extern u8 __pti_text_start[], __pti_text_end[]; /* kernel.ld */
extern u8 __boot_stack_top[];

static u64 pml4_phys = 0x50000UL;
static u64 heap_phys, heap_size;

void vmm_heap_region(u64 *phys_out, u64 *size_out)
{
    *phys_out = heap_phys;
    *size_out = heap_size;
}

u64 master_pml4_phys(void)
{ return pml4_phys; }

void kheap_place(u64 *region_top, u64 size)
{
    /* called from pmm_init BEFORE the buddy exists: reserve from the top */
    u64 top = ALIGN_DOWN(*region_top, PAGE_SIZE);
    heap_phys = ALIGN_DOWN(top - size, PAGE_SIZE);
    heap_size = size;
    *region_top = heap_phys;
}

static inline u64 *ptable_ptr(u64 pa)
{ return (u64 *)PHYS_TO_VIRT(pa); }

static void flush_current_as(u64 root, u64 va)
{
    u64 cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    /* P1: with PCID the live CR3 carries the pcid in bits [11:0]; compare
     * only the root, or every flush after a tagged switch is skipped. */
    if ((cr3 & ~0xFFFULL) != root) return;
    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
}

static u64 ensure_table(u64 *parent, u64 idx, u64 extra_flags)
{
    if (parent[idx] & PG_P) return parent[idx] & ~0xfffUL;
    u64 t = pmm_alloc();
    if (!t) return 0; /* out of frames is the caller's problem, not fatal */
    memset(ptable_ptr(t), 0, PAGE_SIZE);
    parent[idx] = t | PG_P | PG_W | extra_flags;
    return t;
}

int vmm_map_user(u64 root, u64 va, u64 pa, bool writable, bool user, bool exec)
{
    if (va < USER_BASE || va >= USER_MAX_VMA || (va & 0xfff)) return LNXRM_EFAIL;
    u64 i4 = (va >> 39) & 511, i3 = (va >> 30) & 511;
    u64 i2 = (va >> 21) & 511, i1 = (va >> 12) & 511;
    u64 uf = user ? PG_U : 0;

    u64 *pml4 = ptable_ptr(root);
    u64 pdpt_pa = ensure_table(pml4, i4, PG_U);
    if (!pdpt_pa) return LNXRM_ENOMEM;
    u64 *pdpt = ptable_ptr(pdpt_pa);
    u64 pd_pa = ensure_table(pdpt, i3, PG_U);
    if (!pd_pa) return LNXRM_ENOMEM;
    u64 *pd = ptable_ptr(pd_pa);
    u64 pt_pa = ensure_table(pd, i2, PG_U);
    if (!pt_pa) return LNXRM_ENOMEM;
    u64 *pt = ptable_ptr(pt_pa);

    /* P2: this call may create the mm's user subtree anchor (pml4[255]) --
     * mirror it into the user CR3 or ring 3 would fault on the new pages. */
    if (g_pti_on && i4 == USER_SLOT) {
        struct mm_struct *m = current ? current->mm : NULL;
        if (m && m->pml4 == root) vmm_uroot_sync(m);
    }

    /* the walk may reuse tables someone built for another page: a protection
     * fault (U=0 / NX=1 on an upper level) must not survive this call */
    u64 *chain[3] = {&pml4[i4], &pdpt[i3], &pd[i2]};
    for (int lvl = 0; lvl < 3; lvl++) {
        if (user && !(*chain[lvl] & PG_U)) *chain[lvl] |= PG_U;
        if (exec && (*chain[lvl] & PG_NX)) *chain[lvl] &= ~PG_NX;
    }

    if (pt[i1] & PG_P) {
        u64 nf = pt[i1] | uf;
        if (writable && !(nf & PG_COW)) nf |= PG_W;
        if (exec) nf &= ~PG_NX;
        pt[i1] = nf;
    } else {
        if (!pa) return LNXRM_EFAIL;
        pt[i1] = pa | PG_P | (writable ? PG_W : 0) | uf | (exec ? 0 : PG_NX);
    }
#ifdef VMM_TRACE_PTE
    kprintf("[pte] map root=%#lx va=%#lx -> %#lx\n",
            (unsigned long)root, (unsigned long)va,
            (unsigned long)pt[i1]);
#endif
    flush_current_as(root, va);
    return 0;
}

static int walk(u64 root, u64 va, u64 **pte_out, u64 *big_buf)
{
    u64 i4 = (va >> 39) & 511, i3 = (va >> 30) & 511;
    u64 i2 = (va >> 21) & 511, i1 = (va >> 12) & 511;
    u64 *pml4 = ptable_ptr(root);
    if (!(pml4[i4] & PG_P)) return LNXRM_EFAIL;
    u64 *pdpt = ptable_ptr(pml4[i4] & ~0xfff);
    if (!(pdpt[i3] & PG_P)) return LNXRM_EFAIL;
    u64 *pd = ptable_ptr(pdpt[i3] & ~0xfff);
    if (!(pd[i2] & PG_P)) return LNXRM_EFAIL;
    if (pd[i2] & PG_PS) {
        *big_buf = pd[i2]; /* caller only reads the phys bits */
        *pte_out = big_buf;
        return 1; /* 2 MiB leaf */
    }
    *pte_out = &ptable_ptr(pd[i2] & ~0xfff)[i1];
    return 0;
}

u64 vmm_translate_in(u64 root, u64 va)
{
    u64 *pte;
    u64 big_buf;
    int r = walk(root, va, &pte, &big_buf);
    if (r < 0 || !(*pte & PG_P)) return 0;
    if (r == 1) /* 2 MiB large page */
        return (*pte & PTE_PA_MASK) | (va & 0x1fffff);
    return (*pte & PTE_PA_MASK) | (va & 0xfff);
}

bool vmm_writable_in(u64 root, u64 va)
{
    u64 *pte;
    u64 big_buf;
    int r = walk(root, va, &pte, &big_buf);
    if (r < 0) return false;
    return (*pte & (PG_P | PG_W)) == (PG_P | PG_W);
}

u64 vmm_user_pte(u64 root, u64 va)
{
    u64 *pte;
    u64 big_buf;
    int r = walk(root, va, &pte, &big_buf);
    if (r < 0 || r == 1 || !(*pte & PG_P)) return 0;
    return *pte;
}

int vmm_user_pte_write(u64 root, u64 va, u64 pte)
{
    u64 *slot;
    u64 big_buf;
    int r = walk(root, va, &slot, &big_buf);
    if (r < 0 || r == 1 || !(*slot & PG_P)) return LNXRM_EFAIL;
    *slot = pte;
    flush_current_as(root, va);
    return 0;
}

u64 vmm_user_pte_raw(u64 root, u64 va)
{
    u64 *slot;
    u64 big_buf;
    int r = walk(root, va, &slot, &big_buf);
    if (r < 0) return 0;
    return *slot;
}

int vmm_user_pte_store(u64 root, u64 va, u64 val)
{
    u64 *slot;
    u64 big_buf;
    int r = walk(root, va, &slot, &big_buf);
    if (r < 0 || r == 1) return LNXRM_EFAIL;
    *slot = val;
    flush_current_as(root, va);
    return 0;
}

u64 vmm_unmap_user(u64 root, u64 va)
{
    u64 *pte;
    u64 big_buf;
    int r = walk(root, va, &pte, &big_buf);
    if (r < 0 || !(*pte & PG_P)) return 0;
    u64 pa, old;
    if (r == 1) {
        u64 i4 = (va >> 39) & 511, i3 = (va >> 30) & 511;
        u64 i2 = (va >> 21) & 511;
        u64 *pd = ptable_ptr(ptable_ptr(ptable_ptr(root)[i4] & ~0xfff)[i3] & ~0xfff);
        pa = pd[i2] & PTE_PA_MASK;
        old = pd[i2];
        pd[i2] = 0;
    } else {
        old = *pte;
        pa = old & PTE_PA_MASK;
        *pte = 0;
    }
#ifdef VMM_TRACE_PTE
    kprintf("[pte] unmap root=%#lx va=%#lx old=%#lx\n",
            (unsigned long)root, (unsigned long)va, (unsigned long)old);
#endif
    flush_current_as(root, va);
    if (r != 1) {
        struct page *mp = pmm_page(pa);
        if (mp && mp->mapping && mp->mapcount)
            __atomic_fetch_sub(&mp->mapcount, 1, __ATOMIC_RELAXED);
    }
    return pa;
}

bool vmm_is_user_range(u64 lo, u64 hi)
{ return lo >= USER_BASE && hi <= USER_MAX_VMA && lo < hi; }

void vmm_reclaim_empty_tables(u64 root, u64 va)
{
    u64 i4 = (va >> 39) & 511, i3 = (va >> 30) & 511, i2 = (va >> 21) & 511;
    if (i4 != USER_SLOT) return; /* kernel range: no tables to unwind here */

    u64 *p4 = ptable_ptr(root);
    if (!(p4[i4] & PG_P)) return;
    u64 *p3 = ptable_ptr(p4[i4] & ~0xfff);
    if (!(p3[i3] & PG_P)) return;
    u64 *p2 = ptable_ptr(p3[i3] & ~0xfff);
    if (p2[i2] & PG_PS) return; /* 2 MiB leaf: not built by vmm_map_user */
    u64 *p1 = ptable_ptr(p2[i2] & ~0xfff);

    for (int i = 0; i < 512; i++)
        if (p1[i] & PG_P) return; /* still someone's page */
    pmm_free(p2[i2] & ~0xfff);
    p2[i2] = 0;

    for (int i = 0; i < 512; i++)
        if (p2[i] & PG_P) return;
    pmm_free(p3[i3] & ~0xfff);
    p3[i3] = 0;

    for (int i = 0; i < 512; i++)
        if (p3[i] & PG_P) return;
    pmm_free(p4[i4] & ~0xfff);
    p4[i4] = 0;
    /* P2: the user CR3's subtree anchor must follow the kernel root's */
    if (g_pti_on) {
        struct mm_struct *m = current ? current->mm : NULL;
        if (m && m->pml4 == root) vmm_uroot_sync(m);
    }

    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
}

void vmm_switch_to(u64 root)
{ __asm__ volatile("mov %0, %%cr3" ::"r"(root) : "memory"); }

/* P1: same switch, tagged.  CR3[11:0] = pcid keeps the other address
 * spaces' translations alive across the switch; bit63 (NOCRIT) stays 0 so
 * this PCID's non-global entries are invalidated as before. */
void vmm_switch_to_pcid(u64 root, u16 pcid)
{
    /* P2: kernel side keeps the plain tag (1..0x3FF); the user half of the
     * number space (bit11 set) belongs to PTI's user CR3. */
    u64 v = root | (pcid & 0x3FFu);
    __asm__ volatile("mov %0, %%cr3" ::"r"(v) : "memory");
}

/* INVPCID.type=1: drop every translation tagged with `pcid` on THIS cpu
 * (non-global only).  Requires INVPCID; only called when PCID is live.
 * Hand-assembled (66 0F 38 82 /r): rax=type 1, (%rsi)=descriptor {pcid,0}. */
void invpcid_single_context(u64 pcid)
{
    u64 d[2] = { pcid & 0xFFFULL, 0 };
    __asm__ volatile("mov $1, %%rax\n\t"
                     ".byte 0x66, 0x0f, 0x38, 0x82, 0x06"
                     :: "S"(d) : "rax", "memory");
}

/* P2: INVPCID.type=2 -- drop every non-global translation on this cpu no
 * matter which PCID tagged it.  PTI's user-CR3 tags make CR3-reload flushes
 * insufficient (they only clear the live tag). */
void invpcid_all_non_global(void)
{
    u64 d[2] = { 0, 0 };
    __asm__ volatile("mov $2, %%rax\n\t"
                     ".byte 0x66, 0x0f, 0x38, 0x82, 0x06"
                     :: "S"(d) : "rax", "memory");
}

/* ---- P1 pcid allocator: sequential 1..0x3FF, bit11 (the P2 user-tag bit)
 * never set.  Kernel side uses the plain tag; PTI uses tag|0x800 for the
 * user CR3, so an mm owns two adjacent TLB namespaces under one pcid.
 * Freed pcids go back to the free list only after every cpu has executed
 * INVPCID.type1 for them (see mm_put -> tlb_flush_pcid_all_cpus). */
#define PCID_MAX 0x3FFu
static u16 pcid_next = 1;
static u16 pcid_free_stack[PCID_MAX];
static u32 pcid_free_n;
static spinlock_t pcid_lock = SPINLOCK_INIT;

u16 pcid_alloc(void)
{
    u64 fl;
    spin_lock_irqsave(&pcid_lock, &fl);
    u16 p;
    if (pcid_free_n) {
        p = pcid_free_stack[--pcid_free_n];
    } else if (pcid_next <= PCID_MAX) {
        p = pcid_next++;
    } else {
        spin_unlock_irqrestore(&pcid_lock, fl);
        return 0; /* exhausted: caller falls back to PCID 0 (legacy flush) */
    }
    spin_unlock_irqrestore(&pcid_lock, fl);
    return p;
}

void pcid_free(u16 p)
{
    if (!p) return;
    u64 fl;
    spin_lock_irqsave(&pcid_lock, &fl);
    if (pcid_free_n < PCID_MAX) pcid_free_stack[pcid_free_n++] = p;
    spin_unlock_irqrestore(&pcid_lock, fl);
}

/* ---- P2 KPTI trampoline ----
 *
 * On every ring3<->ring0 door the CPU itself walks the LIVE page tables to
 * fetch the IDT gate, the GDT descriptors and the TSS (rsp0/ist) -- and on
 * entry it must be able to execute the stub and touch the trampoline stack
 * BEFORE the kernel CR3 is loaded.  So the user CR3 maps: IDT, GDT/TSS,
 * per-cpu data, DF stack, trampoline stacks and the entry stubs -- all
 * supervisor-only (U=0), nothing else of the kernel. */

static void pti_map_range(u64 lo, u64 hi, bool nx)
{
    lo &= ~0xfffULL;
    hi = ALIGN_UP(hi, PAGE_SIZE);
    volatile u64 *pd = ptable_ptr(tramp_pd_phys);

    for (u64 va = lo; va < hi; va += PAGE_SIZE) {
        u64 i2 = (va >> 21) & 511;
        if (!(pd[i2] & PG_P)) {
            u64 pt = pmm_alloc();
            if (!pt) panic("pti: no frame for trampoline PT");
            memset(ptable_ptr(pt), 0, PAGE_SIZE);
            pd[i2] = pt | PG_P | PG_W;
        }
        u64 pa = vmm_translate_in(master_pml4_phys(), va);
        if (!pa) panic("pti: no kernel mapping for va %#lx", va);
        /* U=0: ring 3 faults on any explicit access; only the CPU's
         * implicit CPL0 fetches and the entry stubs ever touch these. */
        ptable_ptr(pd[i2] & ~0xfffULL)[(va >> 12) & 511] =
            pa | PG_P | PG_W | (nx ? PG_NX : 0);
    }
}

/* PG_G survives CR3 writes (and INVPCID type2), so a global kernel entry
 * could be served under the user CR3/PCID.  Clear G from every kernel
 * mapping once; later splits inherit the cleared dflags.  Runs before any
 * AP exists, so only the BSP's TLB could hold G entries and PGE is off
 * (the bit was inert anyway) -- no TLB dance needed. */
static void pti_sweep_global(void)
{
    static const u64 dirs[] = { PD_M, PD_M2, PD_HI, PD_HI2 };
    for (u32 d = 0; d < 4; d++) {
        u64 *pd = ptable_ptr(dirs[d]);
        for (int i = 0; i < 512; i++) {
            if (!(pd[i] & PG_P)) continue;
            if (pd[i] & PG_PS) {
                pd[i] &= ~PG_G;
                continue;
            }
            u64 *pt = ptable_ptr(pd[i] & ~0xfffULL);
            for (int j = 0; j < 512; j++)
                if (pt[j] & PG_P) pt[j] &= ~PG_G;
        }
    }
}

/* Per-cpu TSS/entry-stack fixup: TSS.rsp0 parks on the trampoline stack for
 * the life of the cpu (the per-task stack moves to cur_kstack_top). */
void pti_cpu_init(u32 cpu)
{
    if (!g_pti_on || cpu >= MAX_CPUS) return;
    tss_set_rsp0(0); /* PTI on: tss_set_rsp0 ignores the arg, see cpu.c */
}

void pti_init(void)
{
    if (!g_pti_on) {
        kprintf("[pti] off (cmdline)\n");
        return;
    }
    tramp_pdpt_phys = pmm_alloc();
    tramp_pd_phys = pmm_alloc();
    if (!tramp_pdpt_phys || !tramp_pd_phys)
        panic("pti: no frames for trampoline tables");
    memset(ptable_ptr(tramp_pdpt_phys), 0, PAGE_SIZE);
    memset(ptable_ptr(tramp_pd_phys), 0, PAGE_SIZE);
    /* trampoline VAs live in PDPT_HI slot 510: 0xffffffff8xxxxxxx */
    ptable_ptr(tramp_pdpt_phys)[510] = tramp_pd_phys | PG_P | PG_W;

    pti_map_range((u64)idt_va, (u64)idt_va + idt_bytes, true);
    pti_map_range((u64)gdt_tab_va, (u64)gdt_tab_va + gdt_tab_bytes, true);
    pti_map_range((u64)df_istack_va, (u64)df_istack_va + df_istack_bytes, true);
    pti_map_range((u64)cpu_table, (u64)cpu_table + MAX_CPUS * CPU_DATA_SIZE,
                  true);
    pti_map_range((u64)entry_tramp,
                  (u64)entry_tramp + MAX_CPUS * sizeof(entry_tramp[0]), true);
    pti_map_range((u64)__pti_text_start, (u64)__pti_text_end, false);

    pti_sweep_global();

    /* BSP preset: interrupts before the first switch_to are ring0-only
     * (the entry macro tests cs&3), but keep the slots sane; the APs stay
     * 0 -- ring 3 is unreachable on them before a switch_to fills these. */
    pti_cpu_init(0);
    cpu_table[0].pti_kcr3 = master_pml4_phys(); /* untagged: PCID not up yet */
    cpu_table[0].cur_kstack_top = (u64)__boot_stack_top;

    kprintf("[pti] on: tramp pdpt=%#lx pd=%#lx, kernel PG_G swept\n",
            tramp_pdpt_phys, tramp_pd_phys);
}

u64 vmm_new_uroot(u64 root)
{
    if (!g_pti_on) return 0;
    u64 u = pmm_alloc();
    if (!u) return 0;
    memset(ptable_ptr(u), 0, PAGE_SIZE);
    /* [255] mirrors the kernel root's user subtree (kept in step by
     * vmm_uroot_sync); [511] is the shared global trampoline PDPT. */
    ptable_ptr(u)[USER_SLOT] = ptable_ptr(root)[USER_SLOT];
    ptable_ptr(u)[511] = tramp_pdpt_phys | PG_P | PG_W;
    return u;
}

void vmm_uroot_sync(struct mm_struct *mm)
{
    if (!g_pti_on || !mm || !mm->uroot || !mm->pml4) return;
    ptable_ptr(mm->uroot)[USER_SLOT] = ptable_ptr(mm->pml4)[USER_SLOT];
}

/* P2: (re)fill THIS cpu's PTI CR3 slots for task t.  Called from switch_to
 * and from exec_commit -- exec rebuilds the address space in place, so the
 * slots would otherwise keep naming the just-freed roots. */
void pti_refresh_current(struct task *t)
{
    struct cpu_info *ci = this_cpu_data();
    extern bool g_pcid_on;
    if (!ci) return;
    if (g_pti_on && t && t->mm && t->mm->uroot) {
        u64 nocrit = g_pcid_on ? (1ULL << 63) : 0;
        ci->pti_kcr3 = t->mm->pml4 | (g_pcid_on ? t->mm->pcid : 0) | nocrit;
        ci->pti_ucr3 = t->mm->uroot |
                       (g_pcid_on ? ((t->mm->pcid & 0x3FF) | 0x800) : 0) | nocrit;
        vmm_uroot_sync(t->mm);
    } else {
        ci->pti_kcr3 = 0;
        ci->pti_ucr3 = 0;
    }
}

u64 vmm_new_user_aspace(void)
{
    u64 root = pmm_alloc();
    if (!root) return 0; /* fork/exec must fail, not stop the machine */
    memset(ptable_ptr(root), 0, PAGE_SIZE);
    for (int i = 0; i < 512; i++)
        if (i != USER_SLOT) ptable_ptr(root)[i] = ptable_ptr(pml4_phys)[i];
    return root;
}

/* Teardown runs under the mm's pt_lock: kswapd's swap_out and every other
 * PTE writer take the same lock, so table pages cannot be freed under a
 * concurrent store. */
void vmm_destroy_user_aspace(struct mm_struct *mm, u64 root)
{
    u64 fl;
    spin_lock_irqsave(&mm->pt_lock, &fl);
    u64 *pml4 = ptable_ptr(root);
    for (int i4 = 0; i4 < 512; i4++) {
        if (!(pml4[i4] & PG_P) || i4 == 0 || i4 == 511) continue;
        u64 *pdpt = ptable_ptr(pml4[i4] & ~0xfff);
        for (int i3 = 0; i3 < 512; i3++) {
            if (!(pdpt[i3] & PG_P)) continue;
            u64 *pd = ptable_ptr(pdpt[i3] & ~0xfff);
            for (int i2 = 0; i2 < 512; i2++) {
                if (!(pd[i2] & PG_P)) continue;
                if (pd[i2] & PG_PS) {
                    pmm_free_order(pd[i2] & PTE_PA_MASK, 9);
                    continue;
                }
                u64 *pt = ptable_ptr(pd[i2] & ~0xfff);
                for (int i1 = 0; i1 < 512; i1++) {
                    if (pt[i1] & PG_P) {
                        if (!(pt[i1] & PG_DEV)) {
                            u64 pa = pt[i1] & PTE_PA_MASK;
                            struct page *mp = pmm_page(pa);
                            if (mp && (mp->flags & PG_anon)) lru_del(pa);
                            pmm_free(pa);
                        }
                    } else if (swap_pte_is_entry(pt[i1])) {
                        swap_pte_release(pt[i1]);
                    }
                }
                pmm_free(pd[i2] & ~0xfff);
            }
            pmm_free(pdpt[i3] & ~0xfff);
        }
        pmm_free(pml4[i4] & ~0xfff);
    }
    pmm_free(root);
    /* P2: the user-only root dies with the kernel root it mirrors.  Callers
     * tearing down a root that is NOT mm->pml4 (exec rebuild) manage the
     * uroot themselves. */
    if (root == mm->pml4 && mm->uroot) {
        pmm_free(mm->uroot);
        mm->uroot = 0;
    }
    spin_unlock_irqrestore(&mm->pt_lock, fl);
}

extern void load_cr3(u64);

/* ---- W^X for the kernel image */

extern char __kernel_start[], __text_end[], __rodata_end[], __bss_end[];

static u64 wx_pte_flags(u64 pa)
{
    u64 lo = VIRT_TO_PHYS((uptr)__kernel_start);
    u64 text_end = VIRT_TO_PHYS((uptr)__text_end);
    u64 rodata_end = VIRT_TO_PHYS((uptr)__rodata_end);
    u64 hi = ALIGN_UP(VIRT_TO_PHYS((uptr)__bss_end), PAGE_SIZE);

    if (pa < lo || pa >= hi) return 0;
    if (pa < text_end) return PG_P;           /* text     : R-X */
    if (pa < rodata_end) return PG_P | PG_NX; /* .rodata  : R-- */
    return PG_P | PG_W | PG_NX;               /* data/bss : RW- */
}

static void wx_split_pd(u64 pd_pa, u64 lo, u64 hi)
{
    u64 *pd = ptable_ptr(pd_pa);

    for (u64 base = lo & ~0x1FFFFFUL; base < hi; base += 0x200000UL) {
        u64 *pde = &pd[base >> 21];
        if (!(*pde & PG_P)) continue;
        u64 *pt;

        if (*pde & PG_PS) {
            u64 dflags = *pde & 0xFFF;
            u64 pat = (*pde & (1UL << 12)) ? PG_PS : 0;
            u64 pte_flags = (dflags & ~PG_PS) | pat;
            u64 pt_pa = pmm_alloc();
            if (!pt_pa) panic("wx: no frame to split the kernel image slot");
            pt = ptable_ptr(pt_pa);
            for (int i = 0; i < 512; i++) pt[i] = (base + (u64)i * PAGE_SIZE) | pte_flags;
            *pde = pt_pa | (dflags & ~PG_PS);
        } else {
            pt = ptable_ptr(*pde & ~0xfffUL); /* someone already split it */
        }

        u64 first = (base > lo) ? base : lo;
        u64 last = (base + 0x200000UL < hi) ? base + 0x200000UL : hi;
        for (u64 pa = first; pa < last; pa += PAGE_SIZE) {
            u64 flags = wx_pte_flags(pa);
            if (!flags) continue;
            u64 i = (pa >> 12) & 511;
            u64 cache = pt[i] & (PG_PCD | PG_PWT | PG_PAT);
            pt[i] = pa | flags | cache;
        }

        for (int i = 0; i < 512; i++)
            __asm__ volatile("invlpg (%0)" ::"r"(base + (u64)i * PAGE_SIZE) : "memory");
    }
}

static void vmm_kernel_wx(void)
{
    u64 lo = VIRT_TO_PHYS((uptr)__kernel_start);
    u64 hi = ALIGN_UP(VIRT_TO_PHYS((uptr)__bss_end), PAGE_SIZE);

    wx_split_pd(PD_M, lo, hi);  /* identity map of the image */
    wx_split_pd(PD_HI, lo, hi); /* high-half alias of it */
    kprintf("[vmm] W^X: 0x%lx..0x%lx text R-X / rodata R-- / data RW-, both aliases\n",
            lo, hi);
}

void vmm_init(void)
{
    volatile u64 *pdhi = (volatile u64 *)PHYS_TO_VIRT(PD_HI);
    volatile u64 *pdhi2 = (volatile u64 *)PHYS_TO_VIRT(PD_HI2);

    extern u8 __kernel_end[];
    u64 kern_end_pa = ALIGN_UP(VIRT_TO_PHYS((uptr)__kernel_end), 0x200000UL);
    u64 lo = kern_end_pa;
    u64 hi = ALIGN_UP(heap_phys + heap_size, 0x200000UL);

    u64 fb_lo = 0, fb_hi = 0;
    if (bootinfo.fb.ok && bootinfo.fb.phys_addr) {
        fb_lo = bootinfo.fb.phys_addr;
        fb_hi = fb_lo + (u64)bootinfo.fb.pitch * bootinfo.fb.height;
    }

    u64 fb_slots = 0;
    if (fb_hi > fb_lo) {
        fb_slots = ((fb_hi - fb_lo) + 0x1FFFFFUL) >> 21;
        if (fb_slots > FB_PD_SLOTS) fb_slots = FB_PD_SLOTS;
    }
    u64 db_slots = (fb_hi > fb_lo) ? FB_DB_SLOTS : 0;

    for (u64 pa = lo; pa < hi && pa < PMM_WINDOW_TOP; pa += 0x200000UL) {
        u64 idx = (pa >> 21) & 511;
        int lo_gib = (pa < 0x40000000UL);
        volatile u64 *pd = lo_gib ? pdhi : pdhi2;
        if (lo_gib) {
            if (idx == 96 || idx == 128)
                continue; /* VGA / device MMIO windows */
            if (idx == ACPI_SCRATCH_PD) continue; /* ACPI table bounce window */
            if (idx >= FB_PD_BASE && idx < FB_PD_BASE + fb_slots) continue; /* LFB window */
            if (idx >= FB_DB_PD_BASE && idx < FB_DB_PD_BASE + db_slots)
                continue; /* double-buffer back surface window */
            if (fb_hi && pa < fb_hi && pa + 0x200000UL > fb_lo)
                continue; /* LFB page range */
        }
        /* P1: PG_G -- the direct RAM alias is permanent (VA->PA never
         * changes), so its translations must survive every CR3 write. */
        pd[idx] = pa | PG_P | PG_W | PG_PS | PG_NX | PG_G;
    }

    for (int i = 0; i < 16; i++)
        pdhi[256 + i] =
            (heap_phys + i * 0x200000UL) | PG_P | PG_W | PG_PS | PG_NX | PG_G;

    load_cr3(pml4_phys);
    kprintf("[vmm] CR3=0x%lx, RAM aliased up to 0x%lx\n", pml4_phys, hi);

    u64 efer = rdmsr(MSR_IA32_EFER);
    if (!(efer & EFER_NXE)) wrmsr(MSR_IA32_EFER, efer | EFER_NXE);
    kprintf("[vmm] EFER.NXE=%d, user pages NX\n",
            (int)((rdmsr(MSR_IA32_EFER) & EFER_NXE) != 0));

    vmm_kernel_wx();
}

void vmm_map_kernel_page(u64 va, u64 pa, u64 flags)
{
    u64 *pdhi = (u64 *)PHYS_TO_VIRT(PD_HI);
    u64 pd_idx = (va >> 21) & 511;

    if (!(pdhi[pd_idx] & PG_P)) {
        u64 pt_pa = pmm_alloc();
        if (!pt_pa) panic("vmm: no frame for MMIO pt");
        memset(ptable_ptr(pt_pa), 0, PAGE_SIZE);
        pdhi[pd_idx] = pt_pa | PG_P | PG_W;
    } else if (pdhi[pd_idx] & PG_PS) {
        u64 base = pdhi[pd_idx] & PTE_PA_MASK;
        u64 dflags = pdhi[pd_idx] & 0xFFF;
        u64 pat = (pdhi[pd_idx] & (1UL << 12)) ? PG_PS : 0; /* PG_PS == PTE.PAT */
        u64 pte_flags = (dflags & ~PG_PS) | pat;
        u64 pt_pa = pmm_alloc();
        if (!pt_pa) panic("vmm: no frame to split 2 MiB page");
        u64 *newpt = ptable_ptr(pt_pa);
        memset(newpt, 0, PAGE_SIZE);
        for (int i = 0; i < 512; i++)
            newpt[i] = (base + (u64)i * PAGE_SIZE) | pte_flags;
        pdhi[pd_idx] = pt_pa | (dflags & ~PG_PS);
        /* P1: a 2 MiB -> 4 KiB split changes translations for the whole
         * slot (peers may hold the large-page entry cached, G bit or not). */
        tlb_shootdown_kernel(va & ~0x1fffffUL, 0x200000UL);
        __asm__ volatile("invlpg (%0)" ::"r"((va) & ~0x1fffffUL) : "memory");
    }
    u64 *pt = ptable_ptr(pdhi[pd_idx] & ~0xfffUL);
    u64 pt_idx = (va >> 12) & 511;
    u64 old = pt[pt_idx];
    pt[pt_idx] = (pa & ~0xfffUL) | PG_P | PG_W | flags;
    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
    /* P1: overwriting a live kernel VA (ACPI scratch reuse, kstack slots)
     * leaves peers with the old translation cached -- broadcast after the
     * new PTE is in place.  A fresh mapping needs no broadcast. */
    if ((old & PG_P) && (old & PTE_PA_MASK) != (pa & ~0xfffUL))
        tlb_shootdown_kernel(va, PAGE_SIZE);
}

u64 vmm_unmap_kernel_page(u64 va)
{
    u64 *pdhi = (u64 *)PHYS_TO_VIRT(PD_HI);
    u64 pd_idx = (va >> 21) & 511;
    if (!(pdhi[pd_idx] & PG_P) || (pdhi[pd_idx] & PG_PS)) return 0;
    u64 *pt = ptable_ptr(pdhi[pd_idx] & ~0xfffUL);
    u64 pt_idx = (va >> 12) & 511;
    if (!(pt[pt_idx] & PG_P)) return 0;
    u64 pa = pt[pt_idx] & PTE_PA_MASK;
    pt[pt_idx] = 0;
    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
    /* P1: peers may hold this translation cached (kstack slot reuse maps
     * the same VA to a new frame); drop it everywhere before returning --
     * the caller frees the frame right after. */
    tlb_shootdown_kernel(va, PAGE_SIZE);
    return pa;
}


static void dup_cleanup(u64 dst)
{
    u64 *d4 = ptable_ptr(dst);
    if (!(d4[USER_SLOT] & PG_P)) return;
    /* walk and free everything under USER_SLOT, then clear the entry */
    u64 *ddpt = ptable_ptr(d4[USER_SLOT] & ~0xfff);
    for (int i3 = 0; i3 < 512; i3++) {
        if (!(ddpt[i3] & PG_P)) continue;
        u64 *dpd = ptable_ptr(ddpt[i3] & ~0xfff);
        for (int i2 = 0; i2 < 512; i2++) {
            if (!(dpd[i2] & PG_P)) continue;
            if (dpd[i2] & PG_PS) {
                pmm_free_order(dpd[i2] & PTE_PA_MASK, 9);
                continue;
            }
            u64 *dpt = ptable_ptr(dpd[i2] & ~0xfff);
            for (int i1 = 0; i1 < 512; i1++) {
                if (dpt[i1] & PG_P) {
                    u64 pa = dpt[i1] & PTE_PA_MASK;
                    struct page *mp = pmm_page(pa);
                    if (mp && (mp->flags & PG_anon)) lru_del(pa);
                    pmm_free(pa);
                } else if (swap_pte_is_entry(dpt[i1])) {
                    swap_pte_release(dpt[i1]);
                }
            }
            pmm_free(dpd[i2] & ~0xfff);
        }
        pmm_free(ddpt[i3] & ~0xfff);
    }
    pmm_free(d4[USER_SLOT] & ~0xfff);
    d4[USER_SLOT] = 0;
}

int dup_user_aspace(u64 src, u64 dst)
{
    u64 slot = (u64)USER_SLOT << 39;

    u64 *s4 = ptable_ptr(src);
    if (!(s4[USER_SLOT] & PG_P)) return 0; /* nothing mapped yet */

    struct mm_struct *srcm = NULL;
    if (current && current->mm && current->mm->pml4 == src)
        srcm = current->mm;
    if (srcm) swap_in_all(current, true);

    u64 *d4 = ptable_ptr(dst);
    u64 d3_pa = pmm_alloc(), s3 = s4[USER_SLOT] & ~0xfffUL;
    if (!d3_pa) return LNXRM_EFAIL;
    memset(ptable_ptr(d3_pa), 0, PAGE_SIZE);
    d4[USER_SLOT] = d3_pa | PG_P | PG_W | PG_U;

    u64 *sdpt = ptable_ptr(s3), *ddpt = ptable_ptr(d3_pa);
    for (int i3 = 0; i3 < 512; i3++) {
        if (!(sdpt[i3] & PG_P)) continue;
        u64 d2_pa = pmm_alloc();
        if (!d2_pa) goto fail;
        memset(ptable_ptr(d2_pa), 0, PAGE_SIZE);
        ddpt[i3] = d2_pa | PG_P | PG_W | PG_U;
        u64 *spd = ptable_ptr(sdpt[i3] & ~0xfff), *dpd = ptable_ptr(d2_pa);

        for (int i2 = 0; i2 < 512; i2++) {
            if (!(spd[i2] & PG_P)) continue;
            u64 d1_pa = pmm_alloc();
            if (!d1_pa) goto fail;
            memset(ptable_ptr(d1_pa), 0, PAGE_SIZE);
            dpd[i2] = d1_pa | PG_P | PG_W | PG_U;
            u64 *spt = ptable_ptr(spd[i2] & ~0xfff), *dpt = ptable_ptr(d1_pa);

            for (int i1 = 0; i1 < 512; i1++) {
                u64 ptf = 0;
                bool locked = false;
                if (srcm) {
                    spin_lock_irqsave(&srcm->pt_lock, &ptf);
                    locked = true;
                }
                if (!(spt[i1] & PG_P)) {
                    if (locked) spin_unlock_irqrestore(&srcm->pt_lock, ptf);
                    continue;
                }
                u64 va = slot | ((u64)i3 << 30) | ((u64)i2 << 21) | ((u64)i1 << 12);
                u64 spte = spt[i1];
                u64 spa = spte & PTE_PA_MASK;
                if (!spa) { /* defensive: present but names no frame */
                    if (locked) spin_unlock_irqrestore(&srcm->pt_lock, ptf);
                    continue;
                }

                pmm_ref(spa);
                if (spte & PG_W) {
                    spt[i1] = (spte & ~PG_W) | PG_COW;
                    dpt[i1] = spt[i1];
                    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
                } else {
                    dpt[i1] = spte;
                }
                if (locked) spin_unlock_irqrestore(&srcm->pt_lock, ptf);
            }
        }
    }
    if (srcm) tlb_shootdown_mm(srcm, USER_BASE, (u64)USER_MAX_VMA - USER_BASE);
    return 0;

fail:
    dup_cleanup(dst);
    return LNXRM_EFAIL;
}

int swap_in_all(struct task *t, bool may_oom)
{
    if (!t || !t->mm) return 0;
    u64 *d4 = ptable_ptr(t->mm->pml4);
    if (!(d4[USER_SLOT] & PG_P)) return 0;
    u64 *d3 = ptable_ptr(d4[USER_SLOT] & ~0xfffUL);
    u64 base = (u64)USER_SLOT << 39;
    int ret = 0;

    for (u32 i3 = 0; i3 < 512; i3++) {
        if (!(d3[i3] & PG_P)) continue;
        u64 *d2 = ptable_ptr(d3[i3] & ~0xfffUL);
        for (u32 i2 = 0; i2 < 512; i2++) {
            if (!(d2[i2] & PG_P) || (d2[i2] & PG_PS)) continue;
            u64 *d1 = ptable_ptr(d2[i2] & ~0xfffUL);
            for (u32 i1 = 0; i1 < 512; i1++) {
                if (!swap_pte_is_entry(d1[i1])) continue;
                u64 va = base | ((u64)i3 << 30) | ((u64)i2 << 21) | ((u64)i1 << 12);
                if (swap_in_page(t, va, may_oom) < 0) ret = -LNXRM_ENOMEM;
            }
        }
    }
    return ret;
}

u64 vmm_count_user_pages(u64 root)
{
    if (!root) return 0;
    u64 *d4 = ptable_ptr(root);
    if (!(d4[USER_SLOT] & PG_P)) return 0; /* no user space at all */
    u64 *d3 = ptable_ptr(d4[USER_SLOT] & ~0xfffUL);
    u64 n = 0;

    for (int i3 = 0; i3 < 512; i3++) {
        if (!(d3[i3] & PG_P)) continue;
        u64 *d2 = ptable_ptr(d3[i3] & ~0xfffUL);
        for (int i2 = 0; i2 < 512; i2++) {
            if (!(d2[i2] & PG_P)) continue;
            u64 *d1 = ptable_ptr(d2[i2] & ~0xfffUL);
            for (int i1 = 0; i1 < 512; i1++)
                if (d1[i1] & PG_P) n++;
        }
    }
    return n;
}
