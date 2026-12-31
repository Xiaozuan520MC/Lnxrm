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

#include <cpu.h>
#include <apic.h>
#include <console.h>
#include <framebuffer.h>
#include <mm/mm.h>
#include <sys/sched.h>
#include <io.h>
#include <sys/percpu.h>
#include <fs/disk.h>

/* ---- selectors (keep in sync with setup.asm / entry64.S) */
#define NGDT 8

struct tss_entry {
    u32 rsv0;
    u64 rsp0;
    u64 rsp1, rsp2;
    u64 rsv1;
    u64 ist[7];
    u64 rsv2;
    u16 iopb;
    u16 rsv3;
} __attribute__((packed));

struct cpu_gdt {
    u64 gdt[NGDT];
    struct tss_entry tss;
    struct gdtr gdtr;
};

static struct cpu_gdt cpu_gdt_tab[MAX_CPUS];

static u8 df_istack[MAX_CPUS][8192] __attribute__((aligned(16)));

static void gdt_fill_one(struct cpu_gdt *cg)
{
    u64 *e = cg->gdt;
    e[0] = 0;
    e[1] = 0x00AF9A000000FFFF; /* 0x08 KCODE L=1 */
    e[2] = 0x00CF92000000FFFF; /* 0x10 KDATA */
    e[3] = 0x00CFAA000000FFFF; /* 0x18 UCODE32 placeholder (SYSRET reads its SS base as +8 = e[4]) */
    e[4] = 0x00CFF2000000FFFF; /* 0x20 UDATA DPL=3 -> SYSRET SS = 0x23 */
    e[5] = 0x00AFFA000000FFFF; /* 0x28 UCODE L=1 DPL=3 -> SYSRET CS = 0x2B */

    u64 b = (uptr)&cg->tss;
    e[6] = ((sizeof(cg->tss) - 1) & 0xFFFFULL) | ((b & 0xFFFFULL) << 16) |
           (((b >> 16) & 0xFFULL) << 32) | (0x89ULL << 40) | (((b >> 24) & 0xFFULL) << 56);
    e[7] = b >> 32;

    memset(&cg->tss, 0, sizeof(cg->tss));
    cg->tss.iopb = sizeof(cg->tss);
    cg->gdtr.limit = sizeof(cg->gdt) - 1;
    cg->gdtr.base = (uptr)cg->gdt;
}

void gdt_init_cpu(int cpu)
{
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    struct cpu_gdt *cg = &cpu_gdt_tab[cpu];
    gdt_fill_one(cg);
    cg->tss.ist[0] = (u64)df_istack[cpu] + sizeof(df_istack[cpu]);
    gdt_reload(&cg->gdtr);
    tss_load(0x30);
}

void gdt_init(void)
{ gdt_init_cpu(0); }

void tss_set_rsp0(u64 rsp)
{
    extern bool g_pti_on; /* vmm.c: P2 KPTI master switch */
    /* P2 KPTI: with PTI on, TSS.rsp0 is pinned to the per-cpu trampoline
     * stack (mapped in both CR3s) for the life of the cpu; the per-task
     * kernel stack top travels in ci->cur_kstack_top instead. */
    if (g_pti_on) {
        extern u8 entry_tramp[MAX_CPUS][4096];
        struct cpu_info *c = this_cpu_data();
        u32 id = c ? c->id : 0;
        rsp = (u64)entry_tramp[id] + 4096;
    }
    struct cpu_info *ci = this_cpu_data();
    if (!ci) {
        cpu_gdt_tab[0].tss.rsp0 = rsp;
        cpu_table[0].entry_stack_top = rsp;
    } else {
        cpu_gdt_tab[ci->id].tss.rsp0 = rsp;
        ci->entry_stack_top = rsp;
    }
}

struct idt_gate {
    u16 off_lo;
    u16 sel;
    u8 ist;
    u8 type;
    u16 off_mid;
    u32 off_hi;
    u32 zero;
} __attribute__((packed));

