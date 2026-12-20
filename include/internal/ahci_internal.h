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

/* The seam between ahci.c (probe/bring-up/publish), ahci_cmd.c (FIS,
 * command submission, port probe steps) and ahci_irq.c (completion
 * interrupt + IOAPIC route).  Registers, command structures and the
 * interrupt bookkeeping are shared here; nothing else is. */
#pragma once
#include <pci.h>
#include <io.h>
#include <mm/mm.h>
#include <console.h>
#include <sys/vfs.h>
#include <sys/spinlock.h>
#include <cpu.h>
#include <apic.h> /* IOAPIC routing for the completion interrupt */

/* AHCI generic registers */
#define AHCI_GHC 0x04u
#define AHCI_PI  0x0Cu
#define GHC_ARE  (1u << 31)
#define GHC_HR   1u
/* GHC.IE is the HBA's master interrupt switch. With it clear the port
 * may raise PxIS all it likes -- nothing reaches the PCI wire. */
#define GHC_IE   (1u << 1)

/* Port register offsets */
#define P_CLB  0x00u
#define P_CLBU 0x04u
#define P_FB   0x08u
#define P_FBU  0x0Cu
#define P_IS   0x10u
#define P_IM   0x14u
#define P_CMD  0x18u
#define P_TFD  0x20u
#define P_SSTS 0x28u
#define P_SERR 0x30u
#define P_SACT 0x34u
#define P_CI   0x38u

/* PORT_CMD bits */
#define PORT_CMD_ST  (1u << 0)  /* START */
#define PORT_CMD_FRE (1u << 4)  /* FIS receive enable */
#define PORT_CMD_FR  (1u << 14) /* FIS receive running */
#define PORT_CMD_CR  (1u << 15) /* command list running */

/* AHCI command header opts bits -- from Linux ahci.h */
#define AHCI_CMD_CLR_BUSY (1u << 10)
#define AHCI_CMD_WRITE    (1u << 6)
#define IS_TFES           (1u << 30)

/* ---- timeouts ---- */
#define AHCI_LINK_TIMEOUT_MS 5000 /* PHY link training (DET==1) */
#define AHCI_STOP_TIMEOUT_MS 100  /* CR / FR drain after ST/FRE clear */
#define AHCI_TFD_TIMEOUT_MS  3000 /* device idle before a command */
#define AHCI_CMD_TIMEOUT_MS  5000 /* PxCI clear (command completion) */

/* Command header -- 32 bytes, all u32 fields to avoid packing issues. */
typedef struct __attribute__((packed)) {
    u32 opts;    /* [4:0] FIS len, [6] write, [10] clr busy, [15:16] prdt_len */
    u32 prdbc;   /* physical byte count transferred */
    u32 ctba_lo; /* command table base addr low */
    u32 ctba_hi; /* command table base addr high */
    u32 _rsv[4];
} CmdHdr;

typedef struct __attribute__((packed)) {
    u32 dba;
    u32 dbahi;
    u32 _rsv;
    u32 flags; /* bit31 = interrupt on completion */
} PrdtEntry;
#define PRDT_IOC (1u << 31)

typedef struct __attribute__((packed)) {
    u8 cfis[64];
    u8 acmd[16];
    u8 _rsv[48];
    PrdtEntry prdt[];
} CmdTbl;

struct AhciPort {
    volatile u8 *mmio;
    CmdHdr *clb;
    void *fis;
    CmdTbl *ct;
    /* written only by the completion interrupt, read only by the CPU
     * waiting for that interrupt.  `irq_is` keeps the PxIS value the ISR
     * saw, because W1C destroys it and issueCmd()'s verdict needs IS_TFES
     * to survive the clear. */
    volatile u32 irq_is;
    volatile bool irq_done;
    volatile u64 irq_cnt;
};

/* Completion-interrupt bookkeeping (defined in ahci.c). */
extern struct AhciPort *irq_ports[32]; /* ports with PxIM armed */
extern int irq_port_n;
extern int ahci_irq_line;    /* routed GSI, -1 == polling only */
extern bool ahci_irq_receipt; /* the one receipt line has been printed */
extern struct blkdev *irq_bd; /* a published device whose port is armed */

static inline u32 pxRd(volatile u8 *px, u32 off)
{ return *(volatile u32 *)(px + off); }

static inline void pxWr(volatile u8 *px, u32 off, u32 v)
{ *(volatile u32 *)(px + off) = v; }

/* ---- ahci_cmd.c ---- */
u64 deadlineMs(int ms);
bool overdue(u64 deadline);
void dmaCoherent(const void *p, u32 bytes);
void ahciDumpPort(volatile u8 *px, int slot, const char *why);
int waitTfd(volatile u8 *px, int timeout);
int ahciPortStop(volatile u8 *px);
int portStart(volatile u8 *px);
int issueCmd(struct AhciPort *port, int slot);
void buildH2dFis(u8 *cfis, u8 cmd, u64 lba, u16 count, u8 devReg);
void *dmaAlloc(void);
void dmaFree(void *p);
int ahci_cmd_read_opts(volatile u8 *px, struct AhciPort *port, u8 cmd, u64 lba,
                       u32 count, void *buf, u32 bytes, u32 hdrExtra, u8 devReg);
int ahci_cmd_read(volatile u8 *px, struct AhciPort *port, u8 cmd, u64 lba,
                  u32 count, void *buf, u32 bytes);
int ahci_cmd_write(volatile u8 *px, struct AhciPort *port, u8 cmd, u64 lba,
                   u32 count, const void *buf, u32 bytes);
int ahciFlushCache(volatile u8 *px, struct AhciPort *port, u32 hdrExtra);
int ahciProbePort(volatile u8 *px, struct AhciPort *port, int pnum, u16 *ident);
int ahciBlkRead(struct blkdev *bd, u64 lba, u32 cnt, void *buf);
int ahciBlkWrite(struct blkdev *bd, u64 lba, u32 cnt, const void *buf);

/* ---- ahci_irq.c ---- */
int ahciRouteIrq(u8 bus, u8 dev, u8 fn);
