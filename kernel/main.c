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

/* lnxrm C entry point: subsystem bring-up in dependency order. */
#include <boot.h>
#include <console.h>
#include <mm/mm.h>
#include <cpu.h>
#include <sys/sched.h>
#include <sys/vfs.h>
#include <fs/sysfs.h>
#include <pci.h>
#include <io.h>
#include <apic.h>
#include <acpi.h>
#include <sys/percpu.h>
#include <sys/smp.h>
#include <sys/klog.h>
#include <sys/random.h>
#ifdef CONFIG_KTEST
#include <sys/ktest.h>
#endif
#include <framebuffer.h>

struct boot_info bootinfo;

/* C++ global constructors */
extern void (*__init_array_start[])(void);
extern void (*__init_array_end[])(void);

static void do_global_ctors(void)
{
    for (size_t i = 0; &__init_array_start[i] < __init_array_end; i++) __init_array_start[i]();
}

/* Spawn a task from a kernel path (defined in task.c). */
int kernel_spawn(const char *path);

bool kern_text_ptr(u64 p)
{
    extern char __kernel_start[];
    extern char __kernel_end[];
    return p >= (u64)__kernel_start && p < (u64)__kernel_end;
}

/* setup.asm stashes the raw int15-e820 table here */
#define E820_COUNT_ADDR 0x6FFCUL
#define E820_TABLE_ADDR 0x7000UL

/* setup.asm stores VBE framebuffer info here (phys) */
#define VBE_FB_INFO_ADDR 0x8C00UL

/* arch/x86_64/boot/decompress_head.S publishes the EFI loader's 64-bit boot_params (and
 * the EFI system table, when the loader passes one) here before it inflates
 * the kernel.  Under EFI boot_params may live above 4 GiB, which the 0x6F00
 * dword sentinel cannot represent.  Layout:
 *   +0x00 u64 boot_params, +0x08 u64 EFI_SYSTEM_TABLE *,
 *   +0x10 u32 magic,        +0x18 u64 EFI image handle. */
#define EFI_HANDOFF_ADDR 0x4D0000UL
#define EFI_HANDOFF_MAGIC 0x21494645UL /* "EFI!" */

#define EFI_LOADER_SIG_EL64 0x34364C45UL /* "EL64" in boot_params.efi_info */

/* The boot identity map covers [0, PMM_WINDOW_TOP).  Every physical pointer
 * a loader hands us is only dereferenceable inside that window, so it is
 * checked before the first load -- a wild boot_params is a triple fault long
 * before anything can print a diagnosis. */
static bool boot_pa_ok(u64 pa, u64 n)
{
    return pa >= 0x1000 && pa < PMM_WINDOW_TOP && n <= PMM_WINDOW_TOP - pa;
}

/* Physical address of boot_params: the EFI handoff block first, then the
 * 32-bit sentinel the BIOS paths use (setup.asm writes 0 there, entry64.S
 * and decompress_head.S's 32-bit entry store ESI). */
static u64 boot_params_pa(void)
{
    u64 pa;
    if (*(volatile u32 *)(EFI_HANDOFF_ADDR + 0x10) == EFI_HANDOFF_MAGIC)
        pa = *(volatile u64 *)EFI_HANDOFF_ADDR;
    else
        pa = *(volatile u32 *)0x6F00;
    if (!pa) return 0;
    if (!boot_pa_ok(pa, sizeof(struct boot_params))) {
        kprintf("[boot] ignoring boot_params at %#lx: outside identity map\n", pa);
        return 0;
    }
    return pa;
}

static u64 boot_efi_systab(void)
{
    if (*(volatile u32 *)(EFI_HANDOFF_ADDR + 0x10) != EFI_HANDOFF_MAGIC)
        return 0;
    u64 st = *(volatile u64 *)(EFI_HANDOFF_ADDR + 0x08);
    if (st && !boot_pa_ok(st, 0x1000)) {
        kprintf("[boot] ignoring EFI system table at %#lx: outside identity map\n", st);
        return 0;
    }
    return st;
}

/* Record the loader's boot_params and EFI system table.  The EFI handover
 * entry passes the table in %rsi; GRUB's 64-bit boot protocol (2.13+) passes
 * only boot_params, whose efi_info block carries the same pointer for
 * protocol >= 2.08.  Both are 0 on the BIOS paths. */
