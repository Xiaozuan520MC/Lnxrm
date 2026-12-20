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

/* ahci.c: AHCI/SATA driver, the tree's only one; exposes the kernel's
 * blkdev interface.  DMA goes through a single-PRDT command table per port,
 * and the completion interrupt is routed via the IOAPIC.  All deadlines are
 * calibrated TSC milliseconds, never counts of `pause`. */
#include <internal/ahci_internal.h>

/* Completion-interrupt bookkeeping, shared with ahci_irq.c and ahci_cmd.c
 * (declared extern in ahci_internal.h). */
struct AhciPort *irq_ports[32]; /* ports with PxIM armed */
int irq_port_n;
int ahci_irq_line = -1;  /* routed GSI, -1 == polling only */
bool ahci_irq_receipt;   /* the one receipt line has been printed */
struct blkdev *irq_bd;   /* a published device whose port is armed */

/* ---------- PCI probe ---------- */

#define DEV_VMA_BASE 0xffffffff90002000UL

/* the names of the disks this driver publishes, sdX in probe order.
 * Storage rather than string literals: the block registry keeps the pointer
 *, so a name built here has to outlive the probe. */
static char sd_names[8][4];
static int sd_n;
      /* Give a port's whole allocation back.  Every "this port cannot be used"
       * path after the allocations ends here: with all ports probed rather than
       * only the first (QEMU's q35 reports a phantom device on port 2), a
       * skipped port is a normal outcome -- and a path that returned without
       * reclaiming would leave its command list, FIS and command table behind.
           *
       * `started` says whether the HBA may be fetching from OUR command list: if
       * it can be, the engine is stopped first, because DMA buffers handed back
       * to the allocator while the HBA still reads them are worse than any leak.
       * A port that will not stop keeps everything on purpose. */
static void ahciPortReclaim(volatile u8 *px, struct AhciPort *port, int pnum, bool started)
{
    if (started && ahciPortStop(px)) {
        kprintf("[ahci] port %d: engine will not stop, keeping its DMA buffers\n", pnum);
        return;
    }
    dmaFree(port->clb);
    dmaFree(port->fis);
    dmaFree(port->ct);
    kfree(port);
}

      /* ---- one port's probe, in pieces ----
           *
       * Everything a port acquires lives in one struct handed back by one
       * function, so a stage only has to say "no" and the single exit does
       * the accounting. */
struct ahci_port_res {
    volatile u8 *px;       /* this port's register block */
    int p;                 /* port number, for the messages */
    CmdHdr *clb;
    void *fis;
    CmdTbl *ct;
    struct AhciPort *port; /* NULL until the object exists */
    u16 *ident;            /* NULL until IDENTIFY is allocated */
    struct blkdev *bd;     /* NULL once blk_register owns it */
    bool started;          /* portStart succeeded: stop before freeing */
    bool keep;             /* published: port and its DMA buffers stay */
};

      /* The one exit for the whole probe.  ident is ours even on success; bd is
       * set only while nobody else owns it, so a refusal to publish is the one
       * place it still gets freed; and keep suppresses the reclaim only after the
       * device is registered -- from then on the registry owns the port object
       * and the buffers the HBA fetches from.  With no port object yet the three
       * DMA buffers are the whole estate, and dmaFree() takes NULL for whichever
       * ones were never handed out. */
static void ahciPortRelease(struct ahci_port_res *r)
{
    dmaFree(r->ident);
    if (r->bd) kfree(r->bd);
    if (r->keep) return;
    if (r->port) {
        ahciPortReclaim(r->px, r->port, r->p, r->started);
        return;
    }
    dmaFree(r->clb);
    dmaFree(r->fis);
    dmaFree(r->ct);
}

      /* ABAR's register set runs 0x0000..0x10FF: the 0x100-byte generic header
       * followed by one 0x80-byte block per port, up to 32 ports -- 0x1100 bytes,
       * past the first page, so mapping a single 4 KiB page left every port
       * register beyond 0xF00 reading whatever the next PTE happened to hold.
       * Also: PG_PCD alone selects PAT[2] = UC-, which inherits the firmware's
       * MTRRs (see mm.h); a doorbell write that lands in the cache instead of on
       * the bus is the classic way an HBA hangs, so ask for UC outright. */
