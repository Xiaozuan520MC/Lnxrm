// SPDX-License-Identifier: Apache-2.0

/* Minimal ACPI: locate the RSDP, walk RSDT/XSDT to the MADT (APIC table),
 * and expose the two facts the rest of the kernel needs from it: which
 * local APIC IDs exist, and where the IOAPIC sits.
 *
 * Why this exists: enumerating APs by probing APIC IDs 1..N works on QEMU
 * (IDs are 0,1,2..) but real machines hand out topology-encoded IDs with
 * holes (0,4,...) — the probe's "2 consecutive failures -> stop" rule then
 * gives up before it ever tries the second core's real ID, and the machine
 * boots single-core.  The MADT is the architecturally correct list; every
 * general-purpose kernel reads it for exactly this reason.
 *
 * The RSDP is found in one of three places: boot_params.acpi_rsdp_addr
 * (protocol 2.15), the EFI configuration table reached through the EFI
 * system table, or the BIOS areas below 1 MiB.  The BIOS areas are read
 * directly through the identity map; the EFI-supplied addresses may sit
 * anywhere in RAM and go through the bounce window like the tables they
 * point at.  The tables are NOT low-memory
 * citizens: real firmware parks them at the top of low RAM — routinely
 * above the identity window, where a plain dereference either faults or
 * (past 2 GiB, through the linear alias) reads an unrelated frame.  That
 * mismatch is exactly what black-screened real machines >2 GiB while QEMU
 * (SeaBIOS keeps every table below 1 MiB) stayed green, so every table
 * read goes through the one-page bounce window at ACPI_SCRATCH_VA
 * (vmm_map_kernel_page exists: acpi_init() runs after vmm_init()).
 * Failure (no RSDP, no MADT, broken checksums, a table too big to copy —
 * old or exotic firmware) is never fatal; it only means the caller keeps
 * its probe fallback. */
#include <sys/acpi.h>
#include <sys/klog.h>
#include <console.h>
#include <io.h> /* outb/inw — ACPI_ENABLE + SCI_EN */
#include <mm/mm.h> /* vmm_map_kernel_page, PG_P/PG_W */
#include <boot.h>  /* bootinfo.params_pa / efi_systab */

/* ---- ACPI tables (ACPI spec; x86 is little-endian) ---- */

struct rsdp {
    char sig[8];       /* "RSD PTR " */
    u8   checksum;     /* of the first 20 bytes */
    char oem[6];
    u8   revision;     /* 0: RSDT only; >= 2: XSDT also valid */
    u32  rsdt;         /* physical address of the RSDT — offset 16, the
                        * rev-0 struct is exactly 20 bytes and has NO
                        * padding between revision and this field */
    /* rev >= 2: */
    u32  length;       /* total struct length (offset 20) */
    u64  xsdt;         /* physical address of the XSDT (offset 24) */
    u8   ext_checksum; /* of `length` bytes (offset 32) */
    u8   _pad[3];
} __attribute__((packed));

struct sdt_hdr {
    char sig[4];
    u32  length;
    u8   revision;
    u8   checksum;
    char oem[6];
    char oem_table[8];
    u32  oem_revision;
    u32  creator;
    u32  creator_revision;
} __attribute__((packed)); /* 36 bytes, MADT body starts right after */

#define MADT_BODY_MIN 44 /* header (36) + lapic addr (4) + flags (4) */

static u32 s_ap_ids[MAX_CPUS]; /* enabled local APIC IDs, deduplicated */
static u32 s_ap_count;         /* 0 = no usable MADT found */
static u32 s_ioapic_base;      /* first IOAPIC MMIO address from the MADT */

/* PM1a_CNT I/O port from the FADT ("FACP" table), or 0 when unknown.
 * Writing SLP_TYP=5 (S5) | SLP_EN here asks the platform to power off --
 * QEMU honours it and exits cleanly instead of resetting. */
static u32 s_pm1a_cnt;
static u32 s_smi_cmd;    /* FADT SMI_CMD, 0 when firmware needs no enable */
static u8  s_acpi_enable; /* value to write to SMI_CMD to set SCI_EN */
static u8  s_slp_typ = 5; /* S5 SLP_TYP from DSDT \_S5 (5 = common default) */
static bool s_slp_typ_dsdt; /* true when s_slp_typ came from \_S5 */

