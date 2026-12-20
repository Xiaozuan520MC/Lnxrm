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

/* AHCI completion interrupt: the PxIS receipt and the PCI INTx -> IOAPIC
 * route.  Split out of ahci.c. */
#include <internal/ahci_internal.h>

static void ahciIsr(struct intr_frame *f)
{
    (void)f;
    for (int i = 0; i < irq_port_n; i++) {
        struct AhciPort *p = irq_ports[i];
        u32 is = pxRd(p->mmio, P_IS);
        if (!is) continue; /* another port's interrupt, or it already went */
        pxWr(p->mmio, P_IS, is);
        p->irq_is |= is;
        p->irq_done = true;
        p->irq_cnt++;
    }
}

/* Wait until PxTFD clears BSY(7) and DRQ(3).  `timeout` is milliseconds. */
      /* PCI INTx -> IOAPIC, one line for the whole controller.
           *
       * The line is the one the device's configuration space names: offset 0x3C
       * is the Interrupt Line the firmware assigned, 0x3D the INTx wire it
       * drives (A..D).  Anything that makes the assignment unusable (0xFF, an
       * unset 0, or a line another driver owns) leaves the controller polling
       * PxCI, which every wait in this file still does.  The handler slot is the
       * conflict test rather than a hard-coded IRQ list, because main.c claims
       * IRQ1/4/12 and arch/x86_64/cpu.c claims IRQ0 as they come up. */
int ahciRouteIrq(u8 bus, u8 dev, u8 fn)
{
    /* The line/pin assignment is what PCI enumeration recorded; fall back
     * to configuration space only if the device is somehow not in the
     * table (it always is -- ahci_init() probes FROM the table). */
    const struct pci_device *pd = NULL;
    for (u32 i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d && d->bus == bus && d->dev == dev && d->fn == fn) {
            pd = d;
            break;
        }
    }
    u8 line, pin;
    if (pd && pd->irq_pin) {
        line = pd->irq_line;
        pin = pd->irq_pin;
    } else {
        u32 d = pci_read(bus, dev, fn, 0x3C);
        line = (u8)d;
        pin = (u8)(d >> 8);
    }

    if (!pin || pin > 4 || line == 0xFF || line >= 16) {
        kprintf("[ahci] no usable interrupt line (line=%u pin=%u) -- polling only\n",
                line, pin);
        return -1;
    }
    if (irq_get_handler(line)) {
        kprintf("[ahci] IRQ%u already owns vector %u -- polling only\n", line, 32 + line);
        return -1;
    }
    /* Same shape main.c uses for the keyboard (IRQ1 -> 33): the GSI number
     * is its legacy IRQ number, so vector 32+line lands in irq handlers[] at
     * index `line`, and isr_common() has already written the EOI by the time
     * ahciIsr() runs. */
    ioapic_set_irq(line, 32 + line, 0);
    ioapic_unmask_irq(line);
    irq_install(line, ahciIsr);
    irq_set_name(line, "ahci");
    /* The first controller that gets a route owns it; every wait in this
     * file keys off this one number rather than per-port state. */
    if (ahci_irq_line < 0) ahci_irq_line = line;
    kprintf("[ahci] interrupt route: INT%c (IRQ%u) -> vector %u\n", 'A' + pin - 1, line,
            32 + line);
    return ahci_irq_line;
}