static volatile u8 *ahciMapBar(u64 abar)
{
    u64 abar0 = abar & ~4095UL;
    vmm_map_kernel_page(DEV_VMA_BASE, abar0, PG_PCD | PG_PWT);
    vmm_map_kernel_page(DEV_VMA_BASE + PAGE_SIZE, abar0 + PAGE_SIZE,
                        PG_PCD | PG_PWT);
    return (volatile u8 *)(DEV_VMA_BASE + (abar & 4095));
}

static void ahciHbaReset(volatile u8 *mmio)
{
    if (!(*(volatile u32 *)(mmio + AHCI_GHC) & GHC_HR)) return;
    *(volatile u32 *)(mmio + AHCI_GHC) = GHC_HR;
    for (int i = 0; i < 1000000; i++) {
        if (!(*(volatile u32 *)(mmio + AHCI_GHC) & GHC_HR)) break;
        __asm__ volatile("pause");
    }
}

      /* Wait for the link instead of sampling it once.  SATA link training is
       * not instantaneous: PxSSTS.DET reads 1 (device detected, PHY not ready)
       * while the device negotiates and only becomes 3 once communication is
       * established.  QEMU reports 3 immediately, so a single sample would pass
       * every test while silently dropping a real disk still coming up
       * -- and the symptom is indistinguishable from "no disk": nothing else
       * probes this port and vfs gives up.  Only DET==1 is waited on; 0 (nothing
       * attached) and 4 (PHY failure) are settled answers, so the empty ports
       * that make up most of the 32 cost nothing.
           *
       * Says it for EVERY unattached port, not just DET==1: DET==0 (link down --
       * needs a COMRESET this driver does not send) and DET==4 are reported
       * too, so "no disk" and "the disk's port never came up" cannot produce
       * byte-identical logs. */
static u32 ahciWaitLink(volatile u8 *px, int p)
{
    u32 ssts = pxRd(px, P_SSTS);
    if ((ssts & 0xF) == 1) {
        u64 dl = deadlineMs(AHCI_LINK_TIMEOUT_MS);
        for (;;) {
            ssts = pxRd(px, P_SSTS);
            if ((ssts & 0xF) != 1) break;
            if (overdue(dl)) break;
            __asm__ volatile("pause");
        }
    }
    if ((ssts & 0xF) != 3)
        kprintf("[ahci] port %d: no device (SSTS=%08x DET=%u)%s\n", p, ssts,
                ssts & 0xF,
                (ssts & 0xF) == 1 ? " -- link never established" : "");
    return ssts;
}

   /* Allocate the port's DMA structures before the port object: an allocation
    * failure must skip *this* port, not take the machine with it (AHCI is
    * optional, IDE still boots).  These are DMA buffers, so they come from the
    * buddy, not kmalloc(): the HBA's alignment rules (1 KiB / 256 B / 128 B)
    * cannot be met by a block that starts 8 bytes in. */
static int ahciPortAlloc(struct ahci_port_res *r)
{
    r->clb = (CmdHdr *)dmaAlloc();
    r->fis = dmaAlloc();
    r->ct = (CmdTbl *)dmaAlloc();
    if (!r->clb || !r->fis || !r->ct) {
        kprintf("[ahci] port %d: out of memory, port skipped\n", r->p);
        return -1;
    }
    /* kmalloc(), not a panic-on-OOM allocator: a failure here must skip this
     * port, not the machine. */
    r->port = (struct AhciPort *)kmalloc(sizeof(*r->port));
    if (!r->port) {
        kprintf("[ahci] port %d: out of memory for port object, port skipped\n",
                r->p);
        return -1;
    }
    /* kmalloc does not zero: the fields (irq_done/irq_is/irq_cnt) must
     * start from a defined state -- irq_cnt is the baseline
     * ahci_irq_selftest() subtracts -- and only this construction point may
     * set them; a later re-init would reset a live port. */
    memset(r->port, 0, sizeof(*r->port));
    r->port->mmio = r->px;
    r->port->clb = r->clb;
    r->port->fis = r->fis;
    r->port->ct = r->ct;
    memset(r->port->clb, 0, 1024);
    memset(r->port->fis, 0, 256);
    memset(r->port->ct, 0, 4096);
    /* these are the frames the HBA will fetch from -- make sure nothing
     * of ours is still sitting in a cache line when the doorbell rings */
    dmaCoherent(r->port->clb, 1024);
    dmaCoherent(r->port->fis, 256);
    dmaCoherent(r->port->ct, 4096);
    return 0;
}

      /* Stop the port, program its command list and FIS addresses, read them
       * back, start it.  AHCI sequences the stop -- ST first, wait for CR, then
       * FRE, wait for FR -- because PxCLB/PxFB may only be written while the
       * port is stopped; clearing both bits at once can change the addresses
       * underneath an engine whose FRE write has not taken yet.  QEMU stores the
       * CLB write unconditionally and clears CR/FR the instant the bits go, so
       * the sloppy order is invisible there; on a real HBA the write is dropped,
       * the port keeps fetching from the firmware's address, and every doorbell
       * is answered "command complete" with no data moved. */
