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

/* Virtual memory: master kernel tables (built by entry64.S) + per-process
 * user address spaces under PML4[255].
                 *
 * Address-space layout:
 *   slot 0   : identity map of low RAM (kernel-only, shared by ALL ASes)
 *   slot 255 : per-process user space  [0x7f8000000000, 0x7fffffffffff]
 *   slot 511 : high-half alias of physical memory (kernel image, heap,
 *              device windows, VGA), shared by all ASes.
                 *
 * vmm_new_user_aspace() copies every PML4 entry except slot 255, so kernel
 * mappings propagate to all tasks automatically. */
#include <mm/mm.h>
#include <boot.h>
#include <console.h>
#include <framebuffer.h>
#include <cpu.h>
#include <sys/sched.h> /* current: dup_user_aspace's live-parent check */

#define PD_M   0x52000UL /* identity 0..1 GiB, 2 MiB pages (entry64.S PDPT_M[0]) */
#define PD_HI  0x54000UL /* keep in sync with entry64.S */
#define PD_HI2 0x58000UL /* high-half alias of 1..2 GiB (entry64.S PDPT_HI[511]) */
#define ACPI_SCRATCH_PD 108 /* ACPI_SCRATCH_VA in sys/acpi.h — keep in sync */

#define USER_SLOT  255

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

/* A single-entry invalidate is only meaningful for the address space this
 * CPU is actually running: the CPU cannot cache a translation of another
 * root.  Callers that modify an address space which may be live on another
 * CPU must follow with tlb_shootdown_mm(). */
static void flush_current_as(u64 root, u64 va)
{
    u64 cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    if (cr3 != root) return;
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

    if (pt[i1] & PG_P) {
        /* Already mapped: two ELF segments may share a page (text in front
         * of rodata of the next one).  Widen -- and only widen -- the
         * existing PTE instead of overwriting it; `pa` is ignored here.
         * A COW page (PG_COW set, PG_W clear) is the exception: widening
         * it would silently hand write access back to two address spaces
         * that still share the frame, and the next two writers would corrupt
         * each other.  Its owner gets the page writable by taking the COW
         * fault (page_fault.c), which copies first. */
        if (writable && !(pt[i1] & PG_COW)) pt[i1] |= PG_W;
        if (exec) pt[i1] &= ~PG_NX;
    } else {
        if (!pa) return LNXRM_EFAIL;
        pt[i1] = pa | PG_P | (writable ? PG_W : 0) | uf | (exec ? 0 : PG_NX);
    }
    /* Per-page map trace.  Gated behind VMM_TRACE_PTE (default off): sys_brk
     * eagerly maps every page in the growth range, so the brk-OOM self-test
     * draining the whole ~238 MiB buddy prints ~60 000 of these lines, and at
     * serial-console speed that alone blows the smoke timeout (and floods any
     * real serial line).  The flush below is unconditional for the CURRENT
     * address space -- a freshly written PTE may otherwise still be served as
     * the stale not-present entry the CPU cached before the mapping existed;
     * a foreign root is left to tlb_shootdown_mm() at the mm layer. */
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
    /* No "inside the high window, so phys = va - ALIAS_BASE" shortcut: that
     * window is not a 1:1 image of physical memory.  KHEAP_VMA maps the heap
     * (phys heap_phys, not 512 MiB), VGA_VMA/DEV_VMA/FB_VMA map page tables
     * of their own, so the shortcut would be wrong for every window.
     * Walking the PTE
     * is correct for every window and answers 0 for unmapped addresses. */
    u64 *pte;
    u64 big_buf;
    int r = walk(root, va, &pte, &big_buf);
    if (r < 0 || !(*pte & PG_P)) return 0;
    /* strip the flag bits (PG_NX lives in bit 63, far above the frame) */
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
    /* Same flush rule as vmm_map_user: the CPU may be holding the old
     * permission (PG_W) or frame, and this is precisely the update -- fork's
     * COW conversion, the COW fault fixer -- whose whole point is that the
     * NEXT access sees the new one.  Only the live root can cache it. */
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
        /* 2 MiB large page: need to clear the PD entry directly */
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
    return pa;
}

bool vmm_is_user_range(u64 lo, u64 hi)
{ return lo >= USER_BASE && hi <= USER_MAX_VMA && lo < hi; }