static void boot_read_efi_info(void)
{
    bootinfo.params_pa = boot_params_pa();
    bootinfo.efi_systab = boot_efi_systab();
    if (bootinfo.params_pa) {
        const struct boot_params *bp =
            (const struct boot_params *)(u64)bootinfo.params_pa;
        /* Copy the RSDP pointer now: the loader's boot_params page is
         * ordinary RAM to GRUB's E820 conversion and pmm_init() may reuse
         * it before acpi_init() runs. */
        bootinfo.acpi_rsdp = bp->acpi_rsdp_addr;
        if (!bootinfo.efi_systab &&
            bp->efi_info.signature == EFI_LOADER_SIG_EL64)
            bootinfo.efi_systab =
                ((u64)bp->efi_info.systab_hi << 32) | bp->efi_info.systab;
    }
}

/* Collect the E820 memory map into bootinfo.
 * QEMU -kernel:  setup.asm writes E820 to fixed phys addresses (0x6FFC/0x7000)
 *                and stores 0 at 0x6F00 as the "not GRUB" sentinel.
 * GRUB  linux:   setup.asm is NOT executed.  _start32 stores GRUB's
 *                boot_params pointer at 0x6F00.
 *                We check 0x6F00 to pick the right source. */
/* Append one E820 entry, merging it into the previous one when the two are
 * contiguous and of the same type.  A fragmented EFI memory map can
 * otherwise fill the destination even though it describes one contiguous
 * RAM block, and dropping the tail is exactly how a large usable region
 * goes missing. */
static void boot_add_e820(u64 addr, u64 size, u32 type)
{
    if (!size) return;
    if (bootinfo.map_len > 0) {
        struct e820_entry *prev = &bootinfo.map[bootinfo.map_len - 1];
        u64 end = prev->addr + prev->size;
        if (prev->type == type && end >= prev->addr && end == addr &&
            size <= (u64)-1 - end) {
            prev->size += size;
            return;
        }
    }
    int cap = (int)(sizeof(bootinfo.map) / sizeof(bootinfo.map[0]));
    if (bootinfo.map_len >= cap) return;
    struct e820_entry *e = &bootinfo.map[bootinfo.map_len++];
    e->addr = addr;
    e->size = size;
    e->type = type;
}

static void boot_collect_e820(void)
{
    bootinfo.map_len = 0;
    /* boot_params_pa() keeps the old DWORD read for 0x6F00: the old 8-byte
     * load picked up whatever BIOS/GRUB left in 0x6F04..0x6F07 on real
     * hardware and turned a good low physical address into a wild pointer.
     * The EFI handoff block is a real 64-bit pointer. */
    u64 grub_params_pa = boot_params_pa();

    if (grub_params_pa) {
        /* GRUB path: read E820 from boot_params (128 slots, the ABI max) */
        const struct boot_params *grub_bp = (const struct boot_params *)(u64)grub_params_pa;
        u32 n = grub_bp->e820_entries;
        if (n > 128) n = 128;
        for (u32 i = 0; i < n; i++)
            boot_add_e820(grub_bp->e820_map[i].addr, grub_bp->e820_map[i].size,
                          grub_bp->e820_map[i].type);
    } else {
        /* QEMU path: read E820 from fixed addresses set by setup.asm */
        u32 n = *(volatile u32 *)E820_COUNT_ADDR;
        if (n > 128) n = 128;
        const volatile struct e820_entry *src = (const volatile struct e820_entry *)E820_TABLE_ADDR;
        for (u32 i = 0; i < n; i++)
            boot_add_e820(src[i].addr, src[i].size, src[i].type);
    }
}

/* Read the LFB descriptor the boot loader left behind.  Two sources:
 *   setup.asm path (QEMU -kernel, and loaders that run the real-mode setup):
 *       arch/x86_64/boot/setup.asm programmed a VBE mode and described it at 0x8C00.
 *   GRUB `linux` path (the normal way to boot on real hardware): the setup
 *       code never runs, GRUB itself sets the mode requested by gfxpayload
 *       and describes it in boot_params.screen_info (struct screen_lfb).
 * On the GRUB path boot_params lives above low RAM, so the same physical
 * pointer boot_collect_e820() already validated is reused. */