static int ahciPortProgram(struct ahci_port_res *r)
{
    volatile u8 *px = r->px;
    int p = r->p;

    if (ahciPortStop(px)) {
        kprintf("[ahci] port %d: engine would not stop (CMD=%08x), port skipped\n",
                p, pxRd(px, P_CMD));
        /* ours never became the command list the HBA fetches from (PxCLB is
         * still whatever the firmware left there), so it is safe */
        return -1;
    }

       /* PxSCTL may still hold whatever the firmware or an Option ROM left in it
        * -- including a forced DET value, which would pin the PHY in a state the
        * link wait above can neither clear nor explain.  Only DET is a "write to
        * change" control and 0 means "no forced state", so this is safe while the
        * port is stopped. */
    pxWr(px, 0x2C /* PxSCTL */, 0);

    u64 clbPa = VIRT_TO_PHYS((uptr)r->port->clb);
    u64 fisPa = VIRT_TO_PHYS((uptr)r->port->fis);
    pxWr(px, P_CLB, (u32)clbPa);
    pxWr(px, P_CLBU, (u32)(clbPa >> 32));
    pxWr(px, P_FB, (u32)fisPa);
    pxWr(px, P_FBU, (u32)(fisPa >> 32));

       /* Read the addresses back.  A write the HBA refused lands nowhere and
        * reports nothing -- the doorbell still rings and the port still answers,
        * against someone else's command list.  This is the one place where "did
        * the setup actually happen" is knowable before trusting every later
        * command to it. */
    if (pxRd(px, P_CLB) != (u32)clbPa || pxRd(px, P_FB) != (u32)fisPa) {
        kprintf("[ahci] port %d: PxCLB/PxFB readback mismatch "
                "(got %08x/%08x want %08x/%08x), port skipped\n",
                p, pxRd(px, P_CLB), pxRd(px, P_FB), (u32)clbPa, (u32)fisPa);
        return -1;
    }

    if (portStart(px)) {
        kprintf("[ahci] port %d: failed to start\n", p);
        return -1;
    }
    r->started = true; /* from here on release must stop the engine first */
    return 0;
}

      /* IDENTIFY DEVICE -- reached only through ahciProbePort(), which has
       * already proven the DMA and PIO paths with a real 512-byte transfer.  A
       * DMA allocation rather than a stack array: the destination address is the
       * one value this driver must get right by construction, and pmm is the
       * allocator that can promise where the physical page is.
           *
       * On success `model` and *sectors_out are filled; on failure the caller
       * just releases -- ident is already recorded in the resource struct. */
static int ahciPortIdentify(struct ahci_port_res *r, char model[41],
                            u64 *sectors_out)
{
    volatile u8 *px = r->px;
    int p = r->p;

    r->ident = (u16 *)dmaAlloc();
    if (!r->ident) {
        kprintf("[ahci] port %d: no DMA memory for IDENTIFY\n", p);
        return -1;
    }
    memset(r->ident, 0xCC, 512);

    int verdict = ahciProbePort(px, r->port, p, r->ident);
    if (verdict) {
        /* -2: the port stopped answering, which says more than "no
         * protocol worked" -- and it is the case that would otherwise cost
         * six full command timeouts in a row. */
        kprintf("[ahci] port %d: %s, port skipped\n", p,
                verdict == -2 ? "device does not respond"
                              : "no usable ATA protocol");
        return -1;
    }

          /* The port reported success and the buffer is still the 0xCC we seeded
           * it with, byte for byte -- nothing was ever written to it.  Refuse it
           * rather than hand a fabricated capacity to every downstream bounds
           * check -- and say so, since "the disk did not mount" is otherwise all
           * the evidence. */
    bool untouched = true;
    for (u32 i = 0; i < 512; i++)
        if (((const u8 *)r->ident)[i] != 0xCC) {
            untouched = false;
            break;
        }
    if (untouched) {
        kprintf("[ahci] port %d: IDENTIFY completed but transferred no data\n", p);
        ahciDumpPort(px, 0, "IDENTIFY returned nothing");
        return -1;
    }

       /* Capacity comes from words 60-61 (28-bit), with words 100-103 as the
        * 48-bit answer -- see ata_total_sectors().  ATA's marker for "use the
        * 48-bit field" is FFFFFFFFh, not zero, so a fallback keyed on zero
        * would misread the one disk whose 28-bit count really is 2097151. */
    u64 sectors = ata_total_sectors(r->ident);
    ata_model_string(r->ident, model);

    if (!sectors) {
        /* Do not register a device whose size we could not read: a made-up
         * capacity is worse than no disk, because every bounds check
         * downstream trusts it. */
        kprintf("[ahci] port %d: %.40s, capacity unknown -- port skipped\n",
                p, model);
        return -1;
    }
    *sectors_out = sectors;
    return 0;
}

