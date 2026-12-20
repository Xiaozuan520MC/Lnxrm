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

/* Fixed-size device table filled by pci_scan(): what the firmware exposed
 * is enumerated once, then drivers look devices up instead of re-reading
 * configuration space.  C56's guard lives in pci_scan: without a host
 * bridge at 00:00.0 the table stays empty. */
#define PCI_MAX_DEVICES 32
struct pci_device {
    u8 bus, dev, fn;
    u8 base_class, sub_class, prog_if;
    u8 header_type;
    u8 irq_line, irq_pin;
    u8 has_cap; /* status bit 4: a capability list exists */
    u16 vendor, device;
    u16 command;
    u64 bar[6];
};

void pci_scan(pci_match_fn fn, void *ctx);
u32 pci_device_count(void);
const struct pci_device *pci_device_at(u32 i);
u32 pci_read(u8 bus, u8 dev, u8 fn, u8 off);
void pci_write(u8 bus, u8 dev, u8 fn, u8 off, u32 val);

/* AHCI/SATA controller (kernel/drivers/ahci/) — a PCI class 01h/06h device. */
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