static void boot_read_vbe(void)
{
    memset(&bootinfo.fb, 0, sizeof(bootinfo.fb));

    u64 grub_params_pa = boot_params_pa(); /* see boot_collect_e820() */
    if (grub_params_pa) {
        const struct screen_lfb *si =
            (const struct screen_lfb *)(u64)grub_params_pa;
        /* Only a linear-framebuffer mode is usable: VBE 2.0+ on the BIOS
         * path, GOP on EFI.  A text mode (or any other type) leaves the
         * geometry fields meaningless, so never trust them. */
        u8 type = si->orig_video_isVGA;
        if (type == VIDEO_TYPE_VLFB || type == VIDEO_TYPE_EFI) {
            /* The high half of the address is meaningful ONLY when the
             * loader advertised VIDEO_CAPABILITY_64BIT_BASE; otherwise those
             * four bytes at 0x3a are whatever the firmware left there, and
             * OR-ing them in would hand fb_init() a wild physical address to
             * map (Linux gates this the same way:
             * screen_info.__screen_info_lfb_base()). */
            u64 phys = si->lfb_base;
            if (si->capabilities & VIDEO_CAPABILITY_64BIT_BASE)
                phys |= (u64)si->ext_lfb_base << 32;
            u32 min_pitch =
                (u32)si->lfb_width * ((si->lfb_depth + 7u) / 8u);
            if (phys && si->lfb_width && si->lfb_height && si->lfb_depth &&
                si->lfb_linelength >= min_pitch) {
                bootinfo.fb.phys_addr = phys;
                bootinfo.fb.width = si->lfb_width;
                bootinfo.fb.height = si->lfb_height;
                bootinfo.fb.pitch = si->lfb_linelength;
                bootinfo.fb.bpp = (u8)si->lfb_depth;
                bootinfo.fb.r_pos = si->red_pos;
                bootinfo.fb.r_size = si->red_size;
                bootinfo.fb.g_pos = si->green_pos;
                bootinfo.fb.g_size = si->green_size;
                bootinfo.fb.b_pos = si->blue_pos;
                bootinfo.fb.b_size = si->blue_size;
                bootinfo.fb.ok = 1;
            }
        }
        if (!bootinfo.fb.ok)
            kprintf("[fb] no linear framebuffer (screen type %#x)\n", type);
    } else {
        const volatile struct vbe_lfb_info *v =
            (const volatile struct vbe_lfb_info *)VBE_FB_INFO_ADDR;
        if (v->ok) {
            bootinfo.fb.phys_addr = v->phys_addr;
            bootinfo.fb.pitch = v->pitch;
            bootinfo.fb.width = v->width;
            bootinfo.fb.height = v->height;
            bootinfo.fb.bpp = v->bpp;
            bootinfo.fb.memory_model = v->memory_model;
            bootinfo.fb.r_pos = v->r_pos;
            bootinfo.fb.r_size = v->r_size;
            bootinfo.fb.g_pos = v->g_pos;
            bootinfo.fb.g_size = v->g_size;
            bootinfo.fb.b_pos = v->b_pos;
            bootinfo.fb.b_size = v->b_size;
            bootinfo.fb.mode = v->mode;
            bootinfo.fb.ok = 1;
        }
    }

    if (!bootinfo.fb.ok) return;

    struct fb_info *f = &bootinfo.fb;
    u32 depth = f->bpp;
    u32 bytespp = (depth + 7) / 8;
    /* Reject anything a broken BIOS may have left behind: the values are
     * only trusted after fb_init() maps the LFB and starts drawing. */
    if (!f->phys_addr || !f->width || !f->height || !f->pitch || f->width > FB_MAX_DIM ||
        f->height > FB_MAX_DIM || f->pitch < f->width * bytespp || f->pitch > f->width * 8 ||
        (u64)f->pitch * f->height > FB_MAX_BYTES ||
        (depth != 8 && depth != 15 && depth != 16 && depth != 24 && depth != 32)) {
        kprintf("[fb] rejecting bogus LFB: %dx%d %u bpp pitch=%u phys=0x%lx\n", f->width,
                f->height, depth, f->pitch, f->phys_addr);
        memset(f, 0, sizeof(*f));
        return;
    }
    klogf(LOG_DEBUG, "[fb] lfb %dx%d %u bpp phys=0x%lx pitch=%u mode=0x%x\n", f->width,
          f->height, depth, f->phys_addr, f->pitch, f->mode);
}

/* PS/2 keyboard: controller init + IOAPIC IRQ1 (vector 33) routing. */
static void ps2_kbd_init(void)
{
    while (inb(0x64) & 1) inb(0x60);
    outb(0x64, 0x20);
    while (!(inb(0x64) & 1));
    u8 cmd = inb(0x60);
    cmd |= 0x01;
    outb(0x64, 0x60);
    while (inb(0x64) & 2);
    outb(0x60, cmd);

    ioapic_set_irq(1, 33, 0);
    ioapic_unmask_irq(1);
    irq_install(1, kbd_irq_handler);
    irq_set_name(1, "i8042");
    kprintf("[kbd] PS/2 ready, IRQ1 -> vector 33\n");
}

