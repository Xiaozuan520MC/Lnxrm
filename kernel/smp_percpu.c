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

/* Per-CPU data and SMP bring-up, in one file because they are two halves of
 * the same story: cpu_set_gs_base()/cpu_init_percpu() are the first thing
 * every AP runs, and this_cpu_data() is what the rest of bring-up -- and
 * every later interrupt -- dereferences.  Reading "one CPU, from reset to
 * scheduling" top to bottom is the point of the merge: the table and its
 * GS-based accessors first, AP startup second. */
#include <sys/percpu.h>
#include <sys/smp.h>
#include <apic.h>
#include <acpi.h>
#include <sys/klog.h>
#include <mm/mm.h>
#include <cpu.h>
#include <console.h>
#include <framebuffer.h>
#include <sys/sched.h>
#include <io.h>
#include <sys/spinlock.h>

/* ================= per-CPU data ================= */

/* arch/x86_64/boot/entry64.S reads entry_stack_top and entry_scratch straight
 * out of GS using its own %defines (CPU_OFF_ENTRY_STACK_TOP /
 * CPU_OFF_ENTRY_SCRATCH).  Two files spelling the same offset is how an
 * asm/C contract drifts, so the numbers are asserted here, where the
 * compiler can see the struct: change the layout and the build stops instead
 * of entry_SYSCALL_64 loading RSP from whatever now sits at offset 0. */
LNXRM_STATIC_ASSERT(offsetof(struct cpu_info, entry_stack_top) == 0,
                    "entry64.S CPU_OFF_ENTRY_STACK_TOP must stay 0");
LNXRM_STATIC_ASSERT(offsetof(struct cpu_info, entry_scratch) == 8,
                    "entry64.S CPU_OFF_ENTRY_SCRATCH must stay 8");

struct cpu_info cpu_table[MAX_CPUS] __attribute__((aligned(CPU_DATA_SIZE)));

/* Read GS base from MSR. */
static u64 cpu_get_gs_base(void)
{ return rdmsr(MSR_IA32_GS_BASE); }

/* Publish this CPU's kernel GS base, and initialise the shadow SWAPGS
 * exchanges it with.  Both writes belong together: leaving
 * IA32_KERNEL_GS_BASE at whatever the previous occupant of the MSR left --
 * or at the hardware reset value 0 that nothing writes otherwise -- means
 * the first SWAPGS out of ring 0 hands ring 3 a stale
 * base and, worse, the next SWAPGS back in hands the kernel that same stale
 * value as its per-CPU pointer.  Zero is the right initial user GS: this
 * ABI gives ring 3 nothing to put there, and arch_prctl(ARCH_SET_GS) is the
 * only writer from now on.
 *
 * Called once per CPU at bring-up (main.c for the BSP, gdt_init_cpu after
 * a GDT reload, ap_main for every AP) -- never while a user GS is live,
 * which is what makes resetting the shadow here safe. */
void cpu_set_gs_base(u64 base)
{
    wrmsr(MSR_IA32_GS_BASE, base);
    wrmsr(MSR_IA32_KERNEL_GS_BASE, 0);
}

struct cpu_info *this_cpu_data(void)
{ return (struct cpu_info *)cpu_get_gs_base(); }

void cpu_init_percpu(u32 cpu_id, u32 apic_id)
{
    struct cpu_info *c = &cpu_table[cpu_id];
    memset(c, 0, sizeof(*c));
    c->id = cpu_id;
    c->apic_id = apic_id;
    c->bsp = (cpu_id == 0);
    c->started = true;
    c->_current = NULL;
    c->need_resched = false;

    /* Set GS base so this_cpu_data() works for the current CPU. */
    /* NOTE: this must also be done after gdt_init() because mov gs,ax
     * in gdt_reload can reset the hidden base from the GDT entry. */

    /* per-CPU run queue: circular singly linked list via rq_next */
    c->runq_head.pid = 0;
    c->runq_head.state = T_UNUSED;
    c->runq_head.rq_next = &c->runq_head;
}

/* ================= SMP bring-up ================= */

/* Trampoline entry/exit (arch/x86_64/boot/trampoline.S) */
extern u8 trampoline_start[];
extern u8 trampoline_end[];

/* ---- Per-AP kernel stacks ---- */
static u8 ap_stacks[MAX_CPUS][KSTACK_SIZE] __attribute__((aligned(PAGE_SIZE)));

