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

/* AHCI command submission and the port-level probe steps: FIS build, DMA
 * buffers, the PxCI doorbell, polling fallback and the blkdev read/write
 * doors.  Split out of ahci.c. */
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
    return rdtsc() + tscRate() * (u64)ms;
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

      /* Bring a port to a full stop in spec order: clear ST, wait for CR, then
       * clear FRE, wait for FR -- the engines drain independently and FRE must
       * not be cleared while CR is set.  Returns 0 only when both are really
       * clear: PxCLB/PxFB may be written exclusively while stopped, so a caller
       * that cannot tell a real stop from a timed-out one hands its addresses to
       * an engine that never took them. */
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
    /* Clear error status */
    pxWr(px, 0x30, ~0u); /* PxSERR */
    pxWr(px, P_IS, ~0u); /* PxIS */

    /* Set CMD.FRE + CMD.ST */
    u32 cmd = pxRd(px, P_CMD);
    cmd |= PORT_CMD_FRE | PORT_CMD_ST;
    pxWr(px, P_CMD, cmd);

    /* Wait for CMD.CR and CMD.FR to set */
    u64 dl = deadlineMs(AHCI_STOP_TIMEOUT_MS);
    for (;;) {
        cmd = pxRd(px, P_CMD);
        if ((cmd & (PORT_CMD_CR | PORT_CMD_FR)) == (PORT_CMD_CR | PORT_CMD_FR)) return 0;
        if (overdue(dl)) break;
        __asm__ volatile("pause");
    }
    return -1;
}

      /* A command that never completes (or completes without moving a byte)
       * cannot be reported through a return value, so dump the port once:
       * CI set = the doorbell never reached the HBA, TFD.BSY = the drive never
       * accepted the command, IS = the HBA took it and rejected it, SSTS = the
       * link.  Printed at most once, or every command repeats the registers. */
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

/* Set when the last command in issueCmd() never got an answer, rather than
 * being rejected: the two are different failures and the probe below needs
 * to tell them apart (see ahciProbePort()). */
static bool ahci_cmd_timeout;

int issueCmd(struct AhciPort *port, int slot)
{
    volatile u8 *px = port->mmio;

    ahci_cmd_timeout = false;

    /* Wait until the port's task-file data register is idle (DRQ/ERR clear)
     * before issuing, otherwise a busy/stuck device is commanded blindly.
     * This is the gate a freshly linked drive sits behind while it spins up,
     * so it gets seconds rather than milliseconds. */
    if (waitTfd(px, AHCI_TFD_TIMEOUT_MS)) {
        ahciDumpPort(px, slot, "task file busy before issue");
        ahci_cmd_timeout = true;
        return -1;
    }

    /* Clear port error/status */
    pxWr(px, P_IS, ~0u);
    pxWr(px, P_SERR, ~0u);

    /* the ISR writes these -- start every command from a clean slate.
     * PxIS is cleared BEFORE the flags are, so an interrupt still sitting in
     * the LAPIC from an earlier command finds PxIS empty and changes nothing. */
    port->irq_done = false;
    port->irq_is = 0;

          /* lift interrupts BEFORE the doorbell, not inside the poll below.
           * The drain holds io_lock through spin_lock_irqsave(), so IF is
           * off -- and QEMU retires a command synchronously inside the PxCI write
           * and asserts its interrupt there and then.  An IF lifted only inside
           * the poll would arrive after the first CI read had seen it clear: the
           * command would be counted as polled forever and the interrupt never
           * delivered.  With IF on before the write, the window opens on the
           * instruction right after it.
           *
           * Safe because the ISR takes no lock and prints nothing, and the only
           * ring-0 preemption is sched_maybe_preempt()'s idle case, which a
           * post-boot disk wait never is (no tick exists during boot tests). */
    bool lift = (ahci_irq_line >= 0);
    if (lift) __asm__ volatile("sti" ::: "memory");

    /* Issue command */
    pxWr(px, P_CI, 1u << slot);

    /* Wait for command completion (CI bit clear).  The poll stays: boot and
     * the self-tests run with IF off before ahci_init() routes anything, and
     * a drive that never interrupts must still time out here rather than
     * hang. */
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
    if (lift) __asm__ volatile("cli" ::: "memory");

    if (timed_out) {
        ahciDumpPort(px, slot, "command never completed (PxCI stuck set)");
        ahci_cmd_timeout = true;
        return -1;
    }

    /* one receipt, on the console, from the waiter -- never from the ISR
     * (kprintf takes console_lock, which this interrupt can interrupt). */
    if (port->irq_done && !ahci_irq_receipt) {
        ahci_irq_receipt = true;
        kprintf("[ahci] first command completed by interrupt (IRQ%d -> vector %d)\n",
                ahci_irq_line, 32 + ahci_irq_line);
    }

          /* CI clear means the port finished, not that the drive succeeded.
           * IS_TFES fires only on a task-file *fatal* error and a rejected ATA
           * command sets PxTFD.ERR without it; neither catches "port finished,
           * zero bytes moved", which is what ahci_cmd_read()'s PRDBC check is for.
           * Both PxIS reads are needed because the ISR W1C's PxIS, so the
           * error may only be left in the copy it took. */
    if ((pxRd(px, P_IS) | port->irq_is) & IS_TFES) return -1;
    if (pxRd(px, P_TFD) & 0x01) return -1; /* PxTFD.ERR */
    return 0;
}