/* PS/2 mouse: i8042 aux probe + IOAPIC IRQ12 (vector 44).  Runs FIRST so
 * the whole init is a no-IRQ zone: its config read rides the keyboard
 * channel while IRQ1 is still unrouted, and aux probe replies cannot be
 * stolen by the IRQ1 handler yet. */
extern void ps2_mouse_init(void);

/* COM1 serial: IOAPIC IRQ4 (vector 36) routing + rx interrupt. */
static void serial_irq_init(void)
{
    ioapic_set_irq(4, 36, 0);
    ioapic_unmask_irq(4);
    irq_install(4, serial_rx_handler);
    irq_set_name(4, "serial");
    extern int lnxrm_uart_irq_enable(void);
    lnxrm_uart_irq_enable();
    kprintf("[serial] COM1 ready, IRQ4 -> vector 36\n");
}

/* Fill bootinfo.cmdline from the boot loader.
 *   GRUB `linux`: boot_params.hdr.cmd_line_ptr (protocol offset 0x228), reached
 *                 through the 0x6F00 sentinel.
 *   QEMU -kernel: linuxboot leaves that field zero and puts the -append string
 *                 at physical 0x20000; without -append that area is still
 *                 zeroed RAM, so the bounded copy yields an empty string. */
#define CMDLINE_QEMU_PA 0x20000UL

static void boot_read_cmdline(void)
{
    bootinfo.cmdline[0] = 0;
    u64 params = boot_params_pa(); /* see boot_collect_e820() */
    u32 ptr = params ? *(volatile u32 *)(params + 0x228) : 0;
    /* The fixed 0x20000 string is the QEMU/linuxboot convention: only the
     * path with no boot_params went through setup.asm and left it there.  A
     * GRUB boot whose cmd_line_ptr is zero has no cmdline at all, and reading
     * 0x20000 would sample RAM the loader never wrote. */
    if (!ptr && !params) ptr = CMDLINE_QEMU_PA;
    if (!ptr || !boot_pa_ok(ptr, sizeof(bootinfo.cmdline))) return;
    const volatile char *s = (const volatile char *)(u64)ptr;
    u32 i;
    for (i = 0; i < sizeof(bootinfo.cmdline) - 1 && s[i]; i++)
        bootinfo.cmdline[i] = s[i];
    bootinfo.cmdline[i] = 0;
}

/* entry64.S builds the permanent page tables at these fixed physical pages
 * before any C code runs.  Taking them on faith means a loader or firmware
 * that maps its own data there corrupts them silently; validate the exact
 * range against the E820 map and refuse the boot if it is not ours. */
#define EARLY_PT_LO 0x50000UL
#define EARLY_PT_HI 0x59000UL

static void boot_validate_page_tables(void)
{
    extern char __kernel_start[], __bss_end[];
    u64 klo = VIRT_TO_PHYS((uptr)__kernel_start);
    u64 khi = ALIGN_UP(VIRT_TO_PHYS((uptr)__bss_end), PAGE_SIZE);

    if (EARLY_PT_LO < khi && EARLY_PT_HI > klo)
        panic("boot: early page tables %#lx..%#lx overlap the kernel image %#lx..%#lx",
              EARLY_PT_LO, EARLY_PT_HI, klo, khi);

    for (int i = 0; i < bootinfo.map_len; i++) {
        struct e820_entry *e = &bootinfo.map[i];
        if (e->type != E820_RAM) continue;
        if (EARLY_PT_LO >= e->addr && EARLY_PT_HI <= e->addr + e->size) return;
    }
    panic("boot: early page tables %#lx..%#lx are not usable RAM", EARLY_PT_LO,
          EARLY_PT_HI);
}

/* Firmware hands the loader memory that GRUB's E820 conversion reports as
 * ordinary RAM (EFI boot-services code/data).  boot_params, the EFI system
 * table and its configuration-table array are read AFTER pmm_init() -- by
 * acpi_init() -- so reserve their pages before the allocator builds any
 * free list.
     *
 * The array pointer lives inside the system table and is readable here only
 * while the boot identity map covers it (0..2 GiB, entry64.S).  Above that,
 * the system table page is reserved and the array is expected to sit in
 * E820-reserved firmware memory. */
