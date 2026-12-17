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

/* sanity limit on a mode's dimensions; the real ceiling is FB_MAX_BYTES */
#define FB_MAX_DIM 8192

#define FB_VMA 0xffffffff8d000000UL /* PD_HI[104], 4 KiB pages */

/* The framebuffer lives in its own high-half PD window: slots
 * [FB_PD_BASE, FB_PD_BASE + FB_PD_SLOTS) = [104,112) = 16 MiB.  Those PD
 * entries are not physical aliases, so the pages they would otherwise map
 * have no high-half window left and must stay out of the buddy allocator
 * (see start_kernel). */
#define FB_PD_BASE    104
#define FB_PD_SLOTS   8
#define FB_MAX_BYTES  (FB_PD_SLOTS * 0x200000UL)

/* ---- double buffering (default on) ----
 * fb_init() draws into an offscreen *back* surface in ordinary WB RAM and
 * keeps the visible LFB as the front surface; fb_flip() copies whatever
 * was drawn since the last present -- the dirty region -- onto the
 * screen.  The back surface lives in its
 * own PD window, slots [97,104) = 14 MiB, picked because it is the free
 * run just above the VGA window (slot 96) and clear of the LFB window
 * (104..107) and the ACPI bounce page (slot 108).
 *
 * Like every fixed window, its PD entries are not frame aliases, so the
 * physical pages they shadow (194..208 MiB) have no high-half alias left
 * and start_kernel() keeps them out of the buddy; vmm_init() filters the
 * same slots out of the alias loop.  A mode whose front *and* back surface
 * would not fit the window (back > 14 MiB, i.e. beyond ~2048x1536x32)
 * keeps single buffering instead -- fb_init() says so on the console. */
#define FB_DB_PD_BASE 97
#define FB_DB_SLOTS   7
#define FB_DB_VMA     0xffffffff8c200000UL /* PD_HI[97], 4 KiB pages */
#define FB_DB_MAX_BYTES (FB_DB_SLOTS * 0x200000UL)

LNXRM_STATIC_ASSERT(PD_SLOT_OF(FB_DB_VMA) == FB_DB_PD_BASE,
                    "FB_DB_VMA must sit in PD_HI[97]");

/* runtime values set from VBE mode info */
extern u32 fb_width;
extern u32 fb_height;
extern u32 fb_pitch;
extern u32 fb_bpp;   /* actual depth of the running mode (8/15/16/24/32) */
extern u32 fb_pxsz;  /* bytes per stored pixel */

void fb_init(void);

/* ---- double buffering (default on) ----
 * Every drawing call above goes to the offscreen back surface.  fb_flip()
 * publishes it: the box written since the last present is copied into the
 * visible LFB row by row (a char cell costs 8x16, a scrolled screen costs
 * a full copy), so the screen shows either the old frame or the new one,
 * never a half-drawn one.  It is a no-op in single-buffered mode (back-
 * surface allocation failed, or the mode is too big for the window).
 * The copy runs under console_out_lock, which every back-surface writer
 * also holds for its whole write -- that is what stops a scroll on the
 * other CPU from landing mid-copy (two frames stacked on one screen). */
void fb_flip(void);
/* panic() only: present without taking console_out_lock, for callers
 * that may already hold it (a BUG in the console path must not spin) or
 * where the machine is dying anyway (see framebuffer.c). */
void fb_flip_unlocked(void);
/* Program this CPU's LFB memory type: a WC slot in IA32_PAT when firmware
 * left none, and -- on the first caller, the BSP -- a WC MTRR over the
 * aperture when firmware left it to a UC default, whose state every AP
 * then adopts, so all CPUs store to the LFB with the same type.  The BSP
 * runs it from fb_init() before the LFB is mapped, every AP from the top
 * of ap_main() before it can touch the screen. */
void fb_memtype_program(void);
int fb_double_buffered(void); /* 1 = a back surface is in use */

/* ---- /dev/fb0 mmap (the blit path) ----
 * The back surface is what ring3 maps: it composes with everything else on
 * the same surface, and fb_flip()/FBIO_PRESENT publishes what it wrote.
 * fb_back_bytes() answers 0 in single-buffered mode (nothing to map);
 * fb_back_page_pa() answers the physical address of the 4 KiB page holding
 * `off`, or 0 when `off` is outside the surface.  fb_mark_dirty_rect() is the
 * box a direct writer must declare, because a store through user space
 * cannot mark itself. */