/* devReg is the ATA device/head register: 0x40 selects LBA addressing, and is
 * what every data command wants.  For IDENTIFY (0xEC) those bits are reserved
 * by the command, and some devices are picky about them -- so the port probe
 * passes whichever value it is testing rather than this being hard-coded. */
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

/* ---------- CPU <-> device cache coherence ----------
 *
 * The command list, FIS area, command table and every data buffer are touched
 * by whichever side is not the CPU, through a physical address the other side
 * owns.  Neither MTRRs nor IA32_PAT are programmed, so all of it is ordinary
 * write-back memory: a CPU store sits in cache while the HBA -- which sees
 * memory, never the cache -- reads the old bytes, and an HBA store is invisible
 * to a CPU whose line is still valid.
 *
 * clflush is a write-back *and* an invalidate, so one sweep covers both
 * directions; 64-byte rounding is mandatory or a mid-line buffer's first bytes
 * are skipped and never flushed. */
inline void dmaCoherent(const void *p, u32 bytes)
{
    if (!bytes) return;
    uptr a = (uptr)p & ~63UL;
    uptr e = ((uptr)p + bytes + 63UL) & ~63UL;
    for (uptr c = a; c < e; c += 64)
        __asm__ volatile("clflush (%0)" ::"r"(c) : "memory");
          /* mfence rather than sfence: whether sfence orders clflush is one of
           * the places the memory model has been tightened across families, and
           * getting it wrong leaves a dirty line written back over the data the
           * device just DMA'd -- a silent read of stale memory with no error bit
           * anywhere.  Runs a handful of times per command, so the stronger
           * fence costs nothing worth measuring. */
    __asm__ volatile("mfence" ::: "memory");
}

      /* AHCI 1.0 wants the command list 1 KiB-aligned, the FIS base 256-byte
       * aligned and each command table 128-byte aligned (§3.3).  kmalloc()
       * prefixes every block with an 8-byte header and returns base+8, so
       * nothing it hands out satisfies even the loosest of those, and its slab
       * classes are not multiples of 128 either.  QEMU never validates the
       * addresses it is given; a real HBA masks PxCLB and then fetches the
       * command list from the wrong address.  A buddy page is aligned to its own
       * size, so one order-0 frame satisfies all three rules at once. */