static void boot_reserve_firmware(void)
{
    if (bootinfo.params_pa) {
        u64 lo = bootinfo.params_pa & ~0xFFFUL;
        u64 hi = (bootinfo.params_pa + sizeof(struct boot_params) + 0xFFFUL) &
                 ~0xFFFUL;
        pmm_reserve(lo, hi);
    }
    if (bootinfo.acpi_rsdp && bootinfo.acpi_rsdp < 0x100000000ULL) {
        u64 lo = bootinfo.acpi_rsdp & ~0xFFFUL;
        pmm_reserve(lo, lo + 0x1000);
    }
    if (bootinfo.efi_systab) {
        u64 lo = bootinfo.efi_systab & ~0xFFFUL;
        pmm_reserve(lo, lo + 0x1000);
        if (bootinfo.efi_systab < 0x80000000ULL) {
            /* UINTN offsets from the EFI spec: NumberOfTableEntries 0x68,
             * ConfigurationTable 0x70.  Each entry is 24 bytes. */
            const u64 *st = (const u64 *)(u64)bootinfo.efi_systab;
            u64 nr = st[0x68 / 8];
            u64 cfg = st[0x70 / 8];
            if (nr && nr <= 4096 && cfg && cfg < 0x80000000ULL) {
                u64 cfg_lo = cfg & ~0xFFFUL;
                pmm_reserve(cfg_lo,
                            (cfg + nr * 24 + 0xFFFUL) & ~0xFFFUL);
            }
        }
    }
}

/* ---- KASLR: random physical + virtual load base -------------------------
 *
 * The kernel is linked at V0 = 0xffffffff80100000 (physical 0x100000) and
 * booted from there, but the boot page tables already map physical
 * [0, 64 MiB) flat into the high half (PD_HI: pa | P|W|PS), so
 * VA 0xffffffff80000000 + pa is valid for every byte of those frames.
 *
 * A random 2 MiB-aligned physical base P inside that window therefore needs
 * no page-table or VMM change: the slid virtual base
 *
 *     V0 + (P - 0x100000) = 0xffffffff80000000 + P
 *
 * is exactly the flat alias of the new frames, so PHYS_TO_VIRT() and
 * VIRT_TO_PHYS() (include/types.h) keep describing the image correctly.
 * Physical and virtual entropy are coupled by construction: one random
 * draw moves both.  The only other part that had to learn about it is
 * pmm_init(), which reserves the image as a range instead of treating its
 * end as the window floor -- otherwise every frame below the new base would
 * be lost.
 *
 * What cannot be left alone is every absolute address the linker baked in
 * (data pointers, movabs immediates, sign-extended 32-bit stores).  The
 * build lists those sites (scripts/gen_relocs.py) in .krelocs, the last
 * section of .image, so the table is copied with the image and each site
 * gets the slide added in the copy.
 *
 * The copy is then jumped to, never returned to: its .bss is fresh zeroed
 * memory, so start_kernel() runs again from the top there and kaslr_done
 * keeps the second run from repeating this step.
 */

#define KASLR_LINK_PA     0x100000UL   /* LMA the payload was inflated to */
#define KASLR_ALIGN       0x200000UL   /* PD_HI maps 2 MiB pages */
#define KASLR_WINDOW_END  0x4000000UL  /* PD_HI covers physical [0, 64 MiB) */
#define KASLR_HEADROOM    (18UL << 20) /* pmm_init: span_hi >= kern_end + 18 MiB */
#define KASLR_RELOC_MAGIC 0x4C53414BUL /* "KASL" */

/* One patch site: byte offset from __kernel_start, plus the width of the
 * absolute field there (8 for a pointer or movabs, 4 for a sign-extended
 * 32-bit immediate). */
struct kaslr_reloc {
    u32 off;
    u32 width;
};

struct kaslr_reloc_table {
    u32 magic;
    u32 count;
    u32 reserved[2];
    struct kaslr_reloc site[];
};

/* Published for the boot log and the self-test. */
u64 kaslr_phys_base;
u64 kaslr_slide;
static bool kaslr_done;

/* Continue in the relocated image: `slide` is still in its argument
 * register, so the new stack and the new entry point are one lea away.  The
 * old stack and every frame on it are abandoned -- start_kernel() never
 * returns, and its .bss was zeroed by kaslr_early(). */
__attribute__((noreturn)) static void kaslr_jump(u64 slide)
{
    __asm__ __volatile__("lea __boot_stack_top-8(%0), %%rsp\n\t"
                         "lea start_kernel(%0), %%rax\n\t"
                         "jmp *%%rax" ::"r"(slide)
                         : "rax", "memory");
    __builtin_unreachable();
}

/* Runs before the console exists, so it cannot log anything itself; the
 * relocated kernel reports the result with the [kaslr] banner line. */
