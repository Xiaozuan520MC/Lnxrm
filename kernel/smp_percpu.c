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


LNXRM_STATIC_ASSERT(offsetof(struct cpu_info, entry_stack_top) == 0,
                    "entry64.S CPU_OFF_ENTRY_STACK_TOP must stay 0");
LNXRM_STATIC_ASSERT(offsetof(struct cpu_info, entry_scratch) == 8,
                    "entry64.S CPU_OFF_ENTRY_SCRATCH must stay 8");
LNXRM_STATIC_ASSERT(offsetof(struct cpu_info, pti_kcr3) == 16,
                    "entry64.S CPU_OFF_PTI_KCR3 must stay 16");
LNXRM_STATIC_ASSERT(offsetof(struct cpu_info, pti_ucr3) == 24,
                    "entry64.S CPU_OFF_PTI_UCR3 must stay 24");
LNXRM_STATIC_ASSERT(offsetof(struct cpu_info, cur_kstack_top) == 32,
                    "entry64.S CPU_OFF_CUR_KSTACK_TOP must stay 32");

/* P2 KPTI: per-cpu trampoline stack.  With PTI on, TSS.rsp0 points here so
 * a ring3 interrupt/syscall builds its frame on a page that is mapped in
 * BOTH the kernel CR3 and the user CR3; entry64.S then copies the frame to
 * the task's real kernel stack.  One page per cpu, page-aligned so the
 * pti_init mapping can treat it as a plain range. */
u8 entry_tramp[MAX_CPUS][4096] __attribute__((aligned(4096)));

struct cpu_info cpu_table[MAX_CPUS] __attribute__((aligned(CPU_DATA_SIZE)));

static u64 cpu_get_gs_base(void)
{ return rdmsr(MSR_IA32_GS_BASE); }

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


    c->runq_head.pid = 0;
    c->runq_head.state = T_UNUSED;
    c->runq_head.rq_next = &c->runq_head;
}


extern u8 trampoline_start[];
extern u8 trampoline_end[];

static u8 ap_stacks[MAX_CPUS][KSTACK_SIZE] __attribute__((aligned(PAGE_SIZE)));

/* ---- Spinlock for serializing AP startups ---- */
static spinlock_t smp_lock = SPINLOCK_INIT;

static u32 s_online_count = 1; /* BSP is always online */
static u32 s_next_cpu_id = 1;

u32 smp_online_count(void)
{ return s_online_count; }

struct cpu_info *cpu_info_at(u32 id)
{ return id < MAX_CPUS ? &cpu_table[id] : NULL; }

/* ---- Trampoline shared data */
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

static bool ap_startup(u32 apic_id, u32 cpu_id, u64 pml4_phys)
{
    u64 flags;
    spin_lock_irqsave(&smp_lock, &flags);

    /* Fill the shared data block before any IPI leaves */
    u64 stack_top = (u64)&ap_stacks[cpu_id][KSTACK_SIZE];
    u64 gdt_packed = (u64)AP_GDT_LIMIT | ((u64)AP_GDT_PHYS << 16);
    u64 ap_main_va = (u64)ap_main;

    trampoline_setup(pml4_phys, stack_top, cpu_id, gdt_packed, ap_main_va);

    apic_send_init_ipi(apic_id);
    mdelay(10);

    apic_send_sipi(apic_id, 0x08);
    mdelay(2);

    if (!trampoline_is_ready()) {
        apic_send_sipi(apic_id, 0x08);
        mdelay(2);
    }

    if (!trampoline_is_ready()) {
        apic_send_sipi(apic_id, 0x08);
        mdelay(2);
    }

    for (u32 i = 0; i < AP_STARTUP_TIMEOUT_MS && !trampoline_is_ready(); i++)
        mdelay(1);

    bool ok = trampoline_is_ready() != 0;
    if (!ok) {
        if (trampoline_is_ready()) {
            ok = true;
        } else {
            apic_send_init_ipi(apic_id);
            mdelay(10);
            trampoline_clear();
        }
    }

    spin_unlock_irqrestore(&smp_lock, flags);
    return ok;
}

static void reschedule_ipi_handler(void)
{
    this_cpu_data()->need_resched = true;
}

static void stop_ipi_handler(void)
{
    for (;;) { __asm__ volatile("cli; hlt"); }
}


void smp_init(void)
{
    u64 pml4 = master_pml4_phys();
    copy_trampoline();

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


void ap_main(u32 ap_id)
{
    fb_memtype_program();

    struct cpu_info *c = &cpu_table[ap_id];
    c->id = ap_id;
    c->bsp = false;
    c->need_resched = false;
    c->started = false;

    apic_enable();
    c->apic_id = apic_get_id();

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

    cpu_protect_init();

    /* P2 KPTI: fix TSS.rsp0/entry_stack_top on the trampoline stack before
     * ring 3 can ever be reached on this cpu.  No-op when PTI is off. */
    {
        extern void pti_cpu_init(u32 cpu);
        pti_cpu_init(ap_id);
    }

    c->runq_head.pid = 0;
    c->runq_head.state = T_UNUSED;
    c->runq_head.rq_next = &c->runq_head;
    c->runq_head.rq_cpu = -1;
    c->need_resched = false;

    apic_write(LAPIC_TPR, 0);

    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);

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

    for (;;) {
        sched_pull_one();
        schedule();
        __asm__ volatile("sti; hlt");
    }
}
