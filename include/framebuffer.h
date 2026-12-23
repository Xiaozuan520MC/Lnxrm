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

#define FB_MAX_DIM 8192

#define FB_VMA 0xffffffff8d000000UL /* PD_HI[104], 4 KiB pages */

#define FB_PD_BASE    104
#define FB_PD_SLOTS   8
#define FB_MAX_BYTES  (FB_PD_SLOTS * 0x200000UL)

/* ---- double buffering (default on) */
#define FB_DB_PD_BASE 97
#define FB_DB_SLOTS   7
#define FB_DB_VMA     0xffffffff8c200000UL /* PD_HI[97], 4 KiB pages */
#define FB_DB_MAX_BYTES (FB_DB_SLOTS * 0x200000UL)

LNXRM_STATIC_ASSERT(PD_SLOT_OF(FB_DB_VMA) == FB_DB_PD_BASE,
                    "FB_DB_VMA must sit in PD_HI[97]");

extern u32 fb_width;
extern u32 fb_height;
extern u32 fb_pitch;
extern u32 fb_bpp;   /* actual depth of the running mode (8/15/16/24/32) */
extern u32 fb_pxsz;  /* bytes per stored pixel */

void fb_init(void);

/* ---- double buffering (default on) */
void fb_flip(void);
void fb_flip_unlocked(void);
void fb_memtype_program(void);
int fb_double_buffered(void); /* 1 = a back surface is in use */

/* ---- /dev/fb0 mmap (the blit path) */
u64 fb_back_bytes(void);
u64 fb_back_page_pa(u64 off);
void fb_mark_dirty_rect(u32 x, u32 y, u32 w, u32 h);
struct lnxrm_fb_layout;
void fb_layout_describe(struct lnxrm_fb_layout *out);
void fb_tick_flush(void);

void fb_clear(u32 color);
void fb_fill_rect(u32 x, u32 y, u32 w, u32 h, u32 color);
void fb_draw_char(u32 x, u32 y, char ch, u32 fg, u32 bg);
void fb_puts(u32 x, u32 y, const char *s, u32 fg, u32 bg);

/* ---- ownership: one surface, one owner */
u32 fb_owner_get(void);   /* the pid holding it; 0 = free */
bool fb_claim(u32 pid);   /* may `pid` draw?  Claims a free surface */
void fb_disown(u32 pid);  /* clear it -- only if `pid` is the holder */

/* ---- self-test hooks (ktest/t_fb.c, t_draw.c) */
struct fb_layout {
    u32 r_pos, r_size;
    u32 g_pos, g_size;
    u32 b_pos, b_size;
    u32 pxsz; /* bytes per stored pixel (1 = paletted 8bpp) */
};
void fb_layout_get(struct fb_layout *l);
void fb_layout_set(const struct fb_layout *l);
u32 fb_pack(u8 r, u8 g, u8 b);   /* 8-bit channels -> stored pixel */
u32 fb_rgb_px(u32 rgb);          /* 0x00RRGGBB -> stored pixel */
bool fb_read_px(u32 x, u32 y, u32 *out); /* false when off-screen/unmapped */
void fb_write_px(u32 x, u32 y, u32 raw); /* stored value, no colour conversion */
bool fb_read_front_px(u32 x, u32 y, u32 *out);
void fb_poke_back_px(u32 x, u32 y, u32 raw);

void fb_console_init(void);
void fb_console_putc(char c);
void fb_console_flush(void);
void fb_console_get(int *row, int *col, int *rows, int *cols);
extern int fb_active;

#define FB_CELL_W 8
#define FB_CELL_H 16

#define FB_CLR_BLACK    0x000000
#define FB_CLR_GREEN    0x008000
#define FB_CLR_NAVY     0x000080
#define FB_CLR_PURPLE   0x800080
#define FB_CLR_TEAL     0x008080
#define FB_CLR_LGREY    0xc0c0c0
#define FB_CLR_DGREY    0x808080
#define FB_CLR_RED      0xff0000
#define FB_CLR_BROWN    0xff8040
#define FB_CLR_WHITE    0xffffff
#define FB_CLR_LBLUE    0x6699ff
#define FB_CLR_LGREEN   0x66ff66
#define FB_CLR_LCYAN    0x66ffff
#define FB_CLR_LRED     0xff6666
#define FB_CLR_LMAGENTA 0xff66ff
#define FB_CLR_YELLOW   0xffff00

#ifdef __cplusplus
}
#endif
