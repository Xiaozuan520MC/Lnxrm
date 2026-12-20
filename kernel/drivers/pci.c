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

/* PCI configuration-space enumeration (port IO, bus 0..255). */
#include <pci.h>
#include <io.h>
#include <console.h>

#define CFG_ADDR 0xCF8
#define CFG_DATA 0xCFC

u32 pci_read(u8 bus, u8 dev, u8 fn, u8 off)
{
    u32 addr = 0x80000000UL | ((u32)bus << 16) | ((u32)dev << 11) | ((u32)fn << 8) | (off & 0xFC);
    outl(CFG_ADDR, addr);
    return inl(CFG_DATA);
}

void pci_write(u8 bus, u8 dev, u8 fn, u8 off, u32 val)
{
    u32 addr = 0x80000000UL | ((u32)bus << 16) | ((u32)dev << 11) | ((u32)fn << 8) | (off & 0xFC);
    outl(CFG_ADDR, addr);
    outl(CFG_DATA, val);
}

static pci_match_fn matcher;
static void *match_ctx;

/* The device table: filled by the walk below, read by drivers afterwards. */
static struct pci_device pci_devs[PCI_MAX_DEVICES];
static u32 pci_dev_n;

u32 pci_device_count(void)
{ return pci_dev_n; }

const struct pci_device *pci_device_at(u32 i)
{ return i < pci_dev_n ? &pci_devs[i] : NULL; }

/* Copy one function's configuration space into the table.  BARs are
 * decoded the way the header says: a 64-bit memory BAR consumes the next
 * slot for its high half, an I/O BAR keeps only the address bits. */
static void pci_record(u8 bus, u8 dev, u8 fn, u32 id, u32 classrev)
{
    if (pci_dev_n >= PCI_MAX_DEVICES) return;
    struct pci_device *d = &pci_devs[pci_dev_n++];
    memset(d, 0, sizeof(*d));
    d->bus = bus;
    d->dev = dev;
    d->fn = fn;
    d->vendor = (u16)(id & 0xFFFF);
    d->device = (u16)(id >> 16);
    d->base_class = (u8)(classrev >> 24);
    d->sub_class = (u8)(classrev >> 16);
    d->prog_if = (u8)(classrev >> 8);
    d->header_type = (u8)(pci_read(bus, dev, fn, 0x0C) >> 16);
    d->command = (u16)pci_read(bus, dev, fn, 0x04);
    d->has_cap = (u8)((pci_read(bus, dev, fn, 0x06) >> 20) & 1);

    for (int b = 0; b < 6; b++) {
        u32 lo = pci_read(bus, dev, fn, (u8)(0x10 + b * 4));
        int slot = b;
        if ((lo & 0x6) == 0x4 && b < 5) { /* 64-bit memory BAR */
            u64 hi = pci_read(bus, dev, fn, (u8)(0x14 + b * 4));
            d->bar[slot] = ((u64)lo | (hi << 32)) & ~0xFULL;
            b++; /* the high half is not a BAR of its own */
        } else if (lo & 1) {
            d->bar[slot] = (u64)lo & ~0xFULL; /* I/O space address */
        } else {
            d->bar[slot] = (u64)lo & ~0xFULL;
        }
    }

    u32 irq = pci_read(bus, dev, fn, 0x3C);
    d->irq_line = (u8)irq;
    d->irq_pin = (u8)(irq >> 8);
}

static void probe_bus(u8 bus);

/* PCI-to-PCI bridges are followed recursively (probe_fn below) with neither
 * a visited set nor a depth limit.  A root port whose secondary bus number
 * the firmware never assigned reads back 0, points straight at bus 0, and
 * the walk restarts forever -- every level silently, this whole path prints
 * nothing.  The boot stack is 16 KiB (arch/x86_64/boot/kernel.ld) with no guard page and
 * no IST, so it runs down through cpu_gdt_tab and idt in .bss and into the
 * kernel image itself; the next exception then lands on a trashed IDT and
 * the machine resets.  QEMU/VMware's flat i440FX topology never exercises
 * it, which is why it only shows up on real hardware. */
static u8 bus_seen[256 / 8];
#define PROBE_MAX_DEPTH 16
static int probe_depth;

static void probe_fn(u8 bus, u8 dev, u8 fn)
{
    u32 id = pci_read(bus, dev, fn, 0x00);
    if (id == 0xFFFFFFFF) return;
    u32 classrev = pci_read(bus, dev, fn, 0x08);
    u8 base_class = classrev >> 24;

    pci_record(bus, dev, fn, id, classrev);

    if (matcher && matcher(match_ctx, bus, dev, fn, id & 0xFFFF, id >> 16, base_class))
        return; /* claimed */

    if (base_class == 6 && ((classrev >> 16) & 0xFF) == 4) {
        /* Follow a bridge only when it declares a forward bus range.  A
         * secondary number the firmware never assigned reads back 0 (or at
         * or below the primary), and following that walks back into a bus
         * already seen -- or, worse, a bus number no chipset decodes, so
         * every read returns 0xFFFFFFFF and the scan silently stops. */
        u32 b = pci_read(bus, dev, fn, 0x18);
        u8 pri = (u8)(b >> 8), sec = (u8)(b >> 16);
        if (sec != 0 && sec > pri) probe_bus(sec);
    }
}

static void probe_dev(u8 bus, u8 dev)
{
    u32 id = pci_read(bus, dev, 0, 0x00);
    if (id == 0xFFFFFFFF) return;
    probe_fn(bus, dev, 0);
    if (!(pci_read(bus, dev, 0, 0x0C) & 0x800000)) return; /* no multi-function */
    for (u8 fn = 1; fn < 8; fn++) probe_fn(bus, dev, fn);
}

static void probe_bus(u8 bus)
{
    if (bus_seen[bus >> 3] & (1u << (bus & 7))) return; /* already walked */
    bus_seen[bus >> 3] |= 1u << (bus & 7);
    if (probe_depth >= PROBE_MAX_DEPTH) return;
    probe_depth++;
    for (u8 d = 0; d < 32; d++) probe_dev(bus, d);
    probe_depth--;
}

void pci_scan(pci_match_fn fn, void *ctx)
{
    /* Boot-time sanity: there is exactly one configuration mechanism this
     * kernel speaks (type 1 via 0xCF8/0xCFC).  If 00:00.0 does not answer,
     * no bridge a higher bus could be reached through exists either --
     * scanning would walk 256 buses of 0xFFFFFFFF. */
    if (pci_read(0, 0, 0, 0) == 0xFFFFFFFF) {
        kprintf("[pci] no host bridge at 00:00.0; configuration space unavailable\n");
        return;
    }
    matcher = fn;
    match_ctx = ctx;
    memset(bus_seen, 0, sizeof(bus_seen)); /* per scan, not per boot */
    probe_depth = 0;
    pci_dev_n = 0;
    probe_bus(0);
}