/* DSDT copy: \_S5 lives here.  64 KiB covers every DSDT seen in practice;
 * a larger one only loses the lookup and keeps the default. */
#define ACPI_MAX_DSDT 0x10000
static u8 s_dsdt[ACPI_MAX_DSDT];

static bool sum_ok(const void *p, u32 len)
{
    const u8 *b = p;
    u8 sum = 0;
    for (u32 i = 0; i < len; i++) sum = (u8)(sum + b[i]);
    return sum == 0;
}

static bool sig_is(const char *sig, const char *want)
{
    for (int i = 0; i < 4; i++)
        if (sig[i] != want[i]) return false;
    return true;
}

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 rd64(const u8 *p)
{
    return (u64)rd32(p) | ((u64)rd32(p + 4) << 32);
}

/* ---- RSDP ---- */

/* BDA word 0x40E: the EBDA base as a segment.  Read with a literal-address
 * mov because any C-level integer->pointer dereference of low memory makes
 * GCC -Warray-bounds claim a zero-length object lives there — it re-raises
 * the warning even through a noinline parameter (IPA clones the function
 * specialized to the constant).  The assembler text is opaque to that
 * analysis.  This runs once, early, through the low-memory identity map. */
static u16 bda_word(void)
{
    u32 v; /* 32-bit dest: movzwl requires a full register */
    __asm__ volatile("movzwl 0x40e, %0" : "=r"(v));
    return (u16)v;
}

static const struct rsdp *scan_rsdp(u64 start, u64 end)
{
    for (u64 a = start; a < end; a += 16) {
        const struct rsdp *r = (const struct rsdp *)a;
        if (r->sig[0] != 'R' || r->sig[1] != 'S' || r->sig[2] != 'D' ||
            r->sig[3] != ' ' || r->sig[4] != 'P' || r->sig[5] != 'T' ||
            r->sig[6] != 'R' || r->sig[7] != ' ')
            continue;
        if (!sum_ok(r, 20)) continue;
        return r;
    }
    return NULL;
}

static void acpi_copy(u64 pa, void *dst0, u32 len); /* below */

/* ---- RSDP from EFI ---------------------------------------------------- */

/* EFI configuration-table GUIDs as their 16 in-memory bytes: EFI_GUID has
 * little-endian Data1/Data2/Data3 fields, so the textual
 * 8868e871-e4f1-11d3-bc22-0080c73c8881 appears as 71 e8 68 88 ... . */
static const u8 guid_acpi20[16] = {
    0x71, 0xe8, 0x68, 0x88, 0xf1, 0xe4, 0xd3, 0x11,
    0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81,
};
static const u8 guid_acpi10[16] = {
    0x30, 0x2d, 0x9d, 0xeb, 0x88, 0x2d, 0xd3, 0x11,
    0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d,
};

/* EFI_SYSTEM_TABLE offsets (x86_64). */
#define EFI_ST_NR_TABLES 0x68
#define EFI_ST_CFG_TABLE 0x70
#define EFI_CFG_ENTRY_SIZE 24   /* EFI_CONFIGURATION_TABLE */
#define EFI_CFG_VENDOR_TABLE 16 /* offset of VendorTable inside the entry */

/* Copied RSDP: EFI firmware may park it above the identity map, and the
 * extended checksum needs up to `length` bytes. */
static u8 s_rsdp_buf[0x1000];

static bool guid_is(const u8 *g, const u8 *want)
{
    for (int i = 0; i < 16; i++)
        if (g[i] != want[i]) return false;
    return true;
}

/* Validate the RSDP at physical `pa`, copying it (and its rev-2 tail) into
 * s_rsdp_buf.  Returns a pointer into that buffer, or NULL. */
