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

/* returns nonzero when the device is claimed */
typedef int (*pci_match_fn)(void *ctx, u8 bus, u8 dev, u8 fn, u16 vendor, u16 devid, u8 base_class);

void pci_scan(pci_match_fn fn, void *ctx);
u32 pci_read(u8 bus, u8 dev, u8 fn, u8 off);
void pci_write(u8 bus, u8 dev, u8 fn, u8 off, u32 val);

/* AHCI/SATA controller (kernel/drivers/ahci.c) — a PCI class 01h/06h device. */
void ahci_init(void);
#ifdef CONFIG_KTEST
/* one transfer, counted by the interrupt that retires it. See the
 * definition for the return contract (>0 pass, 0 fail, <0 skip). */
int ahci_irq_selftest(void);
#endif

static inline void pci_enable_bm(u8 b, u8 d, u8 f)
{
    u32 cmd = pci_read(b, d, f, 0x04);
    pci_write(b, d, f, 0x04, cmd | 0x7); /* IO+MEM+BUSMASTER */
}

#ifdef __cplusplus
}
#endif