static void kaslr_early(void)
{
    extern char __kernel_start[], __bss_start[], __bss_end[];
    extern char __krelocs_start[], __krelocs_end[];
    uptr v0 = (uptr)__kernel_start;
    u64 image = (uptr)__bss_start - v0; /* bytes the inflater produced */
    u64 extent = (uptr)__bss_end - v0;  /* ... plus the .bss above them */

    const struct kaslr_reloc_table *tab =
        (const struct kaslr_reloc_table *)__krelocs_start;
    u64 tab_bytes = (uptr)__krelocs_end - (uptr)__krelocs_start;
    bool usable = tab->magic == KASLR_RELOC_MAGIC && tab->count &&
                  tab->count <=
                      (tab_bytes - sizeof(*tab)) / sizeof(tab->site[0]);

    /* Validate before touching anything: a table that does not belong to
     * this image would patch arbitrary memory. */
    for (u32 i = 0; usable && i < tab->count; i++) {
        u32 off = tab->site[i].off, width = tab->site[i].width;
        usable = (width == 8 || width == 4) && off <= image - width;
    }

    if (usable) {
        boot_collect_e820();

        /* Top of the RAM region holding the image: the copy must fit below
         * it, and pmm_init() must still find 18 MiB of heap above the copy. */
        u64 ram_top = 0;
        for (int i = 0; i < bootinfo.map_len; i++) {
            struct e820_entry *e = &bootinfo.map[i];
            if (e->type != E820_RAM || e->addr > KASLR_LINK_PA) continue;
            u64 end = e->addr + e->size;
            if (end > KASLR_LINK_PA && end > ram_top) ram_top = end;
        }

        if (ram_top >= extent + KASLR_HEADROOM) {
            u64 top = MIN(KASLR_WINDOW_END, ram_top - KASLR_HEADROOM);
            /* Never overlap the image that is still executing. */
            u64 lo = ALIGN_UP(KASLR_LINK_PA + extent, KASLR_ALIGN);
            if (top >= lo + extent) {
                u64 last = ALIGN_DOWN(top - extent, KASLR_ALIGN);
                u64 slots = (last - lo) / KASLR_ALIGN + 1;
                u64 pa = lo + (get_random_u64() % slots) * KASLR_ALIGN;
                u64 slide = pa - KASLR_LINK_PA;
                u8 *dst = (u8 *)PHYS_TO_VIRT(pa);

                memcpy(dst, (const void *)KASLR_LINK_PA, image);
                memset(dst + image, 0, extent - image);
                for (u32 i = 0; i < tab->count; i++) {
                    u32 off = tab->site[i].off;
                    if (tab->site[i].width == 8)
                        *(u64 *)(dst + off) += slide;
                    else
                        *(u32 *)(dst + off) += (u32)slide;
                }
                /* Publish at the new base, which is where the next run of
                 * start_kernel() reads them. */
                *(u64 *)((uptr)&kaslr_phys_base + slide) = pa;
                *(u64 *)((uptr)&kaslr_slide + slide) = slide;
                *(bool *)((uptr)&kaslr_done + slide) = true;
                kaslr_jump(slide);
            }
        }
    }

    /* No table, no room, or no RAM the flat window can reach: boot at the
     * link-time base exactly as before. */
    kaslr_phys_base = KASLR_LINK_PA;
    kaslr_done = true;
}

/* start_kernel is the frame that stays live across random_init(), which
 * re-seeds the global stack canary; a canary saved before that point would
 * mismatch on return.  It never returns, but the attribute keeps the
 * invariant local instead of relying on that. */