static struct idt_gate idt[256];
static struct gdtr idtr;

/* P2 KPTI: pti_init must map the IDT, the GDT/TSS block and the DF stack
 * into the user CR3 (the CPU reads all three through the live page tables
 * on every ring3->ring0 door).  Address/size pairs keep the struct types
 * private to this file. */
char *const idt_va = (char *)idt;
const u64 idt_bytes = sizeof(idt);
char *const gdt_tab_va = (char *)cpu_gdt_tab;
const u64 gdt_tab_bytes = sizeof(cpu_gdt_tab);
char *const df_istack_va = (char *)df_istack;
const u64 df_istack_bytes = sizeof(df_istack);

extern u64 isr_stub_table[];
extern void isr240(void); /* 0xF0 reschedule */
extern void isr241(void); /* 0xF1 */
extern void isr242(void); /* 0xF2 stop */
extern void isr243(void); /* 0xF3 TLB shootdown */

static void set_gate_ist(int v, u64 handler, u8 dpl, u8 ist)
{
    idt[v].off_lo = handler & 0xffff;
    idt[v].sel = 0x08;
    idt[v].ist = (u8)(ist & 7);
    idt[v].type = 0x8E | (dpl << 5);
    idt[v].off_mid = (handler >> 16) & 0xffff;
    idt[v].off_hi = handler >> 32;
    idt[v].zero = 0;
}

static void set_gate(int v, u64 handler, u8 dpl)
{ set_gate_ist(v, handler, dpl, 0); }

void idt_init(void)
{
    for (int v = 0; v <= 48; v++) set_gate(v, isr_stub_table[v], v == 48 ? 3 : 0);
    for (int v = 49; v < 256; v++) set_gate(v, isr_stub_table[19], 0); /* spurious -> catch-all */
    set_gate(128, isr_stub_table[48], 3);                              /* int 0x80 from ring 3 */
    set_gate_ist(8, isr_stub_table[8], 0, 1);
    /* Real IPI gates (must override the isr19 catch-all above). */
    set_gate(0xF0, (u64)isr240, 0);
    set_gate(0xF1, (u64)isr241, 0);
    set_gate(0xF2, (u64)isr242, 0);
    set_gate(0xF3, (u64)isr243, 0);
    idtr.limit = sizeof(idt) - 1;
    idtr.base = (uptr)idt;
    __asm__ volatile("lidt %0" ::"m"(idtr));
}

/* ---- IRQ handler table (dispatched by arch/x86_64/isr.c) ---- */
static irq_handler_t handlers[16];
static const char *irq_names[16];

void irq_install(int irq, irq_handler_t h)
{ handlers[irq] = h; }

irq_handler_t irq_get_handler(int irq)
{
    if (irq >= 0 && irq < 16) return handlers[irq];
    return NULL;
}

void irq_set_name(int irq, const char *name)
{
    if (irq >= 0 && irq < 16) irq_names[irq] = name;
}

const char *irq_get_name(int irq)
{
    return (irq >= 0 && irq < 16) ? irq_names[irq] : NULL;
}

static ipi_handler_t ipi_handlers[4];

void ipi_handler_install(u32 vector, ipi_handler_t h)
{
    if (vector >= 0xF0 && vector <= 0xF3) ipi_handlers[vector - 0xF0] = h;
}

void ipi_dispatch(u32 vector)
{
    if (vector >= 0xF0 && vector <= 0xF3 && ipi_handlers[vector - 0xF0])
        ipi_handlers[vector - 0xF0]();
}

/* ---- PIT (programmed for calibration; IRQ0 does not reach the LAPIC) ---- */
#define PIT_CH0 0x40
#define PIT_CMD 0x43
#define PIT_HZ  1193182

volatile u64 jiffies;