u64 fb_back_bytes(void);
u64 fb_back_page_pa(u64 off);
void fb_mark_dirty_rect(u32 x, u32 y, u32 w, u32 h);
/* Fill `out` with the stored-pixel description ring3 packs against. */
struct lnxrm_fb_layout;
void fb_layout_describe(struct lnxrm_fb_layout *out);
/* The BSP tick calls this: present the back surface if anything drew into
 * it, at most once per couple of ticks.  Console and drawing-syscall
 * output mark the region they touched; nobody has to remember to flip for
 * the screen to catch up -- fb_flip() is for a program that wants its
 * frame to land as one frame, right now. */
void fb_tick_flush(void);

/* drawing primitives shared with the fb_* syscalls (24-28) and the
 * console above; all clip to the visible area.  Every colour argument is a
 * true-colour 0x00RRGGBB value (24-bit RGB carried in a 32-bit word); there
 * is no palette lookup anywhere in the drawing path. */
void fb_clear(u32 color);
void fb_fill_rect(u32 x, u32 y, u32 w, u32 h, u32 color);
void fb_draw_char(u32 x, u32 y, char ch, u32 fg, u32 bg);
void fb_puts(u32 x, u32 y, const char *s, u32 fg, u32 bg);

/* ---- ownership: one surface, one owner ----
 * CAP_FB answers "may this process draw at all". It cannot
 * answer "which of two privileged processes is talking to the screen",
 * which is what this record answers: the first drawing call claims the
 * surface, every later drawer is refused until the holder exits.
 *
 * The state lives in the driver, but nothing in the drawing path above
 * consults it -- those primitives are shared with the text console, and a
 * console that could be refused by a user process would be a console a
 * user process could mute.  Enforcement happens in the syscall layer
 * (fb_owner_gate in kernel/syscall.c); only the record and the two
 * operations on it live here.
 *
 * Release is deliberately not here either: the holder is a pid, and a
 * pid stops meaning anything when its task dies, so sys_exit drops it
 * (kernel/sched/task.c).  Every way a task dies ends in sys_exit -- the syscall
 * itself, SIGKILL, a terminating signal, the #PF/#GP default -- and pids
 * are handed out by a counter that never reuses them, so one release
 * point covers everything that can happen. */
u32 fb_owner_get(void);   /* the pid holding it; 0 = free */
bool fb_claim(u32 pid);   /* may `pid` draw?  Claims a free surface */
void fb_disown(u32 pid);  /* clear it -- only if `pid` is the holder */

/* ---- self-test hooks (ktest/t_fb.c, t_draw.c) ----
 * fb_pack()/fb_rgb_px() are pure but file-static and the channel layout is
 * private state, so these let the boot self-test drive every bit layout a
 * loader could hand us and read back what a drawing call actually stored.
 * Callers that change the layout must restore it with fb_layout_get(). */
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
/* ktest only: the same read against the *visible* surface.  fb_read_px()
 * above reads whatever a drawing call last wrote, which with double
 * buffering is the offscreen back surface -- so it cannot by itself show
 * that a flip moved pixels onto the screen. */
bool fb_read_front_px(u32 x, u32 y, u32 *out);
/* ktest only: store one raw pixel into the back surface *without* marking
 * it dirty.  A present copies exactly the marked region, and that property
 * is only observable through a write that does not mark. */
void fb_poke_back_px(u32 x, u32 y, u32 raw);

/* framebuffer text console (mirrors VGA text mode) */
void fb_console_init(void);
void fb_console_putc(char c);
/* End of a console write batch: called from console_out_unlock() so each
 * printed message becomes one frame before the first timer tick.  No-op
 * once ticks own presenting (see framebuffer.c). */
void fb_console_flush(void);
/* Cursor and grid of the frame buffer console, for the boot self-test.
 * Any pointer may be NULL. */
void fb_console_get(int *row, int *col, int *rows, int *cols);
extern int fb_active;

/* console cell size in pixels (8x16 font) */
#define FB_CELL_W 8
#define FB_CELL_H 16

/* 16 named colours, each a 0x00RRGGBB value usable as any fb_* colour */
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
/* bright / saturated extras */
#define FB_CLR_LBLUE    0x6699ff
#define FB_CLR_LGREEN   0x66ff66
#define FB_CLR_LCYAN    0x66ffff
#define FB_CLR_LRED     0xff6666
#define FB_CLR_LMAGENTA 0xff66ff
#define FB_CLR_YELLOW   0xffff00

#ifdef __cplusplus
}
#endif