__attribute__((no_stack_protector))
void start_kernel(void)
{
    u64 tsc_boot = rdtsc();

    /* Entropy before anything that derives an address from it: the stack
     * canary, /dev/urandom's state and the KASLR load base. */
    random_init();
    if (!kaslr_done) kaslr_early();

    /* Console + GDT + IDT before anything that can fault.  Until idt_init()
     * runs, any exception escalates to a triple fault and the machine resets
     * without printing a single line -- which is exactly what an early-boot
     * bug looks like from the outside ("some output, then a reboot").
     * gdt_init() comes first because both boot paths reach _start64 with
     * CS=0x18 while every IDT gate selects 0x08: a fault taken before the
     * kernel GDT is loaded would #GP on the gate itself and still reset. */
    console_init();
    gdt_init();
    cpu_set_gs_base((u64)&cpu_table[0]); /* get_current() must not walk GS base 0 */
    idt_init();

    boot_read_efi_info();
    boot_collect_e820();
    boot_validate_page_tables();

    kprintf("\nlnxrm v0.09 --x86-64\n");
    kprintf("[kaslr] phys=0x%lx virt=0x%lx slide=0x%lx%s\n", kaslr_phys_base,
            kaslr_phys_base + 0xffffffff80000000UL, kaslr_slide,
            kaslr_slide ? "" : " (disabled)");
    kprintf("[boot] %d usable e820 entries\n", bootinfo.map_len);

    /* Physical memory map straight from e820: one line per region, then a
     * summary. Reserved regions at/above 4 GiB are address-space
     * placeholders (QEMU reserves 12 GiB there) and are not counted. */
    u64 e820_ram = 0, e820_rsv = 0;
    for (int i = 0; i < bootinfo.map_len; i++) {
        struct e820_entry *e = &bootinfo.map[i];
        const char *kind = "reserved";
        if (e->type == E820_RAM) kind = "usable";
        else if (e->type == 3) kind = "ACPI reclaim";
        else if (e->type == 4) kind = "ACPI NVS";
        else if (e->type == 5) kind = "bad";
        klogf(LOG_DEBUG, "[mem] e820 %d: 0x%lx..0x%lx %s\n", i, e->addr,
              e->addr + e->size - 1, kind);
        if (e->type == E820_RAM)
            e820_ram += e->size;
        else if (e->addr < 0x100000000UL)
            e820_rsv += e->size;
    }
    kprintf("[mem] e820 usable %lu.%lu MiB, reserved %lu.%lu MiB (below 4 GiB)\n",
            e820_ram >> 20, ((e820_ram & 0xFFFFF) * 10) >> 20, e820_rsv >> 20,
            ((e820_rsv & 0xFFFFF) * 10) >> 20);

    boot_read_vbe();
    boot_read_cmdline();
    /* `loglevel=<0..3>` (QEMU -append / GRUB `linux`) may silence the
     * detail lines below; the banner above already printed at the
     * default LOG_INFO, klog_init is the earliest point that can see the
     * loader's string. */
    klog_init();
    if (bootinfo.cmdline[0])
        klogf(LOG_DEBUG, "[boot] cmdline='%s'\n", bootinfo.cmdline);

    /* Kernel footprint: .image + .bss (incl. boot stack), physical range. */
    extern char __kernel_start[], __bss_end[];
    u64 klo = VIRT_TO_PHYS((uptr)__kernel_start);
    u64 khi = ALIGN_UP(VIRT_TO_PHYS((uptr)__bss_end), PAGE_SIZE);
    klogf(LOG_DEBUG, "[boot] kernel image phys 0x%lx..0x%lx (%lu KiB)\n", klo, khi,
          (khi - klo) >> 10);

#ifdef CONFIG_KTEST
    /* Self-test stage 1 of 3: everything that needs nothing but the console
     * (C library, ANSI tokenizer, ABI/asm layout, the e820 map itself). */
    ktest_run(KTEST_EARLY);
#endif

    /* init per-cpu data for BSP (cpu 0) */
    cpu_init_percpu(0, 0);

    /* The LFB is MMIO, never RAM: keep the buddy allocator away from it. */
    if (bootinfo.fb.ok && bootinfo.fb.phys_addr) {
        u64 fb_bytes = (u64)bootinfo.fb.pitch * bootinfo.fb.height;
        pmm_reserve(bootinfo.fb.phys_addr, bootinfo.fb.phys_addr + fb_bytes);

        u64 fb_slots = (fb_bytes + 0x1FFFFFUL) >> 21;
        if (fb_slots > FB_PD_SLOTS) fb_slots = FB_PD_SLOTS;
        if (fb_slots)
            pmm_reserve((u64)FB_PD_BASE << 21, ((u64)FB_PD_BASE + fb_slots) << 21);

        pmm_reserve((u64)FB_DB_PD_BASE << 21,
                    ((u64)FB_DB_PD_BASE + FB_DB_SLOTS) << 21);
    }

    pmm_reserve(96UL << 21, 97UL << 21);

    pmm_reserve(128UL << 21, 129UL << 21);
    pmm_reserve(256UL << 21, 272UL << 21);

    pmm_reserve(108UL << 21, 109UL << 21);

    /* The kstack guard window turns two 2 MiB alias slots (PD 144..145,
     * phys 288..292 MiB) into 36 KiB stacks with an unmapped hole below
     * each, so those frames have no high-half alias left and must never be
     * handed out (same rule as the framebuffer windows above). */
    pmm_reserve((u64)KSTACK_PD_BASE << 21, ((u64)KSTACK_PD_BASE + 2) << 21);

    /* The EFI firmware pages acpi_init() still has to read: pmm_init() below
     * must never hand them out. */
    boot_reserve_firmware();

    pmm_init();
    vmm_init();
    kheap_init();
    /* RSDP/MADT before cpu_init(): ioapic_init() takes the IOAPIC address
     * from the MADT, and smp_init() (further down) enumerates APs from it.
     * The RSDP read is direct (below 1 MiB); the tables themselves are
     * copied through the bounce window in acpi.c — real firmware parks
     * them above the identity window, where a plain dereference is a wild
     * read.  Runs after vmm_init() because it needs vmm_map_kernel_page. */
    acpi_init();
    cpu_init();
    pit_init(HZ);

#ifdef CONFIG_KTEST
    /* Self-test stage 2 of 3: the allocators and the page tables, each
     * expected to give back exactly what it took. */
    ktest_run(KTEST_MM);
#endif

    /* Map framebuffer into kernel VA (needs pmm + vmm ready). */
    if (bootinfo.fb.ok && bootinfo.fb.phys_addr) fb_init();

    ps2_mouse_init();
    ps2_kbd_init();
    serial_irq_init();

    vfs_init();
    /* After devfs exists, before sysfs enumerates the device list. */
    random_register_devs();

    ahci_init();
    /* three outcomes, and they are not two -- a disk that mounted but
     * carries no /bin/init is placed at /mnt..., which is neither "we boot
     * from this" nor "there is no disk". */
    if (vfs_try_mount_disk() == 0)
        kprintf("[vfs] disk mounted at /\n");
    else if (vfs_data_volume_ready())
        kprintf("[vfs] only data volumes mounted (no disk carries /bin/init)\n");
    else
        kprintf("[vfs] no disk found\n");

    do_global_ctors();

    sched_init();

#ifdef CONFIG_KTEST
    /* "/" is ext2; the FAT cases still need a FAT32 volume. */
    ktest_seed_fat_volume();
    ktest_run(KTEST_LATE);
    ktest_summary();
#endif

    /* bind the raw input streams to the ring3 readers in /mod.
     *
     * Placed HERE rather than next to ps2_kbd_init()/ps2_mouse_init() on
     * purpose.  Each channel would otherwise take one of the eight dipc
     * slots, and t_dipc's capacity valve measures exactly those eight (it
     * fills the table to LNXRM_DIPC_MAX and expects the ninth to answer
     * ENOSPC) -- creating them earlier turns that case into a red herring
     * instead of a test.  This is also after every allocator the channels
     * need (kmalloc, the ring frames) is up and before pid 1, so init's
     * /mod scan finds channels that already answer.
     *
     * Until these lines the "kbd"/"mouse" channels do not exist, so the
     * /mod modules' kdipc_open() would answer -ENOENT; the IRQ stubs decode
     * locally and nothing is lost -- there is no ring3 reader yet. */
    kbd_decode_init();
    mouse_decode_init();

    if (kernel_spawn("/bin/init") < 0) {
        kprintf("\033[34mStop!\033[0m\n");
        /* No LAPIC timer yet -- lapic_timer_start() is below -- so no tick
         * will ever present this.  Same reason panic() flips. */
        fb_flip();
        for (;;) __asm__ volatile("hlt");
    }

    /* ---- start SMP: launch Application Processors ---- */
    /* Measure the LAPIC period + TSC rate ONCE on the BSP first: APs
     * arm their timers from the cached period (calibrating per-AP would
     * race this CPU for the PIT latch port). */
    lapic_timer_calibrate();
    smp_init();
#ifdef CONFIG_KTEST
    /* Boot-time ktest stages all precede AP bring-up; prove the remote TLB
     * handshake here, against a live AP, before user space runs munmap. */
    extern void tlb_selftest_after_smp(void);
    tlb_selftest_after_smp();
#endif

    /* Periodic tick: BSP LAPIC timer -> vector 32 -> pit_handler.
     * (PIT/IOAPIC IRQ0 does not set LAPIC IRR on this platform.) */
    lapic_timer_start(32, HZ);

    /* /sys publishes the block/char registries and every CPU, so it runs
     * once the disk probe and AP bring-up have filled them. */
    sysfs_init();

    /* Boot summary: what is still free after every init allocation ran,
     * and how long the C entry -> SMP bring-up path took. */
    u64 avail = pmm_free_bytes();
    kprintf("[mem] available memory %lu.%lu MiB\n", avail >> 20,
            ((avail & 0xFFFFF) * 10) >> 20);
    u64 tpm = tsc_per_ms();
    kprintf("[boot] ready in %lu ms\n", tpm ? (rdtsc() - tsc_boot) / tpm : 0);

    __asm__ volatile("sti");
    idle_loop();
}
