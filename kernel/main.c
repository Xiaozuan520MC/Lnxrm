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

extern void (*__init_array_start[])(void);
extern void (*__init_array_end[])(void);

static void do_global_ctors(void)
{
    for (size_t i = 0; &__init_array_start[i] < __init_array_end; i++) __init_array_start[i]();
}

int kernel_spawn(const char *path);

bool kern_text_ptr(u64 p)
{
    extern char __kernel_start[];
    extern char __kernel_end[];
    return p >= (u64)__kernel_start && p < (u64)__kernel_end;
}

#define E820_COUNT_ADDR 0x6FFCUL
#define E820_TABLE_ADDR 0x7000UL

#define VBE_FB_INFO_ADDR 0x8C00UL

#define EFI_HANDOFF_ADDR 0x4D0000UL
#define EFI_HANDOFF_MAGIC 0x21494645UL /* "EFI!" */

#define EFI_LOADER_SIG_EL64 0x34364C45UL /* "EL64" in boot_params.efi_info */

static bool boot_pa_ok(u64 pa, u64 n)
{
    return pa >= 0x1000 && pa < PMM_WINDOW_TOP && n <= PMM_WINDOW_TOP - pa;
}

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

static void boot_read_efi_info(void)
{
    bootinfo.params_pa = boot_params_pa();
    bootinfo.efi_systab = boot_efi_systab();
    if (bootinfo.params_pa) {
        const struct boot_params *bp =
            (const struct boot_params *)(u64)bootinfo.params_pa;
        bootinfo.acpi_rsdp = bp->acpi_rsdp_addr;
        if (!bootinfo.efi_systab &&
            bp->efi_info.signature == EFI_LOADER_SIG_EL64)
            bootinfo.efi_systab =
                ((u64)bp->efi_info.systab_hi << 32) | bp->efi_info.systab;
    }
}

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
    u64 grub_params_pa = boot_params_pa();

    if (grub_params_pa) {
        const struct boot_params *grub_bp = (const struct boot_params *)(u64)grub_params_pa;
        u32 n = grub_bp->e820_entries;
        if (n > 128) n = 128;
        for (u32 i = 0; i < n; i++)
            boot_add_e820(grub_bp->e820_map[i].addr, grub_bp->e820_map[i].size,
                          grub_bp->e820_map[i].type);
    } else {
        u32 n = *(volatile u32 *)E820_COUNT_ADDR;
        if (n > 128) n = 128;
        const volatile struct e820_entry *src = (const volatile struct e820_entry *)E820_TABLE_ADDR;
        for (u32 i = 0; i < n; i++)
            boot_add_e820(src[i].addr, src[i].size, src[i].type);
    }
}

static void boot_read_vbe(void)
{
    memset(&bootinfo.fb, 0, sizeof(bootinfo.fb));

    u64 grub_params_pa = boot_params_pa(); /* see boot_collect_e820() */
    if (grub_params_pa) {
        const struct screen_lfb *si =
            (const struct screen_lfb *)(u64)grub_params_pa;
        u8 type = si->orig_video_isVGA;
        if (type == VIDEO_TYPE_VLFB || type == VIDEO_TYPE_EFI) {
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

#define CMDLINE_QEMU_PA 0x20000UL

static void boot_read_cmdline(void)
{
    bootinfo.cmdline[0] = 0;
    u64 params = boot_params_pa(); /* see boot_collect_e820() */
    u32 ptr = params ? *(volatile u32 *)(params + 0x228) : 0;
    if (!ptr && !params) ptr = CMDLINE_QEMU_PA;
    if (!ptr || !boot_pa_ok(ptr, sizeof(bootinfo.cmdline))) return;
    const volatile char *s = (const volatile char *)(u64)ptr;
    u32 i;
    for (i = 0; i < sizeof(bootinfo.cmdline) - 1 && s[i]; i++)
        bootinfo.cmdline[i] = s[i];
    bootinfo.cmdline[i] = 0;
}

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

/* ---- KASLR: random physical + virtual load base */

#define KASLR_LINK_PA     0x100000UL   /* LMA the payload was inflated to */
#define KASLR_ALIGN       0x200000UL   /* PD_HI maps 2 MiB pages */
#define KASLR_WINDOW_END  0x4000000UL  /* PD_HI covers physical [0, 64 MiB) */
#define KASLR_HEADROOM    (18UL << 20) /* pmm_init: span_hi >= kern_end + 18 MiB */
#define KASLR_RELOC_MAGIC 0x4C53414BUL /* "KASL" */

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

u64 kaslr_phys_base;
u64 kaslr_slide;
static bool kaslr_done;

__attribute__((noreturn)) static void kaslr_jump(u64 slide)
{
    __asm__ __volatile__("lea __boot_stack_top-8(%0), %%rsp\n\t"
                         "lea start_kernel(%0), %%rax\n\t"
                         "jmp *%%rax" ::"r"(slide)
                         : "rax", "memory");
    __builtin_unreachable();
}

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

    for (u32 i = 0; usable && i < tab->count; i++) {
        u32 off = tab->site[i].off, width = tab->site[i].width;
        usable = (width == 8 || width == 4) && off <= image - width;
    }

    if (usable) {
        boot_collect_e820();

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
                *(u64 *)((uptr)&kaslr_phys_base + slide) = pa;
                *(u64 *)((uptr)&kaslr_slide + slide) = slide;
                *(bool *)((uptr)&kaslr_done + slide) = true;
                kaslr_jump(slide);
            }
        }
    }

    kaslr_phys_base = KASLR_LINK_PA;
    kaslr_done = true;
}