void *dmaAlloc(void)
{
    u64 pa = pmm_alloc_order(0);
    return pa ? (void *)PHYS_TO_VIRT(pa) : NULL;
}

void dmaFree(void *p)
{
    if (p) pmm_free_order(VIRT_TO_PHYS((uptr)p), 0);
}

/* The PRDT-length/dirty-line dump below is per-port diagnostics: re-armed by
 * the probe for every port so each one shows the addresses it handed the HBA,
 * not just whichever port happened to run first. */
static bool dumpedDma;

/* hdrExtra / devReg are the two knobs the port probe A/Bs when a transfer
 * comes back with PRDBC == 0 (see ahciProbePort).  Everything else -- the
 * single PRDT entry, the clflush discipline, the PRDBC check -- is common. */
int ahci_cmd_read_opts(volatile u8 *px, struct AhciPort *port, u8 cmd, u64 lba, u32 count,
                              void *buf, u32 bytes, u32 hdrExtra, u8 devReg)
{
    CmdHdr *h = &port->clb[0];
    CmdTbl *t = port->ct;

    /* sizeof(*t) stops at the flexible array: it does NOT cover prdt[0], so
     * memset'ing only sizeof(*t) leaves the PRDT's reserved dword carrying
     * whatever a previous command (or a recycled frame) left there.  AHCI
     * wants reserved bits zero and some HBAs reject the entry outright. */
    memset(h, 0, sizeof(*h));
    memset(t, 0, sizeof(*t) + sizeof(PrdtEntry));

       /* opts: FIS_len=5, PRDT_len=1, plus whatever the caller is testing.
        * CLR_BUSY is off by default: its spec-defined action is "on receipt of
        * the PIO/DMA-in FIS, clear BSY and retire the command" -- exactly the
        * step that answered "0 of 512 bytes" on real hardware. */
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

    /* Before: push our command structures out and drop any dirty line in the
     * destination buffer, or a line the CPU wrote earlier gets written back
     * *after* the device's data and silently overwrites it (that is exactly
     * what the 0xCC IDENTIFY prefill would have done). */
    dmaCoherent(buf, bytes);
    dmaCoherent(h, sizeof(*h));
    dmaCoherent(t, sizeof(*t) + sizeof(PrdtEntry));

          /* One-shot view of exactly what the HBA will fetch, read *after* the
           * flush-and-invalidate so the lines are cold and the CPU pulls them
           * from the same memory the HBA's DMA reads.  A bug here is invisible
           * from the CPU side -- the structures look perfect in cache while the
           * bus master is handed something else, and the only symptom is
           * "completed, zero bytes moved". */
    if (!dumpedDma) {
        dumpedDma = true;
        kprintf("[ahci] dma: buf phys=%#llx ct phys=%#llx clb phys=%#llx\n", bpa, ctPa,
                VIRT_TO_PHYS((uptr)h));
        kprintf("[ahci] dma: hdr opts=%08x prdtl=%u ctba=%08x:%08x | "
                "prdt dba=%08x:%08x dbc=%u ioc=%u\n",
                h->opts, (h->opts >> 16) & 0xFFFF, h->ctba_hi, h->ctba_lo, t->prdt[0].dbahi,
                t->prdt[0].dba, (t->prdt[0].flags & 0x1FFFFF) + 1,
                (t->prdt[0].flags >> 31) & 1);
        /* Below 4 GiB is what pmm.c promises every allocation and what an HBA
         * without 64-bit addressing can reach.  A PRDT pointing past it does
         * not fault -- it transfers nothing, which is indistinguishable from a
         * hung disk until someone prints the address. */
        if (bpa >= 0x100000000ULL || ctPa >= 0x100000000ULL)
            kprintf("[ahci] dma: WARNING buffer above 4 GiB, this HBA may not reach it\n");
    }

    if (issueCmd(port, 0)) return -1;

          /* Re-read the header through the flush-and-invalidate path so the byte
           * count is the one the HBA wrote, not our own zero from a line still
           * in cache.  PRDBC is how the HBA reports what it actually moved, and
           * it is the only place the third failure mode shows up: the port
           * finished, no error was set, not one byte arrived.  A count of 0 with
           * a write pending also means the doorbell may never have latched,
           * which is indistinguishable after the fact; both mean the buffer
           * still holds whatever was already in it. */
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
    /* The production path: no CLR_BUSY, LBA device register.  Identical to
     * what the port probe validates before this is ever reached. */
    return ahci_cmd_read_opts(px, port, cmd, lba, count, buf, bytes, 0, 0x40);
}