static const struct rsdp *rsdp_at(u64 pa)
{
    if (!pa) return NULL;
    acpi_copy(pa, s_rsdp_buf, sizeof(struct rsdp));
    struct rsdp *r = (struct rsdp *)s_rsdp_buf;
    if (r->sig[0] != 'R' || r->sig[1] != 'S' || r->sig[2] != 'D' ||
        r->sig[3] != ' ' || r->sig[4] != 'P' || r->sig[5] != 'T' ||
        r->sig[6] != 'R' || r->sig[7] != ' ')
        return NULL;
    if (!sum_ok(r, 20)) return NULL;
    if (r->revision >= 2 && r->length > sizeof(struct rsdp) &&
        r->length <= sizeof(s_rsdp_buf))
        acpi_copy(pa + sizeof(struct rsdp), s_rsdp_buf + sizeof(struct rsdp),
                  r->length - (u32)sizeof(struct rsdp));
    return r;
}

/* Walk the EFI system table's configuration table for an ACPI RSDP.  The
 * table array is firmware memory and may be anywhere, so both the entries
 * and the system table header are read through the bounce window. */
static u64 efi_acpi_rsdp(u64 systab)
{
    if (!systab) return 0;
    u8 st[0x78];
    acpi_copy(systab, st, sizeof(st));
    u32 n = rd32(st + EFI_ST_NR_TABLES);
    u64 tab = rd64(st + EFI_ST_CFG_TABLE);
    if (!tab) return 0;
    if (n > 512) n = 512; /* sanity cap; real firmware has < 32 */
    for (u32 i = 0; i < n; i++) {
        u8 ent[EFI_CFG_ENTRY_SIZE];
        acpi_copy(tab + (u64)i * EFI_CFG_ENTRY_SIZE, ent, sizeof(ent));
        if (guid_is(ent, guid_acpi20) || guid_is(ent, guid_acpi10))
            return rd64(ent + EFI_CFG_VENDOR_TABLE);
    }
    return 0;
}

static const struct rsdp *find_rsdp(void)
{
    /* EFI first: ACPI tables are firmware-described and may sit anywhere in
     * RAM.  boot_params.acpi_rsdp_addr is protocol 2.15 (GRUB 2.14 does not
     * fill it, but handover-capable loaders may); the EFI system table comes
     * from the handover entry or from boot_params.efi_info. */
    /* The pointer was copied into boot_info before pmm_init(): by now the
     * loader's boot_params page is ordinary RAM and may have been reused. */
    if (bootinfo.acpi_rsdp) {
        const struct rsdp *r = rsdp_at(bootinfo.acpi_rsdp);
        if (r) return r;
    }
    {
        const struct rsdp *r = rsdp_at(efi_acpi_rsdp(bootinfo.efi_systab));
        if (r) return r;
    }

    /* BDA word 0x40E holds the EBDA base as a segment; scan its first KiB,
     * then the classic BIOS ROM area.  Both live below 1 MiB (QEMU SeaBIOS
     * and legacy BIOS/GRUB paths). */
    u32 ebda = (u32)bda_word() << 4;
    const struct rsdp *r = NULL;
    if (ebda && ebda < 0xA0000UL)
        r = scan_rsdp(ebda, ebda + 1024);
    if (!r)
        r = scan_rsdp(0xE0000UL, 0x100000UL);
    return r;
}

/* ---- table reads through the bounce window ---------------------------- */

/* Firmware-chosen physical addresses cannot be dereferenced (see the file
 * header): copy through ACPI_SCRATCH_VA instead, one page at a time.
 * vmm_map_kernel_page() invlpgs, so re-pointing the window is safe. */
static void acpi_copy(u64 pa, void *dst0, u32 len)
{
    u8 *dst = dst0;
    while (len) {
        u32 off = (u32)(pa & 0xfffUL);
        u32 n = PAGE_SIZE - off;
        if (n > len) n = len;
        vmm_map_kernel_page(ACPI_SCRATCH_VA, pa & ~0xfffUL, PG_P | PG_W);
        volatile u8 *s = (volatile u8 *)(ACPI_SCRATCH_VA + off);
        for (u32 i = 0; i < n; i++) dst[i] = s[i];
        dst += n;
        pa += n;
        len -= n;
    }
}