static void pit_handler(struct intr_frame *f)
{
    struct cpu_info *ci = this_cpu_data();
    int kind = (f->cs & 3) == 3 ? CPU_TICK_USER
               : (current && current->pid == 0) ? CPU_TICK_IDLE
                                               : CPU_TICK_SYS;
    __atomic_fetch_add(&ci->ticks[kind], 1, __ATOMIC_RELAXED);
    if (current && current->pid != 0) {
        if (kind == CPU_TICK_USER)
            __atomic_fetch_add(&current->utime_ticks, 1, __ATOMIC_RELAXED);
        else
            __atomic_fetch_add(&current->stime_ticks, 1, __ATOMIC_RELAXED);
    }

    if (ci->bsp) {
        jiffies++;
        fb_tick_flush();
        blk_cache_tick();
    }
    sched_tick();
    sched_maybe_preempt(f);
}

static u32 pit_count(void)
{
    outb(0x43, 0x00); /* latch channel 0 */
    u8 l = inb(PIT_CH0);
    u8 h = inb(PIT_CH0);
    return ((u32)h << 8) | l;
}

void pit_init(u32 hz)
{
    u32 div = PIT_HZ / hz;
    outb(PIT_CMD, 0x34);
    outb(PIT_CH0, div & 0xff);
    outb(PIT_CH0, (div >> 8) & 0xff);
    irq_install(0, pit_handler);
    irq_set_name(0, "timer");
}

/* ---- shared LAPIC timer calibration + TSC rate */
static u32 s_lapic_period;
static u64 s_tsc_per_ms;

u32 lapic_timer_calibrate(void)
{
    u32 div = PIT_HZ / HZ;

    apic_write(LAPIC_LVT_TIMER, 0x10000); /* masked while calibrating */
    apic_write(LAPIC_TIMER_DCR, 0x3);     /* divide by 8 */
    apic_write(LAPIC_TIMER_ICR, 0xFFFFFFFF);

    while (pit_count() > 1000);
    while (pit_count() < div - 1000);
    u32 lap0 = apic_read(LAPIC_TIMER_CCR);
    u64 tsc0 = rdtsc();

    while (pit_count() > 1000);
    while (pit_count() < div - 1000);
    u32 lap1 = apic_read(LAPIC_TIMER_CCR);
    u64 tsc1 = rdtsc();

    u32 period = lap0 - lap1;
    if (period < 1000) period = 100000; /* sanity fallback */
    s_lapic_period = period;

    u64 window_ms = 1000 / HZ;
    u64 tsc_delta = tsc1 - tsc0;
    if (window_ms && tsc_delta > 1000000 && tsc_delta < (1ULL << 62))
        s_tsc_per_ms = tsc_delta / window_ms;
    if (!s_tsc_per_ms) s_tsc_per_ms = 2000000ULL; /* old ~2 GHz assumption */

    return period;
}

void lapic_timer_start(u32 vector, u32 hz)
{
    u32 period = s_lapic_period;
    if (!period) period = lapic_timer_calibrate();

    /* DCR is per-LAPIC: every CPU must set its own divide configuration. */
    apic_write(LAPIC_LVT_TIMER, 0x10000); /* masked while arming */
    apic_write(LAPIC_TIMER_DCR, 0x3);     /* divide by 8 */
    apic_write(LAPIC_LVT_TIMER, vector | LVT_TIMER_PERIODIC);
    apic_write(LAPIC_TIMER_ICR, period);
    kprintf("[lapic] timer vec=%u hz=%u period=%u%s\n", vector, hz, period,
            this_cpu_data()->bsp ? "" : " (AP)");
}

void mdelay(u32 ms)
{
    if (!s_tsc_per_ms) lapic_timer_calibrate();
    u64 start = rdtsc();
    while (rdtsc() - start < (u64)ms * s_tsc_per_ms);
}

u64 tsc_per_ms(void)
{ return s_tsc_per_ms; }

u64 rdmsr(u32 msr)
{
    u32 a, d;
    __asm__ volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(msr));
    return ((u64)d << 32) | a;
}