/* After unmapping `va`, drop any page TABLES that just went empty along
 * its path.  vmm_unmap_user() clears the leaf and nothing else, so a
 * range mapped into a fresh 2 MiB region would leave its PD and PT behind
 * forever -- two frames per region that munmap would otherwise strand
 * (and that a ktest "everything back where it was" case rightly fails on).
 *
 * Levels unwind bottom-up while each is all-zero: PT -> PD -> PDPT, and
 * the PDPT's death clears the PML4 slot -- ONLY that slot: PML4[0] and
 * [511] are the kernel's identity map and high-half alias, shared by
 * every address space.  Nothing is reclaimed while ANY present entry
 * remains at that level, so a sibling page two megabytes away keeps its
 * tables alive.
 *
 * The final invlpg matters: the CPU caches intermediate entries too
 * (paging-structure caches), and a freed PT frame may already be another
 * table by the time the next walk happens. */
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

    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
}

void vmm_switch_to(u64 root)
{ __asm__ volatile("mov %0, %%cr3" ::"r"(root) : "memory"); }

u64 vmm_new_user_aspace(void)
{
    u64 root = pmm_alloc();
    if (!root) return 0; /* fork/exec must fail, not stop the machine */
    memset(ptable_ptr(root), 0, PAGE_SIZE);
    for (int i = 0; i < 512; i++)
        if (i != USER_SLOT) ptable_ptr(root)[i] = ptable_ptr(pml4_phys)[i];
    return root;
}

void vmm_destroy_user_aspace(u64 root)
{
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
                for (int i1 = 0; i1 < 512; i1++)
                    /* PG_DEV: the frame is the device's (a /dev/fb0 mapping
                     * of the back surface), so tearing this aspace down only
                     * drops the PTE -- freeing it would hand the console's
                     * drawing buffer to the buddy mid-frame. */
                    if ((pt[i1] & PG_P) && !(pt[i1] & PG_DEV)) pmm_free(pt[i1] & PTE_PA_MASK);
                pmm_free(pd[i2] & ~0xfff);
            }
            pmm_free(pdpt[i3] & ~0xfff);
        }
        pmm_free(pml4[i4] & ~0xfff);
    }
    pmm_free(root);
}

extern void load_cr3(u64);

/* ---- W^X for the kernel image -----------------------------------------
 *
 * entry64.S maps the low GiB twice -- identity (PD_M) and high-half alias
 * (PD_HI) -- as 2 MiB pages of P|W with no NX anywhere, which leaves kernel
 * text writable AND executable until this carves it: one stray store into
 * .text is a code-injection point, and every byte after it is runnable.
 * EFER.NXE and CR0.WP are already on (entry64.S), so the hardware can enforce
 * the split; what is needed is a page table that asks for it.
 *
 * This carves the page-directory slots the image occupies into 4 KiB pages
 * and gives each one the policy of the segment it holds:
 *
 *     text      PG_P              (read+execute, no write)
 *     .rodata   PG_P | PG_NX      (read only)
 *     the rest  PG_P | PG_W|PG_NX (data/.init_array/.ktest/
 *                                  .trampoline/.bss: writable, no execute)
 *
 * ...in BOTH mappings.  Fixing one alias and leaving the other alone would
 * keep the whole hole open from the other direction: writes go through
 * whichever alias a pointer happens to use.
 *
 * The boundaries come from arch/x86_64/boot/kernel.ld (__text_end/__rodata_end,
 * each aligned to a page), so no page ever has to straddle two segments.  The
 * loop still defends against that case -- an overlapping page takes the
 * executable policy, which costs a page that is writable-free-but-runnable
 * rather than a #PF in the middle of text. */

extern char __kernel_start[], __text_end[], __rodata_end[], __bss_end[];

/* Policy for one physical page; 0 means "not ours, keep what is there"
 * (everything below 1 MiB and the buddy frames that share a 2 MiB slot
 * with the image keep P|W: the AP trampoline at 0x8000 is executed out of
 * the identity map, and the alias of a free frame is never run from). */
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

/* Split every 2 MiB slot of `pd_pa` that overlaps [lo, hi) -- both page
 * directories index slot `pa >> 21`, they map the low GiB straight through
 * -- and lay the policy over the pages that belong to the image.  Everything
 * else in those slots keeps the flags the 2 MiB page had. */