/* Copy caps: a directory holds ~1 KiB on any sane firmware and a MADT a
 * few hundred bytes per core.  MAX_CPUS caps what parse_madt() keeps, so
 * a table beyond these caps only ever costs the probe fallback. */
#define ACPI_MAX_DIR  0x2000 /* RSDT/XSDT copy cap */
#define ACPI_MAX_MADT 0x4000 /* MADT copy cap */

static u8 s_dir[ACPI_MAX_DIR];   /* the RSDT or XSDT, as copied */
static u8 s_madt[ACPI_MAX_MADT]; /* the MADT, as copied */

/* Copy the table at `pa` into `dst` (capacity `cap`) and validate it the
 * way the old in-place sdt_ok() did: signature, sane length, checksum
 * over exactly that many bytes.  Returns the validated length, or 0. */
static u32 read_table(u64 pa, const char *want, u8 *dst, u32 cap)
{
    if (!pa) return 0;
    acpi_copy(pa, dst, sizeof(struct sdt_hdr));
    const struct sdt_hdr *t = (const struct sdt_hdr *)dst;
    if (!sig_is(t->sig, want)) return 0;
    if (t->length < sizeof(struct sdt_hdr) || t->length > cap) return 0;
    if (t->length > sizeof(struct sdt_hdr))
        acpi_copy(pa + sizeof(struct sdt_hdr), dst + sizeof(struct sdt_hdr),
                  t->length - (u32)sizeof(struct sdt_hdr));
    if (!sum_ok(dst, t->length)) return 0;
    return t->length;
}

/* Walk XSDT (preferred, 64-bit entries) or RSDT for the MADT.  On success
 * the MADT is fully copied into s_madt (parse_madt() and everything it
 * hands out point into that buffer) and its physical address is returned
 * for the boot log.  The directory is copied once into s_dir and walked
 * from there, so an MADT that fails validation can be skipped and the
 * walk resumed. */
static u64 find_madt(const struct rsdp *r)
{
    /* Rev-2+ firmware also carries the XSDT.  Use it when the RSDP's own
     * extended checksum holds up, else fall back to the RSDT; a broken
     * field in one path must not lose the other. */
    if (r->revision >= 2 && r->xsdt && r->length >= sizeof(struct rsdp) &&
        r->length <= 0x1000 && sum_ok(r, r->length)) {
        if (read_table(r->xsdt, "XSDT", s_dir, sizeof(s_dir))) {
            const struct sdt_hdr *d = (const struct sdt_hdr *)s_dir;
            u32 n = (d->length - (u32)sizeof(struct sdt_hdr)) / 8;
            const u64 *e = (const u64 *)(s_dir + sizeof(struct sdt_hdr));
            for (u32 i = 0; i < n; i++)
                if (read_table(e[i], "APIC", s_madt, sizeof(s_madt)))
                    return e[i];
        }
    }
    if (r->rsdt) {
        if (read_table(r->rsdt, "RSDT", s_dir, sizeof(s_dir))) {
            const struct sdt_hdr *d = (const struct sdt_hdr *)s_dir;
            u32 n = (d->length - (u32)sizeof(struct sdt_hdr)) / 4;
            const u32 *e = (const u32 *)(s_dir + sizeof(struct sdt_hdr));
            for (u32 i = 0; i < n; i++)
                if (read_table(e[i], "APIC", s_madt, sizeof(s_madt)))
                    return e[i];
        }
    }
    return 0;
}

/* ---- MADT ---- */

static bool ap_id_seen(u32 id)
{
    for (u32 i = 0; i < s_ap_count; i++)
        if (s_ap_ids[i] == id) return true;
    return false;
}