void wrmsr(u32 msr, u64 v)
{ __asm__ volatile("wrmsr" ::"a"((u32)v), "d"((u32)(v >> 32)), "c"(msr)); }

u64 rdtsc(void)
{
    u32 a, d;
    __asm__ volatile("rdtsc" : "=a"(a), "=d"(d));
    return ((u64)d << 32) | a;
}

bool cpu_has_umip(void)
{
    u32 r[4];
    __asm__ volatile("cpuid"
                     : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(0), "c"(0));
    if (r[0] < 7) return false;
    __asm__ volatile("cpuid"
                     : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(7), "c"(0));
    return (r[2] >> 2) & 1; /* CPUID.(EAX=7,ECX=0):ECX[2] */
}

bool cpu_has_smep(void)
{
    u32 r[4];

    __asm__ volatile("cpuid"
                     : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(0), "c"(0));
    if (r[0] < 7) return false; /* leaf 7 not implemented */
    __asm__ volatile("cpuid"
                     : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(7), "c"(0));
    return (r[1] >> 7) & 1; /* CPUID.(EAX=7,ECX=0):EBX[7] */
}

bool cpu_has_smap(void)
{
    u32 r[4];

    __asm__ volatile("cpuid"
                     : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(0), "c"(0));
    if (r[0] < 7) return false; /* leaf 7 not implemented */
    __asm__ volatile("cpuid"
                     : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(7), "c"(0));
    return (r[1] >> 20) & 1; /* CPUID.(EAX=7,ECX=0):EBX[20] */
}

bool cpu_has_x2apic(void)
{
    u32 r[4];

    __asm__ volatile("cpuid"
                     : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(1), "c"(0));
    return (r[2] >> 21) & 1; /* CPUID.(EAX=1,ECX=0):ECX[21] */
}

bool g_smap = false;
bool g_pcid_on = false;

bool cpu_has_pcid(void)
{
    u32 r[4];
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(1), "c"(0));
    return (r[2] >> 17) & 1; /* CPUID.1:ECX.PCID */
}

bool cpu_has_invpcid(void)
{
    u32 r[4];

    __asm__ volatile("cpuid"
                     : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(0), "c"(0));
    if (r[0] < 7) return false; /* leaf 7 not implemented */
    __asm__ volatile("cpuid"
                     : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(7), "c"(0));
    return (r[1] >> 10) & 1; /* CPUID.(EAX=7,ECX=0):EBX[10] */
}

extern bool nopcid; /* main.c: "nopcid" on the cmdline forces the legacy path */
extern bool g_pti_on; /* vmm.c: P2 KPTI master switch */

extern void entry_SYSCALL_64(void);

void cpu_protect_init(void)
{
    u64 cr0, cr4;

    __asm__ volatile("mov %%cr0,%0" : "=r"(cr0));
    cr0 |= CR0_WP;
    __asm__ volatile("mov %0,%%cr0" ::"r"(cr0) : "memory");

    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    if (cpu_has_smep()) cr4 |= CR4_SMEP; /* else CR4 keeps a reserved bit = #GP */
    if (cpu_has_umip()) cr4 |= CR4_UMIP;
    if (cpu_has_smap()) {
        cr4 |= CR4_SMAP;
        g_smap = true;
    }
    /* PCID (P1): tag CR3 with mm->pcid so a switch keeps the other address
     * spaces warm in the TLB.  Plain CR4 write: with PCIDE still 0, CR3[63]
     * is a reserved bit (KVM #GPs the dance), and enabling PCIDE itself has
     * no CR3 precondition.  bit 63 on later loads (NOCRIT) stays 0 -- it is
     * a per-load bit, not a mode. */
    if (cpu_has_pcid() && cpu_has_invpcid() && !nopcid) {
        cr4 |= CR4_PCIDE;
        g_pcid_on = true;
    }
    __asm__ volatile("mov %0,%%cr4" ::"r"(cr4) : "memory");

    {
        u64 efer = rdmsr(MSR_IA32_EFER);
        if (!(efer & EFER_SCE)) wrmsr(MSR_IA32_EFER, efer | EFER_SCE);
        wrmsr(MSR_STAR, ((u64)0x1B << 48) | ((u64)0x08 << 32)); /* [63:48]=0x1B SYSRET base, [47:32]=0x08 KCODE */
        wrmsr(MSR_LSTAR, (u64)(uptr)entry_SYSCALL_64);
        wrmsr(MSR_SYSCALL_MASK, SYSCALL_RFLAGS_MASK);
    }
}