static void wx_split_pd(u64 pd_pa, u64 lo, u64 hi)
{
    u64 *pd = ptable_ptr(pd_pa);

    for (u64 base = lo & ~0x1FFFFFUL; base < hi; base += 0x200000UL) {
        u64 *pde = &pd[base >> 21];
        if (!(*pde & PG_P)) continue;
        u64 *pt;

        if (*pde & PG_PS) {
            /* Same split as vmm_map_kernel_page(): the low flags survive,
             * but PAT moves from bit 12 (large page) to bit 7 (4 KiB PTE) --
             * bit 7 is PG_PS, so copying them verbatim would silently change
             * the memory type.  PG_PS itself must go: this entry now points
             * at a table, not at memory. */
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
            /* Keep the cache type the entry already carries: the image is
             * plain WB so this is a no-op today, and it stays one if the
             * range is ever mapped UC/WC (PG_PAT is bit 7 of a 4 KiB PTE). */
            u64 cache = pt[i] & (PG_PCD | PG_PWT | PG_PAT);
            pt[i] = pa | flags | cache;
        }

        /* A 2 MiB entry can sit in the TLB as one translation; invalidate
         * every 4 KiB address it covered so no stale mapping of the old
         * writable-anywhere page survives.  Runs once, at boot. */
        for (int i = 0; i < 512; i++)
            __asm__ volatile("invlpg (%0)" ::"r"(base + (u64)i * PAGE_SIZE) : "memory");
    }
}

/* Apply W^X to both aliases of the kernel image.  Call after EFER.NXE is
 * on (a XD bit without NXE is just ignored, i.e. the page stays runnable
 * -- safe, but not the policy we are claiming). */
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

    /* Map EVERY managed physical frame through the high alias. Slots 0..31
     * already hold the kernel image; fill the rest of the buddy/heap range
     * plus any gap so PHYS_TO_VIRT() is valid for all of RAM.
     * Use the actual kernel end symbol instead of a hardcoded address. */
    extern u8 __kernel_end[];
    u64 kern_end_pa = ALIGN_UP(VIRT_TO_PHYS((uptr)__kernel_end), 0x200000UL);
    u64 lo = kern_end_pa;
    u64 hi = ALIGN_UP(heap_phys + heap_size, 0x200000UL);

    /* the framebuffer is MMIO: fb_init() maps it uncached at FB_VMA, so it
     * must not also get a cacheable high-half alias here */
    u64 fb_lo = 0, fb_hi = 0;
    if (bootinfo.fb.ok && bootinfo.fb.phys_addr) {
        fb_lo = bootinfo.fb.phys_addr;
        fb_hi = fb_lo + (u64)bootinfo.fb.pitch * bootinfo.fb.height;
    }

    /* ... and the PD slots the framebuffer window occupies must stay free so
     * fb_init() can install its own page tables there (a 1080p LFB spans
     * several 2 MiB slots).  start_kernel() keeps their physical pages out
     * of the buddy: they have no alias left. */
    u64 fb_slots = 0;
    if (fb_hi > fb_lo) {
        fb_slots = ((fb_hi - fb_lo) + 0x1FFFFFUL) >> 21;
        if (fb_slots > FB_PD_SLOTS) fb_slots = FB_PD_SLOTS;
    }
    /* The double-buffer back surface claims a second run of slots, one
     * window lower (FB_DB_* in framebuffer.h).  It is RAM, not MMIO, so
     * unlike the LFB above there is no *physical* range to filter -- but
     * the slots it will occupy are not aliases either, and start_kernel()
     * keeps the frames behind them out of the buddy to match.  The whole
     * window is filtered, not just the mode's share of it, for the same
     * reason start_kernel() reserves the whole of it: how much of the
     * window a given mode fills is decided by DISPI inside fb_init(),
     * after both of these have run, so nothing here may assume a smaller
     * footprint than FB_DB_SLOTS. */
    u64 db_slots = (fb_hi > fb_lo) ? FB_DB_SLOTS : 0;

    /* Two page directories, one per GiB of the alias window: PD_HI covers
     * physical [0,1 GiB) (kernel image + the VGA/device/heap windows carved
     * out of it), PD_HI2 covers [1 GiB, 2 GiB) and is pure frame alias with
     * no fixed windows in it.  PHYS_TO_VIRT() is linear, so pa < 1 GiB lands
     * in PD_HI and pa in [1,2) GiB lands in PD_HI2; past 2 GiB it wraps into
     * the low canonical half, which is why PMM_WINDOW_TOP stops there. */
    for (u64 pa = lo; pa < hi && pa < PMM_WINDOW_TOP; pa += 0x200000UL) {
        u64 idx = (pa >> 21) & 511;
        int lo_gib = (pa < 0x40000000UL);
        volatile u64 *pd = lo_gib ? pdhi : pdhi2;
        /* Only slots in the low GiB carry a window that must not double as
         * a frame alias: VGA=96 and devices=128 (installed by entry64.S),
         * the ACPI bounce page=108 (sys/acpi.h, claimed at runtime by
         * acpi.c), plus the framebuffer window and its physical page
         * range, which likewise live below 1 GiB.  PD_HI2 needs no such
         * filtering: every one of its 512 slots is a plain alias of the
         * corresponding [1,2) GiB frame. */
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
        pd[idx] = pa | PG_P | PG_W | PG_PS | PG_NX;
    }

    /* kernel heap window (KHEAP_VMA -> PD_HI[256..271], 2 MiB pages).
     * Data only: NX keeps a heap pointer from ever being a code pointer. */
    for (int i = 0; i < 16; i++)
        pdhi[256 + i] = (heap_phys + i * 0x200000UL) | PG_P | PG_W | PG_PS | PG_NX;

    load_cr3(pml4_phys);
    kprintf("[vmm] CR3=0x%lx, RAM aliased up to 0x%lx\n", pml4_phys, hi);

    /* EFER.NXE is what gives PG_NX (PTE bit 63) its meaning.  The early asm
     * paths set it on the BSP and on every AP, but if one were missed the
     * whole user-page NX policy would silently stop working (a PTE with XD
     * set is simply executable then), so make sure it is on here. */
    u64 efer = rdmsr(MSR_IA32_EFER);
    if (!(efer & EFER_NXE)) wrmsr(MSR_IA32_EFER, efer | EFER_NXE);
    kprintf("[vmm] EFER.NXE=%d, user pages NX\n",
            (int)((rdmsr(MSR_IA32_EFER) & EFER_NXE) != 0));

    /* NXE is on and the CR3 in force is the master table: split the image's
     * slots and drop the permissions.  Last thing vmm_init does, so every
     * mapping decision above (alias fill, heap window) is already in place
     * and nothing re-writes these slots afterwards. */
    vmm_kernel_wx();
}

