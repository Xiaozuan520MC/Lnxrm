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

#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mm_struct;

void tlb_shootdown_mm(struct mm_struct *mm, u64 va, u64 len);
/* Bounded wait: false = the peer has not acknowledged yet (IPI still live). */
bool tlb_shootdown_mm_try(struct mm_struct *mm, u64 va, u64 len, u64 max_spins);
/* P1: kernel-half VAs are shared by every address space -- broadcast the
 * range to all started cpus and wait for every ack before returning. */
void tlb_shootdown_kernel(u64 va, u64 len);


#define PMM_WINDOW_TOP 0x80000000UL
void pmm_init(void);
void pmm_reserve(u64 lo, u64 hi); /* keep [lo,hi) out of the free lists (MMIO) */
u64 pmm_alloc_order(int order); /* phys addr or 0 */
void pmm_free_order(u64 pa, int order);
u32 pmm_drain_stash(void);
u32 mm_reclaim(void);
u64 pmm_free_bytes(void);  /* bytes currently on the buddy free lists */
u64 pmm_total_bytes(void); /* bytes the buddy manages (all usable RAM) */
/* Free blocks of exactly `order` (2^order frames each); /proc/buddyinfo. */
u64 pmm_order_free(int order);
int pmm_max_order(void);   /* first refused order (0..max-1 are valid) */

/* ---- per-frame metadata (kernel/mm/pmm.c) */
#define PAGE_LRU_NONE 0xffffffffu

#define PG_lru        0x0001u /* on one of the two LRU lists */
#define PG_dirty      0x0002u /* bytes differ from the file: write back first */
#define PG_writeback  0x0004u /* an I/O owns the frame right now */
#define PG_referenced 0x0008u /* touched since the last scan: second chance */
#define PG_anon       0x0010u /* LRU_ANON; clear means LRU_FILE */
#define PG_deferred   0x0020u /* swapper skipped it once: back off one scan */

struct page {
    u32 flags;      /* PG_* above */
    u16 refcount;   /* order-0 owners (COW, shared mappings) */
    u16 mapcount;   /* PTE mappings of this frame */
    u32 lru_prev;   /* LRU links as frame indices; PAGE_LRU_NONE = none */
    u32 lru_next;
    void *mapping;
    u64 index;
};

LNXRM_STATIC_ASSERT(sizeof(struct page) == 32, "page metadata stays two cache lines");

struct page *pmm_page(u64 pa);

/* ---- page LRU (kernel/mm/reclaim.c) */
void lru_add(u64 pa, bool anon);
void lru_del(u64 pa);
u32 lru_file_pages(void);   /* advisory count, read without the lock */
u32 lru_anon_pages(void);
/* Evict up to `nr` clean unreferenced file pages.  Task context only. */
u32 lru_reclaim(u32 nr);
u64 lru_file_discardable(void);

/* ---- watermarks (kernel/mm/reclaim.c) */
void mm_watermarks_init(void);
u64 mm_free_pages(void);        /* frames the buddy can hand out now */
u64 mm_available_pages(void);   /* free + clean unreferenced cache pages */
u64 mm_watermark(int which);    /* 0 min, 1 low, 2 high */
bool mm_pressure_low(void);     /* free < low */


/* ---- order-0 frame reference counts */
void pmm_ref(u64 pa);      /* one more owner (fork shares a frame) */
u16 pmm_refcount(u64 pa);  /* current owners (ktest pins the semantics) */
void pmm_inject_oom(int n);
#define pmm_alloc()  pmm_alloc_order(0)
#define pmm_free(pa) pmm_free_order((pa), 0)

/* ---- out-of-memory killer (kernel/mm/oom.c) */
struct task;
struct task *oom_select_victim(void); /* the heuristic, pure: biggest mem_pages */
bool oom_kill_largest(void);          /* choose + SIGKILL + report + latch */
void oom_frame_granted(void);         /* a frame went out: the next shortage may kill */

u32 reclaim_pages(u32 nr);
bool mm_reclaim_active(void);
/* Start kswapd and the flusher.  Idempotent; BSP idle loop only. */
void reclaim_threads_start(void);

