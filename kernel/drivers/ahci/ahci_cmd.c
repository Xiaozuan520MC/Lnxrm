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

static u64 tscRate(void)
{
    static u64 rate;
    if (!rate) {
        rate = tsc_per_ms();
        if (!rate) lapic_timer_calibrate();
        rate = tsc_per_ms();
        if (!rate) rate = 2000000ULL; /* last resort, cpu.c's own fallback */
    }
    return rate;
}

u64 deadlineMs(int ms)
{
    u64 rate = tscRate();
    static bool warned;
    if (rate < 100000ULL || rate > 20000000ULL) {
        if (!warned) {
            warned = true;
            kprintf("[ahci] tsc rate %lu/ms is implausible; deadlines use 2 GHz\n",
                    (unsigned long)rate);
        }
        rate = 2000000ULL;
    }
    if (ms <= 0) ms = 1;
    return rdtsc() + rate * (u64)ms;
}

bool overdue(u64 deadline)
{
    return rdtsc() >= deadline;
}

int waitTfd(volatile u8 *px, int timeout)
{
    u64 dl = deadlineMs(timeout);
    for (;;) {
        if (!(pxRd(px, P_TFD) & 0x88)) return 0;
        if (overdue(dl)) break;
        __asm__ volatile("pause");
    }
    return -1;
}

int ahciPortStop(volatile u8 *px)
{
    u32 cmd = pxRd(px, P_CMD);

    if (cmd & PORT_CMD_ST) {
        pxWr(px, P_CMD, cmd & ~PORT_CMD_ST);
        u64 dl = deadlineMs(AHCI_STOP_TIMEOUT_MS);
        while (pxRd(px, P_CMD) & PORT_CMD_CR) {
            if (overdue(dl)) break;
            __asm__ volatile("pause");
        }
    }

    cmd = pxRd(px, P_CMD);
    if (cmd & PORT_CMD_FRE) {
        pxWr(px, P_CMD, cmd & ~PORT_CMD_FRE);
        u64 dl = deadlineMs(AHCI_STOP_TIMEOUT_MS);
        while (pxRd(px, P_CMD) & PORT_CMD_FR) {
            if (overdue(dl)) break;
            __asm__ volatile("pause");
        }
    }

    return (pxRd(px, P_CMD) & (PORT_CMD_CR | PORT_CMD_FR)) ? -1 : 0;
}

/* Start port DMA engine: set CMD.ST and CMD.FRE, wait for CMD.CR and CMD.FR */
int portStart(volatile u8 *px)
{
    pxWr(px, 0x30, ~0u); /* PxSERR */
    pxWr(px, P_IS, ~0u); /* PxIS */

    u32 cmd = pxRd(px, P_CMD);
    cmd |= PORT_CMD_FRE | PORT_CMD_ST;
    pxWr(px, P_CMD, cmd);

    u64 dl = deadlineMs(AHCI_STOP_TIMEOUT_MS);
    for (;;) {
        cmd = pxRd(px, P_CMD);
        if ((cmd & (PORT_CMD_CR | PORT_CMD_FR)) == (PORT_CMD_CR | PORT_CMD_FR)) return 0;
        if (overdue(dl)) break;
        __asm__ volatile("pause");
    }
    return -1;
}

void ahciDumpPort(volatile u8 *px, int slot, const char *why)
{
    static bool dumped;
    if (dumped) return;
    dumped = true;
    kprintf("[ahci] %s (slot %d): CMD=%08x IS=%08x TFD=%02x CI=%08x "
            "SACT=%08x SSTS=%08x SERR=%08x\n",
            why, slot, pxRd(px, P_CMD), pxRd(px, P_IS), pxRd(px, P_TFD), pxRd(px, P_CI),
            pxRd(px, P_SACT), pxRd(px, P_SSTS), pxRd(px, P_SERR));
}

static bool ahci_cmd_timeout;