/* Map a single physical page into the kernel's DEV_VMA window (PD slot 128).
 * va must be in [DEV_VMA, DEV_VMA + 2 MiB).  flags: PG_PCD etc. */
void vmm_map_kernel_page(u64 va, u64 pa, u64 flags)
{
    u64 *pdhi = (u64 *)PHYS_TO_VIRT(PD_HI);
    u64 pd_idx = (va >> 21) & 511;

    if (!(pdhi[pd_idx] & PG_P)) {
        /* allocate a fresh page table for this PD slot */
        u64 pt_pa = pmm_alloc();
        if (!pt_pa) panic("vmm: no frame for MMIO pt");
        memset(ptable_ptr(pt_pa), 0, PAGE_SIZE);
        pdhi[pd_idx] = pt_pa | PG_P | PG_W;
    } else if (pdhi[pd_idx] & PG_PS) {
        /* The slot holds a 2 MiB page, NOT a page table.  Treating it as one
         * writes a frame's physical address down as a list of PTEs and maps
         * whatever those bytes point at -- a silent corruption of whatever
         * the target happened to be, showing up much later as a fault in an
         * unrelated place.  Callers do not only target fresh slots (slot 128,
         * DEV_VMA, is a plain PT), so the split cannot be assumed away:
         * split the large page into 512 x 4 KiB so the same physical
         * memory stays mapped, then overlay the caller's page. */
        u64 base = pdhi[pd_idx] & PTE_PA_MASK;
        /* Keep PCD/PWT where they are (bits 4/3) and move PAT: it is bit 12
         * of a large-page PDE but bit 7 of a 4 KiB PTE -- and bit 7 is the
         * same value as PG_PS, so copying the low flags verbatim would read
         * "large page, PAT=0" as "PAT=1" and change the memory type. */
        u64 dflags = pdhi[pd_idx] & 0xFFF;
        u64 pat = (pdhi[pd_idx] & (1UL << 12)) ? PG_PS : 0; /* PG_PS == PTE.PAT */
        u64 pte_flags = (dflags & ~PG_PS) | pat;
        u64 pt_pa = pmm_alloc();
        if (!pt_pa) panic("vmm: no frame to split 2 MiB page");
        u64 *newpt = ptable_ptr(pt_pa);
        memset(newpt, 0, PAGE_SIZE);
        for (int i = 0; i < 512; i++)
            newpt[i] = (base + (u64)i * PAGE_SIZE) | pte_flags;
        /* the PDE is now a page *table*, not a leaf: PAT does not apply to
         * it and leaving PG_PS set would mean "still a large page". */
        pdhi[pd_idx] = pt_pa | (dflags & ~PG_PS);
        /* the old mapping is replaced wholesale; flush every TLB entry it
         * covered rather than the one page we are about to write. */
        __asm__ volatile("invlpg (%0)" ::"r"((va) & ~0x1fffffUL) : "memory");
    }
    u64 *pt = ptable_ptr(pdhi[pd_idx] & ~0xfffUL);
    u64 pt_idx = (va >> 12) & 511;
    pt[pt_idx] = (pa & ~0xfffUL) | PG_P | PG_W | flags;
    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
}