/* ---- kernel heap (kernel/mm/kheap.c) */
#define KHEAP_NBINS 9
void kheap_init(void);
void *kmalloc(size_t n);
void *kmalloc_or_panic(size_t n);
void kfree(void *p);
int kheap_bin_of(size_t n);  /* bin a size maps to; >= KHEAP_NBINS = no bin */
u64 kheap_used_bytes(void);  /* bytes handed out (test snapshots this) */
u32 kheap_trim(void);
#ifdef CONFIG_KTEST
u64 kheap_cached_bytes(void);
#endif

/* ---- virtual memory (kernel/mm/vmm.c) */
void vmm_init(void); /* fills heap window, switches cr3 */
u64 master_pml4_phys(void);
void vmm_heap_region(u64 *phys_out, u64 *size_out);
u64 vmm_new_user_aspace(void); /* pml4 phys for a process; 0 if there is no
                                * frame for the root */
void vmm_destroy_user_aspace(struct mm_struct *mm, u64 pml4);
int vmm_map_user(u64 pml4, u64 va, u64 pa, bool writable, bool user, bool exec);
u64 vmm_unmap_user(u64 pml4, u64 va); /* returns freed pa or 0 */
void vmm_reclaim_empty_tables(u64 pml4, u64 va);
u64 vmm_translate_in(u64 pml4, u64 va);
u64 vmm_user_pte(u64 pml4, u64 va);
int vmm_user_pte_write(u64 pml4, u64 va, u64 pte);
u64 vmm_user_pte_raw(u64 pml4, u64 va); /* leaf value even when not present */
int vmm_user_pte_store(u64 pml4, u64 va, u64 val);
bool vmm_writable_in(u64 root, u64 va);
void vmm_switch_to(u64 root);
/* P1 tagged switch: CR3[11:0] = pcid (requires CR4.PCIDE on every cpu). */
void vmm_switch_to_pcid(u64 root, u16 pcid);
/* P1: INVPCID.type=1 -- drop every non-global translation tagged with
 * `pcid` on THIS cpu.  Requires CPUID.INVPCID; only called when PCID is on. */
void invpcid_single_context(u64 pcid);
u16 pcid_alloc(void); /* 1..0x7FF, bit11 (KTAG) reserved; 0 = exhausted */
void pcid_free(u16 pcid); /* caller must have run tlb_flush_pcid_all_cpus */
/* P2 KPTI: allocate the user-only CR3 root for `root` (mirrors its USER_SLOT
 * subtree + the trampoline PDPT at [511]); 0 when PTI is off or OOM. */
u64 vmm_new_uroot(u64 root);
/* Re-sync uroot[255] with pml4[255] (the shared user subtree pointer moves
 * on first map / full reclaim / exec rebuild). */
void vmm_uroot_sync(struct mm_struct *mm);
/* P2: (re)fill this cpu's PTI CR3 slots for task t (switch_to + exec). */
void pti_refresh_current(struct task *t);
/* P2: INVPCID.type=2 -- drop every non-global translation on THIS cpu,
 * regardless of PCID tag (needed once user-tagged entries exist). */
void invpcid_all_non_global(void);
/* P2: per-cpu trampoline/TSS setup; no-op unless PTI is on. */
void pti_cpu_init(u32 cpu);
bool vmm_is_user_range(u64 lo, u64 hi);
int dup_user_aspace(u64 src, u64 dst);
u64 vmm_count_user_pages(u64 root);

#define PG_P   0x001
#define PG_W   0x002
#define PG_U   0x004
#define PG_PWT 0x008
#define PG_PCD 0x010
#define PG_D   0x040
#define PG_PS  0x080
#define PG_G   0x100 /* global: survives every CR3 write, dropped only by invlpg */
#define PG_COW 0x200
#define PG_DEV 0x400
#define PG_PAT PG_PS

#define PG_NX  0x8000000000000000ULL /* XD: needs EFER.NXE */


#define PTE_PA_MASK 0x000FFFFFFFFFF000ULL

void vmm_map_kernel_page(u64 va, u64 pa, u64 flags);

#define KSTACK_PD_BASE 144
#define KSTACK_VMA     0xffffffff92000000UL
u64 vmm_unmap_kernel_page(u64 va);

#ifdef __cplusplus
}
#endif