static void parse_madt(const struct sdt_hdr *madt)
{
    const u8 *p = (const u8 *)madt;
    u32 total = madt->length;
    if (total < MADT_BODY_MIN) return;

    /* p+36: LAPIC MMIO address, p+40: flags.  The address itself is
     * ignored on purpose: the SDM makes MSR_IA32_APIC_BASE authoritative,
     * and apic_init() reads it from there. */

    for (u32 off = MADT_BODY_MIN; off + 2 <= total; ) {
        u8 type = p[off], len = p[off + 1];
        if (len < 2 || off + len > total) break; /* malformed: stop here */

        if (type == 0 && len >= 8) {
            /* Processor Local APIC: id u8 @3, flags u32 @4 */
            u32 id = p[off + 3], flags = rd32(p + off + 4);
            /* bit0 = enabled; bit1 = "online capable" (ACPI 6.3 uses it for
             * processors the firmware hasn't enabled yet but hands to the
             * OS) — take either, like Linux's MADT_APIC_SAPIC_ENABLED check
             * over both bits. */
            if ((flags & 3) && !ap_id_seen(id) && s_ap_count < MAX_CPUS)
                s_ap_ids[s_ap_count++] = id;
        } else if (type == 9 && len >= 16) {
            /* Processor Local x2APIC: id u32 @4, flags u32 @8 */
            u32 id = rd32(p + off + 4), flags = rd32(p + off + 8);
            if ((flags & 3) && !ap_id_seen(id) && s_ap_count < MAX_CPUS)
                s_ap_ids[s_ap_count++] = id;
        } else if (type == 1 && len >= 12 && !s_ioapic_base) {
            /* IOAPIC: address u32 @4 — first one wins (the kernel routes
             * all IRQs through a single IOAPIC anyway). */
            s_ioapic_base = rd32(p + off + 4);
        }
        off += len;
    }
}

/* ---- FADT ("FACP"): Fixed ACPI Description Table ----------------------- */

/* Only the fields we need: header + PM1a_CNT_BLK.  The legacy field is a
 * 32-bit I/O port at 0x40; rev >= 2 adds the X_PM1a_CNT_BLK GAS at 0xac
 * (space_id at 0xac, address at 0xb0).  The old offsets here (0x34/0x64)
 * were wrong by the whole v1 block: 0x34 is ACPI_ENABLE and 0x64 is
 * FLUSH_SIZE, so power-off read a garbage port and silently halted. */
struct fadt {
    struct sdt_hdr h;                  /* 0x00..0x23 */
    u8  _skip_24_27[4];                /* 0x24 FIRMWARE_CTRL */
    u32 dsdt;                          /* 0x28: legacy DSDT address */
    u8  _skip_2c_2f[0x30 - 0x2c];      /* 0x2c..0x2f */
    u32 smi_cmd;                       /* 0x30: ACPI_ENABLE/DISABLE port */
    u8  acpi_enable;                   /* 0x34 */
    u8  acpi_disable;                  /* 0x35 */
    u8  _skip_36_3f[0x40 - 0x36];      /* S4BIOS_REQ..PM1b_EVT_BLK */
    u32 pm1a_cnt_blk;                  /* 0x40: legacy PM1a_CNT_BLK port */
    u8  _skip_44_83[0x84 - 0x44];      /* PM1b_CNT_BLK..PM_TMR_LEN */
    u64 x_firmware_ctrl;               /* 0x84 */
    u64 x_dsdt;                        /* 0x8c: 64-bit DSDT address */
    u8  _skip_94_ab[0xac - 0x94];      /* 0x94..0xab */
    u8  gas_space_id;                  /* 0xac: X_PM1a_CNT_BLK space id */
    u8  gas_bit_width;                 /* 0xad */
    u8  gas_bit_offset;                /* 0xae */
    u8  gas_access_size;               /* 0xaf */
    u64 gas_address;                   /* 0xb0 */
} __attribute__((packed));