/* Remove one 4 KiB kernel mapping and return the frame it named (0 if the
 * page was not mapped).  The page tables themselves stay: kernel windows are
 * fixed and small, and a table that is momentarily empty is reused by the
 * next mapping into the same slot -- freeing it would only invite a second
 * split of the same 2 MiB entry. */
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
    return pa;
}

/* Deep-copy the user subtree of `src` into `dst` (both PML4 phys).
 * Source pages are reachable through the CURRENT address space. */

/* cleanup helper: free any partially-built page tables in dst's user slot */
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
            for (int i1 = 0; i1 < 512; i1++)
                if (dpt[i1] & PG_P) pmm_free(dpt[i1] & PTE_PA_MASK);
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

    /* The source may be a LIVE address space (fork dups the running mm):
     * each PTE's conversion to COW must be atomic against another thread of
     * the same process breaking COW on that page (otherwise both can take
     * a reference to a frame one of them has already freed).  The lock is
     * taken per leaf, not across the walk: the page-table allocations in
     * between have nothing to do with the parent's entries, and holding it
     * across them would keep this CPU's interrupts off for the whole copy.
     * ktest-built tables are nobody's live mm and skip the lock. */
    struct mm_struct *srcm = NULL;
    if (current && current->mm && current->mm->pml4 == src)
        srcm = current->mm;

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

                /* Copy-on-write: share the frame instead of
                 * cloning it.  Both address spaces take one reference
                 * (pmm_ref here, dropped by each side's eventual
                 * vmm_unmap_user/vmm_destroy via pmm_free), so the child
                 * costs page TABLES only -- no frame, no 4 KiB memcpy --
                 * and either side's write later goes through the COW fault
                 * fixer (page_fault.c), which copies on demand.
                 *
                 * A WRITABLE page must lose PG_W on BOTH sides and carry
                 * PG_COW so the write is trapped; a page that was already
                 * read-only (text/.rodata) is shared as it stands, with no
                 * PG_COW -- a write to it is a real violation and must stay
                 * SIGSEGV, not become a pointless copy.  PG_NX and every
                 * other flag ride along verbatim in spte. */
                pmm_ref(spa);
                if (spte & PG_W) {
                    spt[i1] = (spte & ~PG_W) | PG_COW;
                    dpt[i1] = spt[i1];
                    /* src may be the LIVE address space (fork dups the
                     * parent's): flush so the parent's cached PG_W entry
                     * cannot outlive the conversion.  No PCID in use, so
                     * invlpg is global -- it is equally harmless when src
                     * is a ktest-built table that no CPU is on. */
                    __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
                } else {
                    dpt[i1] = spte;
                }
                if (locked) spin_unlock_irqrestore(&srcm->pt_lock, ptf);
            }
        }
    }
    /* The conversion above wrote the PARENT's page tables when src is the
     * live address space (fork dups the running mm).  Any other CPU still
     * running that mm has the old WRITABLE translations cached; without
     * this flush a thread could keep writing a page that is now shared
     * with the child.  ktest-built tables belong to no live mm and this
     * check skips them. */
    if (srcm) tlb_shootdown_mm(srcm, USER_BASE, (u64)USER_MAX_VMA - USER_BASE);
    return 0;

fail:
    dup_cleanup(dst);
    return LNXRM_EFAIL;
}

/* count the user pages really mapped under `root`.
                 *
 * This is the number the memory account is refreshed from (exec, fork,
 * brk) and therefore the number ps prints.  Counting leaf entries instead
 * of adding up what each mapping site claims means a page can never be
 * forgotten: a shared image page mapped twice still counts once, because
 * there is one leaf entry for one VA, and a mapping site that nobody
 * remembered to instrument still shows up on the next refresh.
                 *
 * User space hangs off one PML4 slot (USER_SLOT), and every leaf in it is
 * a 4 KiB page -- vmm_map_user never builds a huge page -- so a present
 * entry at PD level is a table to descend, not 512 pages to count. */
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
