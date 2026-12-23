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

#define ACPI_SCRATCH_VA 0xffffffff8d800000UL
LNXRM_STATIC_ASSERT(PD_SLOT_OF(ACPI_SCRATCH_VA) == 108,
                    "ACPI_SCRATCH_VA must sit in PD_HI[108] (ACPI_SCRATCH_PD)");

#ifdef __cplusplus
extern "C" {
#endif

void acpi_init(void);

u32 acpi_collect_ap_ids(u32 *ids, u32 max);

u32 acpi_ioapic_base(void);

u32 acpi_pm1a_cnt(void);

void acpi_enable_pm(void);

u8 acpi_slp_typ(void);

#ifdef __cplusplus
}
#endif