/* Walk XSDT/RSDT for the FADT and return its physical address, or 0. */
static u64 find_fadt(const struct rsdp *r)
{
    if (r->revision >= 2 && r->xsdt && r->length >= sizeof(struct rsdp) &&
        r->length <= 0x1000 && sum_ok(r, r->length)) {
        if (read_table(r->xsdt, "XSDT", s_dir, sizeof(s_dir))) {
            const struct sdt_hdr *d = (const struct sdt_hdr *)s_dir;
            u32 n = (d->length - (u32)sizeof(struct sdt_hdr)) / 8;
            const u64 *e = (const u64 *)(s_dir + sizeof(struct sdt_hdr));
            for (u32 i = 0; i < n; i++)
                if (read_table(e[i], "FACP", s_madt, sizeof(s_madt)))
                    return e[i];
        }
    }
    if (r->rsdt) {
        if (read_table(r->rsdt, "RSDT", s_dir, sizeof(s_dir))) {
            const struct sdt_hdr *d = (const struct sdt_hdr *)s_dir;
            u32 n = (d->length - (u32)sizeof(struct sdt_hdr)) / 4;
            const u32 *e = (const u32 *)(s_dir + sizeof(struct sdt_hdr));
            for (u32 i = 0; i < n; i++)
                if (read_table(e[i], "FACP", s_madt, sizeof(s_madt)))
                    return e[i];
        }
    }
    return 0;
}

/* Parse the copied FADT into s_pm1a_cnt.  Prefers the rev 2+ GAS address
 * when its space is SystemIO (1), else falls back to the rev 1 port. */
static void parse_fadt(void)
{
    const struct fadt *f = (const struct fadt *)s_madt;
    u32 len = f->h.length;

    /* s_madt is reused for the MADT, so never read past the FADT's own
     * length: a short rev-1 table would otherwise inherit MADT bytes as
     * "GAS" fields and yield a garbage PM1a_CNT port. */
    s_pm1a_cnt = 0;
    if (len >= 0xb8 && f->gas_space_id == 1 && f->gas_address)
        s_pm1a_cnt = (u32)f->gas_address;      /* X_PM1a_CNT_BLK GAS */
    else if (len >= 0x44 && f->pm1a_cnt_blk)
        s_pm1a_cnt = f->pm1a_cnt_blk;          /* legacy 0x40 port */

    s_smi_cmd = (len >= 0x34) ? f->smi_cmd : 0;
    s_acpi_enable = (len >= 0x35) ? f->acpi_enable : 0;

    klogf(LOG_DEBUG, "[acpi] FADT rev %u: PM1a_CNT=%#x SMI_CMD=%#x ACPI_ENABLE=%#x\n",
          f->h.revision, s_pm1a_cnt, s_smi_cmd, s_acpi_enable);
}

/* Copy and validate the DSDT at `pa`; returns its length or 0. */
static u32 read_dsdt(u64 pa)
{
    if (!pa) return 0;
    acpi_copy(pa, s_dsdt, sizeof(struct sdt_hdr));
    const struct sdt_hdr *t = (const struct sdt_hdr *)s_dsdt;
    if (!sig_is(t->sig, "DSDT")) return 0;
    if (t->length < sizeof(struct sdt_hdr) || t->length > sizeof(s_dsdt))
        return 0;
    if (t->length > sizeof(struct sdt_hdr))
        acpi_copy(pa + sizeof(struct sdt_hdr),
                  s_dsdt + sizeof(struct sdt_hdr),
                  t->length - (u32)sizeof(struct sdt_hdr));
    if (!sum_ok(s_dsdt, t->length)) return 0;
    return t->length;
}

/* Extract the first integer of DSDT \_S5 -- the SLP_TYP value for S5.
 * AML shape: NameOp [RootChar] "_S5" PackageOp PkgLength NumElements
 * <first element>, where the element is Zero/One/Byte/Word/DWord. */
static u8 dsdt_s5_slp_typ(u32 len)
{
    for (u32 i = 0; i + 8 < len; i++) {
        if (s_dsdt[i] != 0x08) continue;       /* NameOp */
        u32 j = i + 1;
        if (j < len && s_dsdt[j] == 0x5C) j++; /* RootChar '\' */
        if (j + 3 >= len) continue;
        if (s_dsdt[j] != '_' || s_dsdt[j + 1] != 'S' || s_dsdt[j + 2] != '5')
            continue;
        j += 4; /* NameSeg is four bytes: _S5 is padded to "_S5_" */
        if (j >= len || s_dsdt[j] != 0x12) continue; /* PackageOp */
        s_slp_typ_dsdt = true;
        j++;
        if (j >= len) continue;
        /* PkgLength: low 6 bits plus (lead >> 6) extra bytes. */
        j += 1 + (s_dsdt[j] >> 6);
        if (j >= len) continue;
        j++; /* NumElements */
        if (j >= len) continue;
        switch (s_dsdt[j]) {
        case 0x00: return 0; /* ZeroOp */
        case 0x01: return 1; /* OneOp */
        case 0x0A: return j + 1 < len ? s_dsdt[j + 1] : 5;
        case 0x0B: return j + 2 < len
                          ? (u8)(s_dsdt[j + 1] | (s_dsdt[j + 2] << 8)) : 5;
        case 0x0C: return j + 4 < len ? (u8)rd32(&s_dsdt[j + 1]) : 5;
        default:   return 5;
        }
    }
    return 5;
}