int ahci_cmd_write(volatile u8 *px, struct AhciPort *port, u8 cmd, u64 lba, u32 count,
                          const void *buf, u32 bytes)
{
    CmdHdr *h = &port->clb[0];
    CmdTbl *t = port->ct;

    memset(h, 0, sizeof(*h));
    memset(t, 0, sizeof(*t) + sizeof(PrdtEntry));

    /* opts: FIS_len=5, PRDT_len=1, WRITE(bit6).  No CLR_BUSY -- see the read
     * path for why that bit is not set unconditionally. */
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

    /* Everything the device is about to read must be in memory before the
     * doorbell rings: buf (the payload) and the two structures that tell it
     * where to look. */
    dmaCoherent(buf, bytes);
    dmaCoherent(h, sizeof(*h));
    dmaCoherent(t, sizeof(*t) + sizeof(PrdtEntry));

    if (issueCmd(port, 0)) return -1;

    /* Same PRDBC check as the read path: a write that "completed" without the
     * HBA counting any bytes never left this machine, so reporting success
     * would be a durability promise that was never kept. */
    dmaCoherent(h, sizeof(*h));
    if (h->prdbc != bytes) {
        kprintf("[ahci] write lba %llu: %u of %u bytes accepted by the HBA\n",
                (unsigned long long)lba, h->prdbc, bytes);
        ahciDumpPort(px, 0, "write completed without moving the data");
        return -1;
    }
    return 0;
}

      /* ATA FLUSH CACHE (E7): push what the drive holds in its write cache onto
       * the medium -- this is what makes write() durable.  A non-data command,
       * so the header carries PRDT_len=0 and there is no PRDT entry to
       * describe.
           *
       * Also the cheapest probe of the HBA's *non-data* path: no PRDT, no PIO,
       * no DMA -- if this completes with TFD clean the doorbell and completion
       * logic work, and whatever fails next is one layer deeper.  `hdrExtra`
       * exists so the port probe can A/B CLR_BUSY on that path too. */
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

    /* FLUSH CACHE has no data phase.  The sectors were already accepted, so
     * a device that cannot honour 0xE7 must not turn a completed write into
     * a failed one -- but it is worth saying out loud, because "write()
     * returned 0" would otherwise be a durability promise we are not keeping. */
    int rc = issueCmd(port, 0);
    if (rc) kprintf("[ahci] FLUSH CACHE (E7) failed tfd=%02x is=%08x serr=%08x\n",
                    pxRd(px, P_TFD), pxRd(px, P_IS), pxRd(px, P_SERR));
    return rc;
}

/* ---------- port probe: three ATA protocols, tested separately ----------
 *
 * IDENTIFY DEVICE is a PIO data-in command: the device answers with a PIO
 * Setup FIS and the *HBA* is supposed to pull the 512 bytes out of the task
 * file and DMA them into our PRDT.  A single "IDENTIFY failed" line cannot say
 * which layer broke, so probe them in order of increasing depth, each with its
 * own verdict line:
 *
 *   1/3 non-data  FLUSH CACHE 0xE7     doorbell + completion, no PRDT
 *   2/3 DMA       READ DMA EXT 0x25    the PRDT path every later read uses
 *   3/3 PIO       IDENTIFY 0xEC        the path IDENTIFY itself needs
 *
 * The DMA and PIO steps also A/B the two header choices (CLR_BUSY and the LBA
 * device register), so one boot answers "does this HBA need them?" instead of
 * one boot per guess. */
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

