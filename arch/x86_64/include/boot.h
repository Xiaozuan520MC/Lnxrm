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

#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct e820_entry {
    u64 addr;
    u64 size;
    u32 type;
} __attribute__((packed));

struct boot_efi_info {
    u32 signature;      /* 0x1c0: 0x34364C45 = "EL64" (GRUB, x86_64) */
    u32 systab;         /* 0x1c4: EFI_SYSTEM_TABLE *, low 32 bits */
    u32 memdesc_size;   /* 0x1c8 */
    u32 memdesc_version;/* 0x1cc */
    u32 memmap;         /* 0x1d0: EFI memory map, low 32 bits */
    u32 memmap_size;    /* 0x1d4 */
    u32 systab_hi;      /* 0x1d8: EFI_SYSTEM_TABLE *, high 32 bits */
    u32 memmap_hi;      /* 0x1dc: EFI memory map, high 32 bits */
} __attribute__((packed));

struct boot_params {
    u8 _pad0[0x70];
    u64 acpi_rsdp_addr;             /* 0x70, protocol 2.15 */
    u8 _pad1[0x1c0 - 0x78];
    struct boot_efi_info efi_info;  /* 0x1c0 */
    u8 _pad2[0x1e8 - 0x1e0];
    u8 e820_entries;
    u8 _pad3[0x2d0 - 0x1e9];
    struct e820_entry e820_map[128];
} __attribute__((packed));

#define E820_RAM 1

struct vbe_lfb_info {
    u32 phys_addr;      /* VBE PhysBasePtr                        (0x8C00) */
    u32 pitch;          /* BytesPerScanLine                       (0x8C04) */
    u16 width;          /* XResolution                            (0x8C08) */
    u16 height;         /* YResolution                            (0x8C0A) */
    u8 bpp;             /* BitsPerPixel                           (0x8C0C) */
    u8 ok;              /* 1 when a mode was found and set        (0x8C0D) */
    u8 memory_model;    /* 4 = packed pixel, 6 = direct colour    (0x8C0E) */
    u8 r_pos;           /* RedFieldPosition                       (0x8C0F) */
    u8 r_size;          /* RedMaskSize                            (0x8C10) */
    u8 g_pos;           /* GreenFieldPosition                     (0x8C11) */
    u8 g_size;          /* GreenMaskSize                          (0x8C12) */
    u8 b_pos;           /* BlueFieldPosition                      (0x8C13) */
    u8 b_size;          /* BlueMaskSize                           (0x8C14) */
    u16 mode;           /* VBE mode number                        (0x8C15) */
} __attribute__((packed));


struct screen_lfb {
    u8 _pad0[0x0f];
    u8 orig_video_isVGA; /* 0x0f */
    u8 _pad1[0x12 - 0x10];
    u16 lfb_width;      /* 0x12 */
    u16 lfb_height;     /* 0x14 */
    u16 lfb_depth;      /* 0x16 */
    u32 lfb_base;       /* 0x18 */
    u32 lfb_size;       /* 0x1c, KiB */
    u16 _cl[2];         /* 0x20 */
    u16 lfb_linelength; /* 0x24, bytes per scan line */
    u8 red_size;        /* 0x26 */
    u8 red_pos;         /* 0x27 */
    u8 green_size;      /* 0x28 */
    u8 green_pos;       /* 0x29 */
    u8 blue_size;       /* 0x2a */
    u8 blue_pos;        /* 0x2b */
    u8 rsvd_size;       /* 0x2c */
    u8 rsvd_pos;        /* 0x2d */
    u8 _pad2[0x36 - 0x2e]; /* 0x2e..0x35: vesapm/vesa_attrib/pages */
    u32 capabilities;   /* 0x36, VIDEO_CAPABILITY_* */
    u32 ext_lfb_base;   /* 0x3a, high 32 bits of the LFB address */
} __attribute__((packed));

#define VIDEO_CAPABILITY_64BIT_BASE (1u << 1)

#define VIDEO_TYPE_VLFB 0x23
#define VIDEO_TYPE_EFI  0x70

struct fb_info {
    u64 phys_addr;
    u32 width;
    u32 height;
    u32 pitch;
    u8 bpp;
    u8 ok;
    u8 memory_model;
    u8 r_pos, r_size;
    u8 g_pos, g_size;
    u8 b_pos, b_size;
    u16 mode; /* VBE mode number, 0 when the loader set the mode */
};

struct boot_info {
    char cmdline[512];
    struct e820_entry map[128];
    int map_len;
    struct fb_info fb;
    u64 params_pa;  /* physical address of boot_params (0 when none) */
    u64 efi_systab; /* EFI_SYSTEM_TABLE *, 0 on BIOS (see acpi.c) */
    u64 acpi_rsdp;  /* boot_params.acpi_rsdp_addr, copied before pmm_init() */
};

extern struct boot_info bootinfo;

#ifndef __cplusplus
_Static_assert(offsetof(struct boot_params, acpi_rsdp_addr) == 0x70,
               "boot_params layout");
_Static_assert(offsetof(struct boot_params, efi_info) == 0x1c0,
               "boot_params layout");
_Static_assert(offsetof(struct boot_params, e820_entries) == 0x1e8,
               "boot_params layout");
_Static_assert(offsetof(struct boot_params, e820_map) == 0x2d0,
               "boot_params layout");
_Static_assert(sizeof(struct screen_lfb) == 0x3e, "screen_info layout");
_Static_assert(offsetof(struct screen_lfb, lfb_width) == 0x12, "screen_info layout");
_Static_assert(offsetof(struct screen_lfb, lfb_linelength) == 0x24, "screen_info layout");
_Static_assert(offsetof(struct screen_lfb, capabilities) == 0x36, "screen_info layout");
_Static_assert(offsetof(struct screen_lfb, ext_lfb_base) == 0x3a, "screen_info layout");
_Static_assert(sizeof(struct vbe_lfb_info) == 0x17, "setup.asm block layout");
#endif

void start_kernel(void);

#ifdef __cplusplus
}
#endif