static u8 parse_dsdt_s5(const struct fadt *f)
{
    u64 pa = 0;
    if (f->h.length >= 0x94 && f->x_dsdt)
        pa = f->x_dsdt;
    else if (f->h.length >= 0x2c)
        pa = f->dsdt;
    s_slp_typ_dsdt = false;
    u32 len = read_dsdt(pa);
    u8 v = len ? dsdt_s5_slp_typ(len) : 5;
    klogf(LOG_DEBUG, "[acpi] DSDT %u bytes, _S5 %s, SLP_TYP=%u\n",
          len, s_slp_typ_dsdt ? "found" : "default", v);
    return v;
}

void acpi_init(void)
{
    const struct rsdp *r = find_rsdp();
    if (!r) {
        kprintf("[acpi] RSDP not found — AP enumeration will probe APIC IDs\n");
        return;
    }
    u64 madt_pa = find_madt(r);
    if (madt_pa) {
        parse_madt((const struct sdt_hdr *)s_madt);
        klogf(LOG_DEBUG, "[acpi] RSDP %p rev %u, MADT @ %p: %u local APIC%s, IOAPIC @ %p\n",
              (void *)r, r->revision, (void *)madt_pa, s_ap_count,
              s_ap_count >= MAX_CPUS ? "s (capped)" : "s", (void *)(u64)s_ioapic_base);
    } else {
        kprintf("[acpi] RSDP %p rev %u, no MADT — AP enumeration will probe\n",
                (void *)r, r->revision);
    }
    /* FADT is optional: when missing or unparseable, s_pm1a_cnt stays 0
     * and poweroff falls back to a hard halt. */
    u64 fadt_pa = find_fadt(r);
    if (fadt_pa) {
        parse_fadt();
        s_slp_typ = parse_dsdt_s5((const struct fadt *)s_madt);
        klogf(LOG_DEBUG, "[acpi] FADT @ %p: PM1a_CNT = %#x, S5 SLP_TYP = %u\n",
              (void *)fadt_pa, s_pm1a_cnt, s_slp_typ);
    }
}

/* Return the PM1a_CNT I/O port, or 0 when the firmware never disclosed it. */
u32 acpi_pm1a_cnt(void)
{
    return s_pm1a_cnt;
}

/* S5 SLP_TYP value from the DSDT \_S5 package (defaults to 5). */
u8 acpi_slp_typ(void)
{
    return s_slp_typ;
}

/* Put the PM block into ACPI mode (SCI_EN, PM1a_CNT bit 0) when the FADT
 * says which SMI_CMD value does it.  Firmware that boots with SCI_EN
 * already set is left alone; QEMU starts with it clear. */
void acpi_enable_pm(void)
{
    if (!s_pm1a_cnt || !s_smi_cmd || !s_acpi_enable)
        return;
    if (inw((u16)s_pm1a_cnt) & 1)
        return;
    outb((u16)s_smi_cmd, s_acpi_enable);
    for (int i = 0; i < 100000 && !(inw((u16)s_pm1a_cnt) & 1); i++)
        ;
}

u32 acpi_collect_ap_ids(u32 *ids, u32 max)
{
    u32 n = s_ap_count < max ? s_ap_count : max;
    for (u32 i = 0; i < n; i++) ids[i] = s_ap_ids[i];
    return n;
}

u32 acpi_ioapic_base(void)
{
    return s_ioapic_base;
}
