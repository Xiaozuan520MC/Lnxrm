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

#include <internal/ahci_internal.h>

struct AhciPort *irq_ports[32]; /* ports with PxIM armed */
int irq_port_n;
int ahci_irq_line = -1;  /* routed GSI, -1 == polling only */
bool ahci_irq_receipt;   /* the one receipt line has been printed */
struct blkdev *irq_bd;   /* a published device whose port is armed */


#define DEV_VMA_BASE 0xffffffff90002000UL

static char sd_names[8][4];
static int sd_n;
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

/* ---- one port's probe, in pieces */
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

static int ahciPortAlloc(struct ahci_port_res *r)
{
    r->clb = (CmdHdr *)dmaAlloc();
    r->fis = dmaAlloc();
    r->ct = (CmdTbl *)dmaAlloc();
    if (!r->clb || !r->fis || !r->ct) {
        kprintf("[ahci] port %d: out of memory, port skipped\n", r->p);
        return -1;
    }
    r->port = (struct AhciPort *)kmalloc(sizeof(*r->port));
    if (!r->port) {
        kprintf("[ahci] port %d: out of memory for port object, port skipped\n",
                r->p);
        return -1;
    }
    memset(r->port, 0, sizeof(*r->port));
    r->port->mmio = r->px;
    r->port->clb = r->clb;
    r->port->fis = r->fis;
    r->port->ct = r->ct;
    memset(r->port->clb, 0, 1024);
    memset(r->port->fis, 0, 256);
    memset(r->port->ct, 0, 4096);
    dmaCoherent(r->port->clb, 1024);
    dmaCoherent(r->port->fis, 256);
    dmaCoherent(r->port->ct, 4096);
    return 0;
}

static int ahciPortProgram(struct ahci_port_res *r)
{
    volatile u8 *px = r->px;
    int p = r->p;

    if (ahciPortStop(px)) {
        kprintf("[ahci] port %d: engine would not stop (CMD=%08x), port skipped\n",
                p, pxRd(px, P_CMD));
        return -1;
    }

    pxWr(px, 0x2C /* PxSCTL */, 0);

    u64 clbPa = VIRT_TO_PHYS((uptr)r->port->clb);
    u64 fisPa = VIRT_TO_PHYS((uptr)r->port->fis);
    pxWr(px, P_CLB, (u32)clbPa);
    pxWr(px, P_CLBU, (u32)(clbPa >> 32));
    pxWr(px, P_FB, (u32)fisPa);
    pxWr(px, P_FBU, (u32)(fisPa >> 32));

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
        kprintf("[ahci] port %d: %s, port skipped\n", p,
                verdict == -2 ? "device does not respond"
                              : "no usable ATA protocol");
        return -1;
    }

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

    u64 sectors = ata_total_sectors(r->ident);
    ata_model_string(r->ident, model);

    if (!sectors) {
        kprintf("[ahci] port %d: %.40s, capacity unknown -- port skipped\n",
                p, model);
        return -1;
    }
    *sectors_out = sectors;
    return 0;
}

static struct blkdev *ahciPortPublish(struct ahci_port_res *r, u64 sectors)
{
    int p = r->p;

    struct blkdev *bd = (struct blkdev *)kmalloc(sizeof(*bd));
    if (!bd) {
        kprintf("[ahci] port %d: out of memory for blkdev, port skipped\n", p);
        return NULL;
    }
    r->bd = bd; /* the release frees it until the registry takes it */
    memset(bd, 0, sizeof(*bd));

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
    if (blk_register(bd) != 0) {
        kprintf("[ahci] port %d: block table full, %s not published\n", p, nm);
        return NULL;
    }
    r->bd = NULL; /* the registry owns it now, not we */
    sd_n++;

    if (ahci_irq_line >= 0) {
        pxWr(r->px, P_IS, ~0u);
        pxWr(r->px, P_IM, 0xFFFFFFFFu);
        irq_ports[irq_port_n++] = r->port;
        if (!irq_bd) irq_bd = bd;
    }
    return bd;
}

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

static int ahciProbeDev(const struct pci_device *pd)
{
    if (!pd || pd->base_class != 1 || pd->sub_class != 6) return 0;
    u8 bus = pd->bus, dev = pd->dev, fn = pd->fn;
    u16 vendor = pd->vendor, devid = pd->device;

    pci_enable_bm(bus, dev, fn);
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
    if (!tsc_per_ms()) lapic_timer_calibrate();
    pci_scan(NULL, NULL);
    for (u32 i = 0; i < pci_device_count(); i++)
        ahciProbeDev(pci_device_at(i));
}

#ifdef CONFIG_KTEST
int ahci_irq_selftest(void)
{
    if (ahci_irq_line < 0) return -2;
    if (!irq_bd || irq_port_n == 0) return -1;

    struct AhciPort *p = irq_ports[0];
    u64 before = p->irq_cnt;
    static u8 buf[512];

    if (irq_bd->read(irq_bd, 0, 1, buf) != 0) return -1;
    __asm__ volatile("sti; pause; pause; cli" ::: "memory");

    return (p->irq_cnt > before) ? (int)(p->irq_cnt - before) : 0;
}
#endif