/* ---- Spinlock for serializing AP startups ---- */
static spinlock_t smp_lock = SPINLOCK_INIT;

/* ---- SMP state ---- */
static u32 s_online_count = 1; /* BSP is always online */
static u32 s_next_cpu_id = 1;

u32 smp_online_count(void)
{ return s_online_count; }

struct cpu_info *cpu_info_at(u32 id)
{ return id < MAX_CPUS ? &cpu_table[id] : NULL; }

/* ---- Trampoline shared data ----
 * The block arch/x86_64/boot/trampoline.S reads at physical 0x9000 -- layout
 * documented with struct trampoline_data in sys/smp.h, must match the
 * assembly exactly (8 x u64).  The struct's fields are volatile, so plain
 * assignments are already ordered accesses; the two SeqCst fences order the
 * handoff: the BSP fills the block then fences BEFORE the IPI can carry it
 * away, and the AP fences BEFORE raising `ready` so everything it
 * initialized is visible to the BSP first. */
static inline struct trampoline_data *tramp(void)
{
    return (struct trampoline_data *)TRAMPOLINE_DATA_PHYS;
}
_Static_assert(sizeof(struct trampoline_data) == 64,
               "shared block is 8 u64 fields (trampoline.S offsets)");

void trampoline_setup(u64 pml4, u64 stack_top, u32 ap_id, u64 gdt_packed, u64 ap_main_va)
{
    struct trampoline_data *p = tramp();
    p->page_dir = pml4;
    p->stack_top = stack_top;
    p->ready = 0;
    p->ap_id = ap_id;
    p->gdt_packed = gdt_packed;
    p->ap_main_va = ap_main_va;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

u32 trampoline_is_ready(void)
{
    return tramp()->ready != 0;
}

void trampoline_signal_ready(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    tramp()->ready = 1;
}

void trampoline_clear(void)
{
    struct trampoline_data *p = tramp();
    p->page_dir = 0;
    p->stack_top = 0;
    p->ready = 0;
    p->ap_id = 0;
    p->gdt_packed = 0;
    p->ap_main_va = 0;
    p->_rsvd0 = 0;
    p->_rsvd1 = 0;
}

/* ---- Helpers ---- */
/* mdelay() lives in arch/x86_64/cpu.c (TSC-calibrated -- see
 * lapic_timer_calibrate). */

/* Build the AP GDT at physical 0x8800 (for trampoline transition only). */
static void setup_ap_gdt(void)
{
    u64 *gdt = (u64 *)AP_GDT_PHYS;
    gdt[0] = 0x0000000000000000ULL; /* null */
    gdt[1] = 0x00CF9A000000FFFFULL; /* 32-bit kernel code */
    gdt[2] = 0x00CF92000000FFFFULL; /* kernel data */
    gdt[3] = 0x00AF9A000000FFFFULL; /* 64-bit kernel code */
    gdt[4] = 0x00CF92000000FFFFULL; /* kernel data (LM) */
}

/* Copy trampoline code to low memory and clear the shared data block. */
static void copy_trampoline(void)
{
    u32 len = (u32)(trampoline_end - trampoline_start);
    memcpy((void *)TRAMPOLINE_CODE_PHYS, trampoline_start, len);
    trampoline_clear();
    setup_ap_gdt();
}

/* Send INIT-SIPI-SIPI to a specific AP and wait for readiness -- the WHOLE
 * attempt (including the timeout poll) under smp_lock, so a slow AP cannot
 * wake up in the middle of the NEXT attempt and consume that attempt's
 * shared block.
 * Returns true if AP became ready within timeout. */
static bool ap_startup(u32 apic_id, u32 cpu_id, u64 pml4_phys)
{
    u64 flags;
    spin_lock_irqsave(&smp_lock, &flags);

    /* Fill the shared data block before any IPI leaves */
    u64 stack_top = (u64)&ap_stacks[cpu_id][KSTACK_SIZE];
    u64 gdt_packed = (u64)AP_GDT_LIMIT | ((u64)AP_GDT_PHYS << 16);
    /* Pass the VIRTUAL address of ap_main -- the function's code references
     * globals via high-half RIP-relative addressing, so calling via physical
     * address would break all data accesses. */
    u64 ap_main_va = (u64)ap_main;

    trampoline_setup(pml4_phys, stack_top, cpu_id, gdt_packed, ap_main_va);

    /* INIT IPI (level assert) */
    apic_send_init_ipi(apic_id);
    mdelay(10);

    /* SIPI: vector 0x08 => physical 0x8000 (trampoline start) */
    apic_send_sipi(apic_id, 0x08);
    mdelay(2);

    /* Second SIPI if AP hasn't responded yet */
    if (!trampoline_is_ready()) {
        apic_send_sipi(apic_id, 0x08);
        mdelay(2);
    }

    /* Third SIPI attempt (some hardware needs it) */
    if (!trampoline_is_ready()) {
        apic_send_sipi(apic_id, 0x08);
        mdelay(2);
    }

    /* Wait for AP to signal ready (polling with timeout) */
    for (u32 i = 0; i < AP_STARTUP_TIMEOUT_MS && !trampoline_is_ready(); i++)
        mdelay(1);

    bool ok = trampoline_is_ready() != 0;
    if (!ok) {
        /* The poll above has 1 ms granularity and the recovery INIT below
         * resets the core unconditionally -- look once more before firing
         * it, in case `ready` flipped in the last tick. */
        if (trampoline_is_ready()) {
            ok = true;
        } else {
            /* This attempt failed.  A slow AP may still be MID-FLIGHT: it
             * would wake after we moved on, read the NEXT attempt's block
             * and claim the wrong logical id.  INIT parks any such core
             * back in Wait-for-SIPI (x2APIC-supported delivery, same as
             * xAPIC), and clearing the block wipes the stale state. */
            apic_send_init_ipi(apic_id);
            mdelay(10);
            trampoline_clear();
        }
    }

    spin_unlock_irqrestore(&smp_lock, flags);
    return ok;
}

/* ---- Reschedule IPI handler ---- */
static void reschedule_ipi_handler(void)
{
    /* Record the request; isr_common() runs sched_maybe_preempt() when
     * returning to ring 3 (or the interrupted idle loop calls
     * schedule() itself after hlt), so the idle CPU actually picks up
     * whatever runqueue_add() just put on its queue. */
    this_cpu_data()->need_resched = true;
}

/* ---- Stop IPI handler ---- */
static void stop_ipi_handler(void)
{
    /* Halt this CPU indefinitely. */
    for (;;) { __asm__ volatile("cli; hlt"); }
}

/* ---- SMP bring-up (called once, on the BSP) ---- */

void smp_init(void)
{
    u64 pml4 = master_pml4_phys();
    copy_trampoline();

    /* Register IPI handlers */
    ipi_handler_install(IPI_VECTOR_RESCHEDULE, reschedule_ipi_handler);
    ipi_handler_install(IPI_VECTOR_STOP, stop_ipi_handler);
    ipi_handler_install(IPI_VECTOR_TLB, tlb_ipi_handler);

    klogf(LOG_DEBUG, "[smp] BSP online, APIC ID=%u\n", apic_get_id());

    s_next_cpu_id = 1;
    s_online_count = 1;

    u32 ids[MAX_CPUS];
    u32 n = acpi_collect_ap_ids(ids, MAX_CPUS);
    u32 bsp_id = apic_get_id();

    if (n > 0) {
        for (u32 i = 0; i < n && s_next_cpu_id < MAX_CPUS; i++) {
            if (ids[i] == bsp_id) continue; /* skip ourselves */
            if (ap_startup(ids[i], s_next_cpu_id, pml4)) {
                s_next_cpu_id++;
                s_online_count++;
            }
        }
    } else {
        u32 consecutive_fails = 0;
        for (u32 try_id = 1; try_id < MAX_CPUS && consecutive_fails < 2; try_id++) {
            if (ap_startup(try_id, s_next_cpu_id, pml4)) {
                s_next_cpu_id++;
                s_online_count++;
                consecutive_fails = 0;
            } else {
                consecutive_fails++;
            }
        }
    }

    kprintf("[smp] %u CPUs online\n", s_online_count);
}

/* ---- AP entry point ---- */

void ap_main(u32 ap_id)
{
    /* The LFB's memory type is per logical processor: IA32_PAT gets its
     * own WC slot here, and this core adopts the BSP's MTRR state (an AP's
     * reset MTRRs are its own; unsynced, this core could resolve the LFB
     * PTE to a different type than the BSP stores with).  Both must settle
     * before anything here can touch the framebuffer -- the kprintfs below,
     * panic's flip -- so every CPU stores to the LFB with the same type.
     * See fb_memtype_program(). */
    fb_memtype_program();

    struct cpu_info *c = &cpu_table[ap_id];
    c->id = ap_id;
    c->bsp = false;
    c->need_resched = false;
    /* Mark started only AFTER the idle task exists: preferred_cpu()
     * must never pick a half-initialized cpu (idle==NULL) as a target.
     * Every field of this slot is set HERE and nowhere else. */
    c->started = false;

    /* Settle THIS core's LAPIC access mode first: apic_get_id() and every
     * later register access go through the x2APIC-vs-MMIO accessors keyed
     * off s_x2apic, which apic_enable() derives from this core's own
     * MSR (it may switch an xAPIC-left core to x2APIC -- and MSR 0x800+
     * would #GP if touched while still in xAPIC mode, so the mode has to
     * be settled before any access). */
    apic_enable();
    c->apic_id = apic_get_id();

    /* gdt_init_cpu() ends with gdt_reload() which does mov gs,ax and
     * (on QEMU TCG) resets the hidden GS base from the GDT entry,
     * zeroing whatever cpu_set_gs_base() wrote. Install our GDT FIRST,
     * then set GS, so this_cpu_data() stays valid for the rest of AP
     * bring-up and for every later interrupt. */
    gdt_init_cpu((int)ap_id);

    cpu_set_gs_base((u64)c);

    idt_init();

    u64 cr0, cr4;
    __asm__ volatile("mov %%cr0,%0" : "=r"(cr0));
    cr0 &= ~(CR0_EM | CR0_TS); /* EM=0, TS=0 (TS must be clear or
                                * any SSE/x87 insn #XM's) */
    cr0 |= CR0_MP | CR0_NE;    /* MP=1 NE=1 */
    __asm__ volatile("mov %0,%%cr0" ::"r"(cr0));
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    cr4 |= CR4_OSFXSR | CR4_OSXMMEXCPT;
    __asm__ volatile("mov %0,%%cr4" ::"r"(cr4));

    /* CR0.WP (trampoline.S already set it with paging; make it explicit)
     * + CPUID-gated CR4.SMEP.  Must happen BEFORE started=true: an AP may
     * only ever schedule user tasks once it refuses to execute them at
     * CPL=0 and honors read-only mappings for its own stores. */
    cpu_protect_init();

    /* Receipt for the AP half of the mitigation: without this line only the
     * BSP's cpu_init() prints its CR0/CR4, and a silently-skipped
     * cpu_protect_init() on the AP path would be invisible in the boot log
     * (SMEP is a set-and-enforce bit: user space can never observe it).
     * kprintf is print_lock-guarded, so the two APs cannot interleave. */
    c->runq_head.pid = 0;
    c->runq_head.state = T_UNUSED;
    c->runq_head.rq_next = &c->runq_head;
    c->runq_head.rq_cpu = -1;
    c->need_resched = false;

    apic_write(LAPIC_TPR, 0);

    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);

    /* Create this CPU's idle task and install it as current BEFORE
     * setting started=true, so preferred_cpu() only ever sees a CPU
     * with a fully-built idle context. _current == idle lets us be
     * selected; the first schedule() away will swtch() and save this
     * AP's boot stack into idle->ctx.sp. */
    struct task *idle = sched_create_idle((int)ap_id);
    if (!idle) panic("AP%u: cannot allocate idle task", ap_id);
    c->idle = idle;
    c->_current = idle;

    c->started = true;

    trampoline_signal_ready();

    {
        u64 c0, c4;
        __asm__ volatile("mov %%cr0,%0" : "=r"(c0));
        __asm__ volatile("mov %%cr4,%0" : "=r"(c4));
        kprintf("[cpu] AP%u CR0.WP=%d CR4.SMEP=%d CR4.SMAP=%d (SMEP/SMAP cpuid=%d/%d)\n",
                ap_id, (int)((c0 & CR0_WP) != 0), (int)((c4 & CR4_SMEP) != 0),
                (int)((c4 & CR4_SMAP) != 0), (int)cpu_has_smep(),
                (int)cpu_has_smap());
    }

    lapic_timer_start(32, HZ);

    klogf(LOG_DEBUG, "[smp] AP%u online (APIC ID=%u)\n", ap_id, c->apic_id);

    /* Same idle protocol as the BSP: pull work from a busy peer, then
     * schedule (picks up anything already queued for us), then sti;hlt
     * until the next IPI/tick. */
    for (;;) {
        sched_pull_one();
        schedule();
        __asm__ volatile("sti; hlt");
    }
}