void cpu_init(void)
{
    {
        u32 r[4], brand32[13] = {0};
        char vendor[13] = "???";
        char *brand = (char *)brand32;

        __asm__ volatile("cpuid"
                         : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                         : "a"(0), "c"(0));
        for (int i = 0; i < 4; i++) {
            vendor[i] = (char)(r[1] >> (8 * i));
            vendor[4 + i] = (char)(r[3] >> (8 * i));
            vendor[8 + i] = (char)(r[2] >> (8 * i));
        }
        vendor[12] = 0;

        __asm__ volatile("cpuid"
                         : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                         : "a"(0x80000000), "c"(0));
        if (r[0] >= 0x80000004) {
            for (u32 leaf = 0x80000002; leaf <= 0x80000004; leaf++) {
                __asm__ volatile("cpuid"
                                 : "=a"(brand32[(leaf - 0x80000002) * 4]),
                                   "=b"(brand32[(leaf - 0x80000002) * 4 + 1]),
                                   "=c"(brand32[(leaf - 0x80000002) * 4 + 2]),
                                   "=d"(brand32[(leaf - 0x80000002) * 4 + 3])
                                 : "a"(leaf), "c"(0));
            }
            brand[48] = 0;
            while (*brand == ' ') brand++; /* brand strings are space-padded */
        }
        kprintf("[cpu] %s, vendor %s\n", brand[0] ? brand : "(no brand)", vendor);
    }

    gdt_init();
    u64 gs_val = (u64)&cpu_table[0];
    cpu_set_gs_base(gs_val);
    kprintf("[cpu] GS base set to %p, rdmsr reads %p\n", gs_val, rdmsr(0xC0000101));
    idt_init();
    apic_init();
    ioapic_init();
    u64 cr0, cr4;
    __asm__ volatile("mov %%cr0,%0" : "=r"(cr0));
    cr0 &= ~(CR0_EM | CR0_TS); /* EM=0 TS=0 */
    cr0 |= CR0_MP | CR0_NE;    /* MP=1 NE=1 */
    __asm__ volatile("mov %0,%%cr0" ::"r"(cr0));
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    cr4 |= CR4_OSFXSR | CR4_OSXMMEXCPT;
    __asm__ volatile("mov %0,%%cr4" ::"r"(cr4));

    cpu_protect_init();
    /* P2: cpu_init's gdt_init() above memset the TSS after pti_init pinned
     * rsp0 on the trampoline stack -- re-pin it (no-op unless PTI is on). */
    pti_cpu_init(0);
    {
        u64 c0, c4;
        __asm__ volatile("mov %%cr0,%0" : "=r"(c0));
        __asm__ volatile("mov %%cr4,%0" : "=r"(c4));
        kprintf("[cpu] CR0.WP=%d CR4.SMEP=%d CR4.SMAP=%d PCIDE=%d (SMEP/SMAP cpuid=%d/%d pcid=%d invpcid=%d)\n",
                (int)((c0 & CR0_WP) != 0), (int)((c4 & CR4_SMEP) != 0),
                (int)((c4 & CR4_SMAP) != 0), (int)((c4 & CR4_PCIDE) != 0),
                (int)cpu_has_smep(), (int)cpu_has_smap(),
                (int)cpu_has_pcid(), (int)cpu_has_invpcid());
    }
}