/* Name it, fill it in, publish it.  Returns the registered device, or
 * NULL with r->bd still set so the release frees it -- every refusal here
 * is "nothing was published", which is exactly the state the resource
 * struct encodes. */
static struct blkdev *ahciPortPublish(struct ahci_port_res *r, u64 sectors)
{
    int p = r->p;

    /* Same call as the port object: OOM here must not panic a
     * machine whose disk is otherwise fine -- reclaim this port
     * completely and register nothing (nothing leaks, nothing panics). */
    struct blkdev *bd = (struct blkdev *)kmalloc(sizeof(*bd));
    if (!bd) {
        kprintf("[ahci] port %d: out of memory for blkdev, port skipped\n", p);
        return NULL;
    }
    r->bd = bd; /* the release frees it until the registry takes it */
    /* kmalloc does not zero: the io_lock/queue fields are born here
     * (construction point -- blk_register() must not touch them, it could
     * be handed an in-use object). */
    memset(bd, 0, sizeof(*bd));

          /* every port that answers is a disk, not just the first one: stopping
           * at the first registration would make "sda" the only name an AHCI
           * port could have, hiding every second disk from diskinfo, from the
           * mount probe and from every bound check downstream.  Names are
           * generated here because the registry stores the pointer: they have to
           * outlive the probe. */
    if (sd_n >= (int)(sizeof(sd_names) / sizeof(sd_names[0]))) {
        kprintf("[ahci] port %d: device-name table full, port skipped\n", p);
        return NULL;
    }
    char *nm = sd_names[sd_n];
    nm[0] = 's';
    nm[1] = 'd';
    nm[2] = (char)('a' + sd_n);
    nm[3] = 0;

    bd->name = nm;
    bd->sector_size = 512;
    bd->num_sectors = sectors;
    bd->read = ahciBlkRead;
    bd->write = ahciBlkWrite;
    bd->drv = r->port;
    /* a refusal means nobody owns this object -- and the port with it,
     * since it was never published either. */
    if (blk_register(bd) != 0) {
        kprintf("[ahci] port %d: block table full, %s not published\n", p, nm);
        return NULL;
    }
    r->bd = NULL; /* the registry owns it now, not we */
    sd_n++;

       /* last: arm this port's interrupts. Done only now PxIM is what
        * lets PxIS reach GHC.IE, and until the device is registered there is no
        * handler side of it: an interrupt raised over an unarmed port would sit
        * on a level-triggered line forever.  PxIS is cleared first so the arming
        * itself cannot count as a completion. */
    if (ahci_irq_line >= 0) {
        pxWr(r->px, P_IS, ~0u);
        pxWr(r->px, P_IM, 0xFFFFFFFFu);
        irq_ports[irq_port_n++] = r->port;
        if (!irq_bd) irq_bd = bd;
    }
    return bd;
}

/* One port, from link to registration, with a single exit. */
static void ahciPortBringup(volatile u8 *mmio, int p)
{
    struct ahci_port_res r = {0};
    char model[41] = {0};
    u64 sectors = 0;
    struct blkdev *bd = NULL;

    r.px = mmio + 0x100 + p * 0x80;
    r.p = p;

    u32 ssts = ahciWaitLink(r.px, p);
    if ((ssts & 0xF) != 3) goto out;
    kprintf("[ahci] port %d: device present (SSTS=%08x)\n", p, ssts);

    if (ahciPortAlloc(&r)) goto out;
    if (ahciPortProgram(&r)) goto out;
    if (ahciPortIdentify(&r, model, &sectors)) goto out;

    bd = ahciPortPublish(&r, sectors);
    if (!bd) goto out;
    r.keep = true;

    kprintf("[ahci] %s: %.40s, %llu sectors (%llu MiB)\n", bd->name, model,
            sectors, sectors / 2048);
out:
    ahciPortRelease(&r);
}