/* Boot progress, published only for the hang reporter in sched.c: if the BSP
 * stops here, another CPU can say which step never finished. */
volatile u32 boot_stage;

/* "diag" on the kernel cmdline turns on the noisy boot diagnostics: the first
 * syscalls of each program and the 5 s liveness line.  The text-console image
 * passes it; a normal boot stays quiet. */
bool diag;
bool nopcid; /* P1: "nopcid" cmdline -- legacy untagged-CR3 A/B 对拍 */

static bool cmdline_has(const char *needle)
{
    for (const char *p = bootinfo.cmdline; *p; p++) {
        const char *a = p, *b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return true;
    }
    return false;
}

__attribute__((no_stack_protector))
void start_kernel(void)
{
    u64 tsc_boot = rdtsc();

    random_init();
    if (!kaslr_done) kaslr_early();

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
    diag = cmdline_has("diag");
    { /* P1: "nopcid" forces the legacy untagged-CR3 path (A/B 对拍用). */
        nopcid = cmdline_has("nopcid");
        /* P2: PTI defaults ON; "nopti"/"pti=off" falls back to one CR3. */
        extern bool g_pti_on;
        if (cmdline_has("nopti") || cmdline_has("pti=off")) g_pti_on = false;
    }
    klog_init();
    if (bootinfo.cmdline[0])
        klogf(LOG_DEBUG, "[boot] cmdline='%s'\n", bootinfo.cmdline);

    extern char __kernel_start[], __bss_end[];
    u64 klo = VIRT_TO_PHYS((uptr)__kernel_start);
    u64 khi = ALIGN_UP(VIRT_TO_PHYS((uptr)__bss_end), PAGE_SIZE);
    klogf(LOG_DEBUG, "[boot] kernel image phys 0x%lx..0x%lx (%lu KiB)\n", klo, khi,
          (khi - klo) >> 10);

#ifdef CONFIG_KTEST
    ktest_run(KTEST_EARLY);
#endif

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

    pmm_reserve((u64)KSTACK_PD_BASE << 21, ((u64)KSTACK_PD_BASE + 2) << 21);

    boot_reserve_firmware();

    pmm_init();
    vmm_init();
    kheap_init();
    { /* P2 KPTI: build the trampoline window + sweep PG_G before any task
       * or AP exists; needs pmm + vmm only. */
        extern void pti_init(void);
        pti_init();
    }
    acpi_init();
    cpu_init();
    if (diag) {
        extern bool g_pcid_on, g_pti_on;
        const char *mode = g_pti_on
            ? (g_pcid_on ? "pti=on pcid=on" : "pti=on pcid=off")
            : (g_pcid_on ? "pti=off pcid=on" : "legacy");
        kprintf("[pti] mode: %s\n", mode);
    }
    pit_init(HZ);

#ifdef CONFIG_KTEST
    ktest_run(KTEST_MM);
#endif

    if (bootinfo.fb.ok && bootinfo.fb.phys_addr) fb_init();

    ps2_mouse_init();
    ps2_kbd_init();
    serial_irq_init();

    vfs_init();
    /* After devfs exists, before sysfs enumerates the device list. */
    random_register_devs();

    ahci_init();
    if (vfs_try_mount_disk() == 0)
        kprintf("[vfs] disk mounted at /\n");
    else if (vfs_data_volume_ready())
        kprintf("[vfs] only data volumes mounted (no disk carries /bin/init)\n");
    else
        kprintf("[vfs] no disk found\n");

    do_global_ctors();

    sched_init();
    boot_stage = 1;

#ifdef CONFIG_KTEST
    ktest_seed_fat_volume();
    ktest_run(KTEST_LATE);
    ktest_summary();
#endif

    kbd_decode_init();
    mouse_decode_init();

    if (kernel_spawn("/bin/init") < 0) {
        kprintf("\033[34mStop!\033[0m\n");
        fb_flip();
        for (;;) __asm__ volatile("hlt");
    }
    boot_stage = 2;

    lapic_timer_calibrate();
    boot_stage = 3;
    smp_init();
    boot_stage = 4;
#ifdef CONFIG_KTEST
    extern void tlb_selftest_after_smp(void);
    tlb_selftest_after_smp();
#endif

    lapic_timer_start(32, HZ);
    boot_stage = 5;

    u64 avail = pmm_free_bytes();
    boot_stage = 65;
    kprintf("[mem] available memory %lu.%lu MiB\n", avail >> 20,
            ((avail & 0xFFFFF) * 10) >> 20);
    boot_stage = 66;
    u64 tpm = tsc_per_ms();
    boot_stage = 67;
    kprintf("[boot] ready in %lu ms\n", tpm ? (rdtsc() - tsc_boot) / tpm : 0);
    boot_stage = 68;

    __asm__ volatile("sti");
    boot_stage = 7;
    /* /sys is populated with the machine fully up: a slow or wedged sysfs
     * walk must not be able to cost the boot, and here it cannot. */
    sysfs_init();
    boot_stage = 8;
    idle_loop();
}
