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

#include <apic.h>
#include <acpi.h>
#include <cpu.h>
#include <sys/klog.h>
#include <io.h>
#include <mm/mm.h>
#include <console.h>
#include <sys/sched.h> /* cpu_table + the irq affinity table */

#define LAPIC_VA  DEV_VMA            /* 0xFFFFFFFF90000000 */
#define IOAPIC_VA (DEV_VMA + 0x1000) /* 0xFFFFFFFF90001000 */

#define MSR_X2APIC 0x800UL

volatile u32 *lapic_base;

static bool s_x2apic;


void apic_write(u32 reg, u32 val)
{
    if (s_x2apic) { wrmsr(MSR_X2APIC + (reg >> 4), val); return; }
    lapic_base[reg / 4] = val;
}

u32 apic_read(u32 reg)
{
    if (s_x2apic) return (u32)rdmsr(MSR_X2APIC + (reg >> 4));
    return lapic_base[reg / 4];
}

void apic_eoi(void)
{ apic_write(LAPIC_EOI, 0); }

static void apic_mode_settle(void)
{
    u64 base = rdmsr(MSR_IA32_APIC_BASE);

    if (!(base & (1UL << 10)) && cpu_has_x2apic())
        base |= (1UL << 10);
    base |= (1UL << 11); /* APIC Global Enable */
    wrmsr(MSR_IA32_APIC_BASE, base);

    s_x2apic = (base & (1UL << 10)) != 0;
}

void apic_enable(void)
{
    apic_mode_settle(); /* must precede the register write below */
    apic_write(LAPIC_SPURIOUS, 0x100 | 0xFF); /* enable + spurious vector 0xFF */
}

u32 apic_get_id(void)
{
    if (s_x2apic) return (u32)rdmsr(MSR_X2APIC + (LAPIC_ID >> 4));
    return apic_read(LAPIC_ID) >> 24;
}

void apic_init(void)
{
    u64 base = rdmsr(MSR_IA32_APIC_BASE);
    u64 phys = base & 0xFFFFFF000UL;

    apic_mode_settle();

    if (!s_x2apic) {
        vmm_map_kernel_page(LAPIC_VA, phys, PG_PCD);
        lapic_base = (volatile u32 *)LAPIC_VA;
    }

    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);

    apic_enable();

    apic_write(LAPIC_TPR, 0);

    apic_write(LAPIC_LVT_TIMER, 0x10000); /* masked */
    apic_write(LAPIC_LVT_THERMAL, 0x10000);
    apic_write(LAPIC_LVT_PMC, 0x10000);
    apic_write(LAPIC_LVT_LINT0, 0x10000);
    apic_write(LAPIC_LVT_LINT1, 0x10000);
    apic_write(LAPIC_LVT_ERROR, 0x10000);

    klogf(LOG_DEBUG, "[apic] %s base=%p ID=%u\n", s_x2apic ? "x2APIC MSR" : "MMIO",
          (void *)phys, apic_get_id());
}


static void icr_send(u32 dest_apic_id, u32 low)
{
    if (s_x2apic) {
        while (rdmsr(MSR_X2APIC + (LAPIC_ICR_LOW >> 4)) & (1u << 12));
        wrmsr(MSR_X2APIC + (LAPIC_ICR_LOW >> 4),
              ((u64)dest_apic_id << 32) | low);
        return;
    }
    while (apic_read(LAPIC_ICR_LOW) & (1 << 12));
    apic_write(LAPIC_ICR_HIGH, dest_apic_id << 24);
    apic_write(LAPIC_ICR_LOW, low);
}

void apic_send_ipi(u32 dest_apic_id, u32 vector, u32 delivery, u32 level)
{
    icr_send(dest_apic_id, vector | (delivery << 8) | (level << 14));
}

void apic_send_init_ipi(u32 dest_apic_id)
{
    icr_send(dest_apic_id, (5 << 8) | (1 << 14) | (1 << 15));
}

void apic_send_sipi(u32 dest_apic_id, u32 vector)
{ apic_send_ipi(dest_apic_id, vector, 6, 1); /* SIPI */ }

static volatile u32 *ioapic_base;

static struct {
    u64 aff;
    u8 routed;
} irq_routes[NR_IRQ_LINES];

static u32 ioapic_read(u32 reg)
{
    ioapic_base[0] = reg;
    return ioapic_base[4];
}

static void ioapic_write(u32 reg, u32 val)
{
    ioapic_base[0] = reg;
    ioapic_base[4] = val;
}

void ioapic_init(void)
{
    u32 phys = acpi_ioapic_base();
    if (!phys) phys = (u32)IOAPIC_BASE;

    vmm_map_kernel_page(IOAPIC_VA, phys, PG_PCD);
    ioapic_base = (volatile u32 *)IOAPIC_VA;

    u32 ver = ioapic_read(IOAPIC_VER);
    u32 max = (ver >> 16) & 0xFF;
    if (max == 0) max = 23;
    klogf(LOG_DEBUG, "[ioapic] base=%p version=%u max_irq=%u\n", (void *)(u64)phys,
          ver & 0xFF, max);

    /* mask all IRQ lines */
    for (u32 i = 0; i <= max; i++) ioapic_mask_irq(i);
}

void ioapic_set_irq(u32 irq, u32 vector, u32 dest_apic_id)
{
    u32 base = IOAPIC_REDIR_BASE + irq * 2;
    ioapic_write(base, vector);                      /* low: vector */
    ioapic_write(base + 1, (u32)dest_apic_id << 24); /* high: dest APIC ID */

    if (irq < NR_IRQ_LINES) {
        u64 bit = 1; /* the BSP is the fallback before cpu_table is filled */
        for (u32 i = 0; i < MAX_CPUS; i++)
            if (cpu_table[i].started && cpu_table[i].apic_id == dest_apic_id) {
                bit = 1ULL << i;
                break;
            }
        irq_routes[irq].aff = bit;
        irq_routes[irq].routed = 1;
    }
}

static u64 irq_online_mask(void)
{
    u64 m = 0;
    for (u32 i = 0; i < MAX_CPUS; i++)
        if (cpu_table[i].started) m |= 1ULL << i;
    return m;
}

bool irq_line_routed(u32 irq)
{ return irq < NR_IRQ_LINES && irq_routes[irq].routed; }

u64 irq_get_affinity(u32 irq)
{ return irq < NR_IRQ_LINES ? irq_routes[irq].aff : 0; }

int irq_set_affinity(u32 irq, u64 mask)
{
    if (irq >= NR_IRQ_LINES || !irq_routes[irq].routed) return LNXRM_EINVAL;

    u64 online = irq_online_mask();
    if (!online) online = 1;
    if (!mask) mask = online;
    mask &= online;
    if (!mask) return LNXRM_EINVAL;

    u32 cpu = 0;
    while (cpu < MAX_CPUS && !(mask & (1ULL << cpu))) cpu++;
    if (cpu >= MAX_CPUS) return LNXRM_EINVAL;

    u32 apic = cpu_table[cpu].apic_id;
    ioapic_mask_irq(irq);
    ioapic_set_irq(irq, 32 + irq, apic);
    ioapic_unmask_irq(irq);
    irq_routes[irq].aff = 1ULL << cpu;
    return 0;
}

void ioapic_mask_irq(u32 irq)
{
    u32 base = IOAPIC_REDIR_BASE + irq * 2;
    ioapic_write(base, ioapic_read(base) | (1 << 16));
}

void ioapic_unmask_irq(u32 irq)
{
    u32 base = IOAPIC_REDIR_BASE + irq * 2;
    ioapic_write(base, ioapic_read(base) & ~(1 << 16));
}