/* One controller, as the PCI device table described it.  The table is what
 * pci_scan() filled at boot; nothing here re-reads the BARs. */
static int ahciProbeDev(const struct pci_device *pd)
{
    if (!pd || pd->base_class != 1 || pd->sub_class != 6) return 0;
    u8 bus = pd->bus, dev = pd->dev, fn = pd->fn;
    u16 vendor = pd->vendor, devid = pd->device;

    pci_enable_bm(bus, dev, fn);
       /* PCI Command bit 10 (Interrupt Disable) is a firmware-set kill
        * switch for the device's INTx wire -- it stays set across our enable-BM
        * and with it set nothing below can raise anything.  Cleared whether or
        * not the line turns out to be usable, so the register reads the same
        * either way. */
    u32 pcicmd = pci_read(bus, dev, fn, 0x04);
    if (pcicmd & (1u << 10)) {
        pci_write(bus, dev, fn, 0x04, pcicmd & ~(1u << 10));
        kprintf("[ahci] PCI Interrupt Disable was set -- cleared\n");
    }
    int irqline = ahciRouteIrq(bus, dev, fn);
    u64 abar = pd->bar[5];

    volatile u8 *mmio = ahciMapBar(abar);
    kprintf("[ahci] controller %04x:%04x at %02x:%02x.%d abar=%#llx\n", vendor,
            devid, bus, dev, fn, abar);

    ahciHbaReset(mmio);

       /* Enable AHCI mode; enable the HBA's global interrupt only when the line
        * above could actually be routed. With GHC.IE off, or on with every
        * PxIM still zero, nothing reaches the PCI wire -- which is why the ports
        * arm their masks one at a time, after their device is registered. */
    *(volatile u32 *)(mmio + AHCI_GHC) = GHC_ARE | (irqline >= 0 ? GHC_IE : 0);
    __asm__ volatile("mfence");

    u32 pi = *(volatile u32 *)(mmio + AHCI_PI);
    if (!pi) {
        kprintf("[ahci] no ports\n");
        return 0;
    }

    for (int p = 0; p < 32; p++)
        if ((pi >> p) & 1) ahciPortBringup(mmio, p);
    return 1;
}

void ahci_init(void)
{
    /* Every wait below is a TSC deadline, and tsc_per_ms() is still 0 here:
     * main.c does not calibrate it until after the disk is mounted.  Arm it
     * from the PIT now rather than letting the first deadline divide by it. */
    if (!tsc_per_ms()) lapic_timer_calibrate();
    /* Enumerate once (C56's host-bridge guard lives in pci_scan), then
     * drive the controllers the table lists. */
    pci_scan(NULL, NULL);
    for (u32 i = 0; i < pci_device_count(); i++)
        ahciProbeDev(pci_device_at(i));
}

#ifdef CONFIG_KTEST
      /* is the completion interrupt *delivered*, not merely routed?
           *
       * Routing printed a line and that is all it proved.  This drives one real
       * transfer and counts what ahciIsr() actually retired.  Returns the number
       * of interrupts the transfer produced (>0 is the pass), 0 when the command
       * completed with no interrupt at all (a real failure: the route exists and
       * the port is armed), -1 when there is no AHCI disk to command and -2 when
       * no line could be routed -- the two skips, since neither says anything
       * about the mechanism.  The sti/pause/cli afterwards lets a still-pending
       * interrupt into the LAPIC before the count is read: QEMU raises it
       * synchronously with the doorbell, but issueCmd() ends with cli. */
int ahci_irq_selftest(void)
{
    if (ahci_irq_line < 0) return -2;
    if (!irq_bd || irq_port_n == 0) return -1;

    struct AhciPort *p = irq_ports[0];
    u64 before = p->irq_cnt;
    static u8 buf[512];

       /* Deliberately NOT blk_io_read(): the point of this call is to observe the
        * completion interrupt for one raw command, and ktest runs it on the BSP
        * alone (LATE, before smp_init, IF off) so bypassing the queue's
        * io_lock is safe here: ktest owns the BSP and the queue at this point,
        * so there is no concurrent user of the device. */
    if (irq_bd->read(irq_bd, 0, 1, buf) != 0) return -1;
    __asm__ volatile("sti; pause; pause; cli" ::: "memory");

    return (p->irq_cnt > before) ? (int)(p->irq_cnt - before) : 0;
}
#endif