int issueCmd(struct AhciPort *port, int slot)
{
    volatile u8 *px = port->mmio;

    ahci_cmd_timeout = false;

    if (waitTfd(px, AHCI_TFD_TIMEOUT_MS)) {
        ahciDumpPort(px, slot, "task file busy before issue");
        ahci_cmd_timeout = true;
        return -1;
    }

    pxWr(px, P_IS, ~0u);
    pxWr(px, P_SERR, ~0u);

    port->irq_done = false;
    port->irq_is = 0;

    u64 if_before = 0;
    bool lift = (ahci_irq_line >= 0);
    if (lift) __asm__ volatile("pushfq; pop %0; sti" : "=r"(if_before) : : "memory");

    pxWr(px, P_CI, 1u << slot);

    u64 dl = deadlineMs(AHCI_CMD_TIMEOUT_MS);
    bool timed_out = false;
    for (;;) {
        if (pxRd(px, P_CI) & (1u << slot)) {
            if (overdue(dl)) {
                timed_out = true;
                break;
            }
            __asm__ volatile("pause");
            continue;
        }
        break; /* the port retired the slot */
    }
    if (lift) __asm__ volatile("push %0; popfq" ::"r"(if_before) : "memory", "cc");

    if (timed_out) {
        ahciDumpPort(px, slot, "command never completed (PxCI stuck set)");
        ahci_cmd_timeout = true;
        return -1;
    }

    if (port->irq_done && !ahci_irq_receipt) {
        ahci_irq_receipt = true;
        kprintf("[ahci] first command completed by interrupt (IRQ%d -> vector %d)\n",
                ahci_irq_line, 32 + ahci_irq_line);
    }

    if ((pxRd(px, P_IS) | port->irq_is) & IS_TFES) return -1;
    if (pxRd(px, P_TFD) & 0x01) return -1; /* PxTFD.ERR */
    return 0;
}

void buildH2dFis(u8 *cfis, u8 cmd, u64 lba, u16 count, u8 devReg)
{
    memset(cfis, 0, 64);
    cfis[0] = 0x27; /* host-to-device FIS */
    cfis[1] = 0x80; /* command bit */
    cfis[2] = cmd;
    cfis[7] = devReg;
    cfis[4] = (u8)lba;
    cfis[5] = (u8)(lba >> 8);
    cfis[6] = (u8)(lba >> 16);
    cfis[8] = (u8)(lba >> 24);
    cfis[9] = (u8)(lba >> 32);
    cfis[10] = (u8)(lba >> 40);
    cfis[12] = (u8)count;
    cfis[13] = (u8)(count >> 8);
}

