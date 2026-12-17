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

/* Minimal ACPI discovery: RSDP -> RSDT/XSDT -> MADT, only what SMP and the
 * IOAPIC need.  The RSDP is below 1 MiB and read through the identity map;
 * the tables it points at are not, so acpi_init() copies each one through
 * the one-page bounce window at ACPI_SCRATCH_VA, whose VA MUST stay in
 * PD_HI[108] (see the static assert below). */
#pragma once
#include <types.h>

/* One-page bounce window: acpi.c maps the physical page holding the bytes
 * it needs here, copies them out, and moves on.  vmm_map_kernel_page does
 * the invlpg).  PD_HI[108] — kernel/image slots 0..31, VGA 96, LFB 104..107,
 * device 128, heap 256..271 are taken; vmm.c's alias loop skips this slot
 * for the same reason it skips those.  Keep in sync with kernel/mm/vmm.c.
 *
 * The VA MUST land in PD_HI[108] (ACPI_SCRATCH_PD in vmm.c, which both
 * skips the slot in the alias loop and whose physical range start_kernel
 * reserves out of the buddy).  Pointing it at any other slot makes
 * vmm_map_kernel_page() split that slot's 2 MiB alias and overlay pt[0]
 * with the bounce page -- which silently re-routes every ptable_ptr()
 * access to the first 4 KiB of the slot's physical frame onto the bounce
 * page.  A page-table frame pmm_alloc() happens to place there is then
 * written through the alias into the bounce page while the real frame
 * stays zero, so the CPU's hardware walk of that frame sees "not present"
 * and faults, even though vmm_translate_in() (which walks the same alias)
 * reports it present.  The smoke log caught this as a supervisor #PF in
 * copy_from_user during the systest fork. */
#define ACPI_SCRATCH_VA 0xffffffff8d800000UL
LNXRM_STATIC_ASSERT(PD_SLOT_OF(ACPI_SCRATCH_VA) == 108,
                    "ACPI_SCRATCH_VA must sit in PD_HI[108] (ACPI_SCRATCH_PD)");

#ifdef __cplusplus
extern "C" {
#endif

/* Locate the RSDP in the legacy BIOS areas and parse the MADT.
 * Not fatal when nothing is found — acpi_collect_ap_ids() then reports 0
 * and the caller falls back to probing APIC IDs itself.  Call once,
 * before cpu_init() (ioapic_init() wants the MADT's IOAPIC address). */
void acpi_init(void);

/* Enabled local APIC / x2APIC IDs from the MADT (INCLUDING the BSP's own,
 * deduplicated).  Returns 0 when there is no usable MADT.  Capped at
 * max — entries beyond MAX_CPUS exist on big machines but this kernel
 * cannot start them anyway. */
u32 acpi_collect_ap_ids(u32 *ids, u32 max);

/* First IOAPIC's MMIO address from the MADT, or 0 if unknown — the caller
 * then uses the conventional IOAPIC_BASE. */
u32 acpi_ioapic_base(void);

/* PM1a_CNT I/O port from the FADT ("FACP" table), or 0 when unknown.
 * Writing SLP_TYP=5 (S5) | SLP_EN here asks the platform to power off --
 * QEMU honours it and exits cleanly instead of resetting. */
u32 acpi_pm1a_cnt(void);

/* Enter ACPI mode (SCI_EN) through the FADT's SMI_CMD when firmware asks
 * for it; a no-op when SCI_EN is already set or the fields are absent. */
void acpi_enable_pm(void);

/* SLP_TYP value for S5, read from the DSDT \_S5 package (5 when the table
 * is missing or unparseable).  Write (slp_typ << 10) then set SLP_EN. */
u8 acpi_slp_typ(void);

#ifdef __cplusplus
}
#endif