/* Returns 0 only when both the DMA and the PIO path moved a full 512 bytes,
 * in which case `ident` holds a real IDENTIFY block.
 * -1 = the port answered but no protocol moved data, -2 = the port stopped
 * answering at all (see ahci_cmd_timeout). */
int ahciProbePort(volatile u8 *px, struct AhciPort *port, int pnum, u16 *ident)
{
    /* Re-arm the address dump: what matters now is the buffers THIS port is
     * about to hand the HBA, not the ones whichever port ran first used. */
    dumpedDma = false;

          /* A command that never completed wedges the port: PxCI stays set, so
           * the next attempt cannot even be issued and would burn its own full
           * five seconds to reach the same answer.  The ladder of protocol
           * variants exists for devices that *reject* a command (TFD.ERR in
           * milliseconds), not for ones that do not answer -- abandoning on the
           * first timeout keeps a dead port from costing six. */

    /* --- 1/3 non-data --- */
    int nd = ahciFlushCache(px, port, 0);
    kprintf("[ahci] port %d: probe 1/3 non-data 0xE7 -> %s (tfd=%02x is=%08x serr=%08x)\n",
            pnum, nd ? "FAIL" : "ok", pxRd(px, P_TFD), pxRd(px, P_IS), pxRd(px, P_SERR));
    if (ahci_cmd_timeout) return -2;

    /* --- 2/3 DMA data-in: this is the path every filesystem read takes, so
     * whichever variant works here is the one the driver keeps. --- */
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

    /* --- 3/3 PIO data-in: start from whatever the DMA step liked, then cover
     * the known-good combinations. --- */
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

    /* One line that says which engine is broken.  A port with a working PIO
     * path but no DMA path can be IDENTIFY'd and never read; a port with DMA
     * but no PIO can be read but never identified -- neither is mountable, and
     * the two are indistinguishable from "no disk" without this line. */
    kprintf("[ahci] port %d: protocol verdict: non-data=%s DMA=%s PIO=%s\n", pnum,
            nd ? "FAIL" : "ok", dm ? "FAIL" : "ok", pio ? "FAIL" : "ok");

    return (dm || pio) ? -1 : 0;
}

/* ---------- block device interface ---------- */

/* Serialisation lives one layer up: blk_cache.c holds the *device's*
 * io_lock across the whole drain, so ahciBlkRead/ahciBlkWrite are only ever
 * entered for one device at a time and need no lock of their own.  The ISR
 * stays lock-free so it cannot deadlock against that io_lock. */

      /* Sectors carried by ONE AHCI command.  A single PRDT entry describes up
       * to 4 MiB and the ATA count field holds 65535, so 256 (128 KiB -- the
       * usual request size) sits far inside both; the constraint is throughput,
       * not width.
           *
       * A per-sector command would be a full non-NCQ round trip each,
       * 200 us-1 ms, and fat_mount() reads the *entire* FAT into RAM up front
       * (fat32.c), so one sector at a time would hold IRQs off for a
       * filesystem-sized number of round trips. */
#define AHCI_MAX_CHUNK 256

int ahciBlkRead(struct blkdev *bd, u64 lba, u32 cnt, void *buf)
{
    u8 *p = (u8 *)buf;
    struct AhciPort *port = (struct AhciPort *)bd->drv;
    /* A request reaching past the end of the device fails as a whole
     * rather than reading what it can.
     * No lock here: the caller is blk_drain_locked(), which holds this
     * device's io_lock for the whole queue. */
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
    /* The sectors reached the drive; now reach the medium. */
    (void)ahciFlushCache(port->mmio, port, 0);
    return 0;
}