/* ---------- CPU <-> device cache coherence */
inline void dmaCoherent(const void *p, u32 bytes)
{
    if (!bytes) return;
    uptr a = (uptr)p & ~63UL;
    uptr e = ((uptr)p + bytes + 63UL) & ~63UL;
    for (uptr c = a; c < e; c += 64)
        __asm__ volatile("clflush (%0)" ::"r"(c) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

void *dmaAlloc(void)
{
    u64 pa = pmm_alloc_order(0);
    return pa ? (void *)PHYS_TO_VIRT(pa) : NULL;
}

void dmaFree(void *p)
{
    if (p) pmm_free_order(VIRT_TO_PHYS((uptr)p), 0);
}

static bool dumpedDma;

int ahci_cmd_read_opts(volatile u8 *px, struct AhciPort *port, u8 cmd, u64 lba, u32 count,
                              void *buf, u32 bytes, u32 hdrExtra, u8 devReg)
{
    CmdHdr *h = &port->clb[0];
    CmdTbl *t = port->ct;

    memset(h, 0, sizeof(*h));
    memset(t, 0, sizeof(*t) + sizeof(PrdtEntry));

    h->opts = 5u | (1u << 16) | hdrExtra;
    h->prdbc = 0;

    u64 bpa = VIRT_TO_PHYS((uptr)buf);
    t->prdt[0].dba = (u32)bpa;
    t->prdt[0].dbahi = (u32)(bpa >> 32);
    t->prdt[0].flags = (bytes - 1) | PRDT_IOC;

    buildH2dFis(t->cfis, cmd, lba, count, devReg);

    u64 ctPa = VIRT_TO_PHYS((uptr)t);
    h->ctba_lo = (u32)ctPa;
    h->ctba_hi = (u32)(ctPa >> 32);

    dmaCoherent(buf, bytes);
    dmaCoherent(h, sizeof(*h));
    dmaCoherent(t, sizeof(*t) + sizeof(PrdtEntry));

    if (!dumpedDma) {
        dumpedDma = true;
        kprintf("[ahci] dma: buf phys=%#llx ct phys=%#llx clb phys=%#llx\n", bpa, ctPa,
                VIRT_TO_PHYS((uptr)h));
        kprintf("[ahci] dma: hdr opts=%08x prdtl=%u ctba=%08x:%08x | "
                "prdt dba=%08x:%08x dbc=%u ioc=%u\n",
                h->opts, (h->opts >> 16) & 0xFFFF, h->ctba_hi, h->ctba_lo, t->prdt[0].dbahi,
                t->prdt[0].dba, (t->prdt[0].flags & 0x1FFFFF) + 1,
                (t->prdt[0].flags >> 31) & 1);
        if (bpa >= 0x100000000ULL || ctPa >= 0x100000000ULL)
            kprintf("[ahci] dma: WARNING buffer above 4 GiB, this HBA may not reach it\n");
    }

    if (issueCmd(port, 0)) return -1;

    dmaCoherent(h, sizeof(*h));
    dmaCoherent(buf, bytes);
    if (h->prdbc != bytes) {
        kprintf("[ahci] read lba %llu: %u of %u bytes transferred by the HBA\n",
                (unsigned long long)lba, h->prdbc, bytes);
        ahciDumpPort(px, 0, "command completed without moving the data");
        return -1;
    }
    return 0;
}

int ahci_cmd_read(volatile u8 *px, struct AhciPort *port, u8 cmd, u64 lba, u32 count, void *buf,
                         u32 bytes)
{
    return ahci_cmd_read_opts(px, port, cmd, lba, count, buf, bytes, 0, 0x40);
}

int ahci_cmd_write(volatile u8 *px, struct AhciPort *port, u8 cmd, u64 lba, u32 count,
                          const void *buf, u32 bytes)
{
    CmdHdr *h = &port->clb[0];
    CmdTbl *t = port->ct;

    memset(h, 0, sizeof(*h));
    memset(t, 0, sizeof(*t) + sizeof(PrdtEntry));

    h->opts = 5u | AHCI_CMD_WRITE | (1u << 16);
    h->prdbc = 0;

    u64 bpa = VIRT_TO_PHYS((uptr)buf);
    t->prdt[0].dba = (u32)bpa;
    t->prdt[0].dbahi = (u32)(bpa >> 32);
    t->prdt[0].flags = (bytes - 1) | PRDT_IOC;

    buildH2dFis(t->cfis, cmd, lba, count, 0x40);

    u64 ctPa = VIRT_TO_PHYS((uptr)t);
    h->ctba_lo = (u32)ctPa;
    h->ctba_hi = (u32)(ctPa >> 32);

    dmaCoherent(buf, bytes);
    dmaCoherent(h, sizeof(*h));
    dmaCoherent(t, sizeof(*t) + sizeof(PrdtEntry));

    if (issueCmd(port, 0)) return -1;

    dmaCoherent(h, sizeof(*h));
    if (h->prdbc != bytes) {
        kprintf("[ahci] write lba %llu: %u of %u bytes accepted by the HBA\n",
                (unsigned long long)lba, h->prdbc, bytes);
        ahciDumpPort(px, 0, "write completed without moving the data");
        return -1;
    }
    return 0;
}

int ahciFlushCache(volatile u8 *px, struct AhciPort *port, u32 hdrExtra)
{
    CmdHdr *h = &port->clb[0];
    CmdTbl *t = port->ct;

    memset(h, 0, sizeof(*h));
    memset(t, 0, sizeof(*t));
    h->opts = 5u | hdrExtra;
    h->prdbc = 0;
    buildH2dFis(t->cfis, 0xE7, 0, 0, 0x40);

    u64 ctPa = VIRT_TO_PHYS((uptr)t);
    h->ctba_lo = (u32)ctPa;
    h->ctba_hi = (u32)(ctPa >> 32);

    dmaCoherent(h, sizeof(*h));
    dmaCoherent(t, sizeof(*t));

    int rc = issueCmd(port, 0);
    if (rc) kprintf("[ahci] FLUSH CACHE (E7) failed tfd=%02x is=%08x serr=%08x\n",
                    pxRd(px, P_TFD), pxRd(px, P_IS), pxRd(px, P_SERR));
    return rc;
}

/* ---------- port probe: three ATA protocols, tested separately */
struct CmdVariant {
    u32 extra; /* OR'd into the command header opts */
    u8 devReg; /* ATA device/head register in the CFIS */
    const char *name;
};

static int addVariant(struct CmdVariant *v, int n, u32 extra, u8 devReg, const char *name)
{
    for (int i = 0; i < n; i++)
        if (v[i].extra == extra && v[i].devReg == devReg) return n;
    v[n].extra = extra;
    v[n].devReg = devReg;
    v[n].name = name;
    return n + 1;
}

int ahciProbePort(volatile u8 *px, struct AhciPort *port, int pnum, u16 *ident)
{
    dumpedDma = false;


    int nd = ahciFlushCache(px, port, 0);
    kprintf("[ahci] port %d: probe 1/3 non-data 0xE7 -> %s (tfd=%02x is=%08x serr=%08x)\n",
            pnum, nd ? "FAIL" : "ok", pxRd(px, P_TFD), pxRd(px, P_IS), pxRd(px, P_SERR));
    if (ahci_cmd_timeout) return -2;

/* --- 2/3 DMA data-in: this is the path every filesystem read takes, so */
    int dm = -1;
    u32 bestExtra = 0;
    for (int v = 0; v < 2; v++) {
        u32 extra = v ? AHCI_CMD_CLR_BUSY : 0;
        memset(ident, 0xCC, 512);
        int rc = ahci_cmd_read_opts(px, port, 0x25, 0, 1, ident, 512, extra, 0x40);
        kprintf("[ahci] port %d: probe 2/3 DMA 0x25 [%s] -> %s "
                "(tfd=%02x is=%08x serr=%08x)\n",
                pnum, v ? "clr_busy" : "plain", rc ? "FAIL" : "ok", pxRd(px, P_TFD),
                pxRd(px, P_IS), pxRd(px, P_SERR));
        if (ahci_cmd_timeout) return -2;
        if (!rc) {
            dm = 0;
            bestExtra = extra;
            break;
        }
    }

/* --- 3/3 PIO data-in: start from whatever the DMA step liked, then cover */
    struct CmdVariant var[4];
    int nv = 0;
    nv = addVariant(var, nv, bestExtra, 0x00, "dev=00");
    nv = addVariant(var, nv, bestExtra, 0x40, "dev=40");
    nv = addVariant(var, nv, 0, 0x00, "plain");
    nv = addVariant(var, nv, AHCI_CMD_CLR_BUSY, 0x40, "clr_busy+dev=40");

    int pio = -1;
    for (int i = 0; i < nv && pio; i++) {
        memset(ident, 0xCC, 512);
        pio = ahci_cmd_read_opts(px, port, 0xEC, 0, 1, ident, 512, var[i].extra, var[i].devReg);
        kprintf("[ahci] port %d: probe 3/3 PIO 0xEC [%s] -> %s "
                "(tfd=%02x is=%08x serr=%08x)\n",
                pnum, var[i].name, pio ? "FAIL" : "ok", pxRd(px, P_TFD), pxRd(px, P_IS),
                pxRd(px, P_SERR));
        if (ahci_cmd_timeout) return -2;
    }

    kprintf("[ahci] port %d: protocol verdict: non-data=%s DMA=%s PIO=%s\n", pnum,
            nd ? "FAIL" : "ok", dm ? "FAIL" : "ok", pio ? "FAIL" : "ok");

    return (dm || pio) ? -1 : 0;
}

/* ---------- block device interface ---------- */


#define AHCI_MAX_CHUNK 256

int ahciBlkRead(struct blkdev *bd, u64 lba, u32 cnt, void *buf)
{
    u8 *p = (u8 *)buf;
    struct AhciPort *port = (struct AhciPort *)bd->drv;
    if (cnt && lba + cnt > bd->num_sectors) return -1;
    while (cnt) {
        u32 n = cnt > AHCI_MAX_CHUNK ? AHCI_MAX_CHUNK : cnt;
        if (ahci_cmd_read(port->mmio, port, 0x25, lba, n, p, n * 512)) return -1;
        lba += n;
        p += (uptr)n * 512;
        cnt -= n;
    }
    return 0;
}

int ahciBlkWrite(struct blkdev *bd, u64 lba, u32 cnt, const void *buf)
{
    struct AhciPort *port = (struct AhciPort *)bd->drv;
    const u8 *p = (const u8 *)buf;
    if (cnt && lba + cnt > bd->num_sectors) return -1;
    while (cnt) {
        u32 n = cnt > AHCI_MAX_CHUNK ? AHCI_MAX_CHUNK : cnt;
        if (ahci_cmd_write(port->mmio, port, 0x35, lba, n, p, n * 512)) return -1;
        lba += n;
        p += (uptr)n * 512;
        cnt -= n;
    }
    (void)ahciFlushCache(port->mmio, port, 0);
    return 0;
}
