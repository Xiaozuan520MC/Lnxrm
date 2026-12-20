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

/* The framebuffer text console: ANSI escape handling, the cell grid, its
 * scroll and the software cursor.  Split out of framebuffer.c; the surface
 * itself, the dirty-box present clock and the drawing primitives stay in
 * framebuffer.c and are declared in fb_internal.h. */
#include <framebuffer.h>
#include <console.h>
#include <font8x16.h>
#include <cpu.h>
#include <sys/spinlock.h>
#include <internal/fb_internal.h>

/* ---- framebuffer text console ---- */
static int fbc_cols, fbc_rows;

int fb_active = 0;
static int fbc_row, fbc_col;
static u32 fbc_fg = FB_CLR_LGREY;
static u32 fbc_bg = FB_CLR_BLACK;

/* ANSI 30-37 / 40-47 code -> 0x00RRGGBB.  ansi_color_index() itself still
 * returns a 0-7 VGA index for the serial console, which speaks indices. */
static u32 ansi_rgb(int idx)
{
    static const u32 vga[16] = {FB_CLR_BLACK,    FB_CLR_RED,      FB_CLR_GREEN,
                                FB_CLR_BROWN,    FB_CLR_NAVY,     FB_CLR_PURPLE,
                                FB_CLR_TEAL,     FB_CLR_LGREY,    FB_CLR_DGREY,
                                FB_CLR_LBLUE,    FB_CLR_LGREEN,   FB_CLR_LCYAN,
                                FB_CLR_LRED,     FB_CLR_LMAGENTA, FB_CLR_YELLOW,
                                FB_CLR_WHITE};
    return vga[idx & 15];
}

/* ANSI escape state machine (tokenizer shared with print.c) */
static struct ansi_seq fbc_ansi;

static void fbc_cursor(int show)
{
    if (!fb_front) return;
    u32 c = show ? FB_CLR_LGREY : fbc_bg;
    for (u32 dy = FB_CELL_H - 2; dy < FB_CELL_H; dy++)
        for (u32 dx = 0; dx < FB_CELL_W; dx++)
            fb_put_pixel(fbc_col * FB_CELL_W + dx, fbc_row * FB_CELL_H + dy, c);
}
static void fbc_esc_process(const char *buf, int len)
{
    char last = buf[len - 1];
    if (last == 'J') {
        if (len >= 2 && buf[0] == '2') {
            fb_clear(fbc_bg);
            fbc_row = fbc_col = 0;
        }
    } else if (last == 'H') {
        int row = 1, col = 1, num = 0, have = 0, semi = 0;
        for (int i = 0; i < len - 1; i++) {
            if (buf[i] >= '0' && buf[i] <= '9') {
                num = num * 10 + (buf[i] - '0');
                have = 1;
            } else if (buf[i] == ';') {
                if (have) {
                    row = num;
                    num = 0;
                    have = 0;
                }
                semi = 1;
            }
        }
        /* CSI n H = row n, column 1; only a ';' introduces the column */
        if (semi) {
            if (have) col = num;
        } else if (have) {
            row = num;
        }
        fbc_row = row - 1;
        fbc_col = col - 1;
        if (fbc_row < 0) fbc_row = 0;
        if (fbc_row >= fbc_rows) fbc_row = fbc_rows - 1;
        if (fbc_col < 0) fbc_col = 0;
        if (fbc_col >= fbc_cols) fbc_col = fbc_cols - 1;
    } else if (last == 'm') {
        if (len == 1) { /* ESC[m == ESC[0m: empty parameter list = reset */
            fbc_fg = FB_CLR_LGREY;
            fbc_bg = FB_CLR_BLACK;
            return;
        }
        int num = 0, have = 0;
        for (int i = 0; i < len; i++) {
            if (buf[i] >= '0' && buf[i] <= '9') {
                num = num * 10 + (buf[i] - '0');
                have = 1;
            } else if (buf[i] == ';' || i == len - 1) {
                if (have) {
                    if (num == 0) {
                        fbc_fg = FB_CLR_LGREY;
                        fbc_bg = FB_CLR_BLACK;
                    } else if (num >= 30 && num <= 37)
                        fbc_fg = ansi_rgb(ansi_color_index(num));
                    else if (num >= 40 && num <= 47)
                        fbc_bg = ansi_rgb(ansi_color_index(num - 10));
                    else if (num == 1)
                        fbc_fg = FB_CLR_WHITE;
                    num = 0;
                    have = 0;
                }
            }
        }
    }
}
static void fbc_scroll(void)
{
    u32 row_bytes = fb_pitch * FB_CELL_H;
    if (fbc_rows < 2) return;
    fb_copy_fwd((volatile void *)fb_ptr, (volatile void *)((volatile u8 *)fb_ptr + row_bytes),
                (size_t)row_bytes * (fbc_rows - 1));
    /* the raw copy above bypasses fb_store_px(), so it marks its rows
     * itself -- store first, mark after, like every other write */
    fb_mark_dirty(0, 0, fb_width, (u32)(fbc_rows - 1) * FB_CELL_H);
    /* clear the last text row (pixel-aware: memset would only fit 8bpp) */
    fb_fill_rect(0, (u32)(fbc_rows - 1) * FB_CELL_H, fb_width, FB_CELL_H, fbc_bg);
}
void fb_console_putc(char c)
{
    if (!fb_active) return;

    int r = ansi_feed(&fbc_ansi, c);
    if (r == ANSI_CONSUMED) {
        /* hide the software cursor while an escape runs: phase 1 is the ESC
         * byte itself, later sequence bytes keep phase != 1 so this fires
         * exactly once per sequence */
        if (fbc_ansi.phase == 1) fbc_cursor(0);
        fb_present_due();
        return;
    }
    if (r == ANSI_DONE) {
        fbc_esc_process(fbc_ansi.buf, fbc_ansi.len);
        fbc_cursor(1); /* redraw at wherever the sequence left the cursor */
        /* This is where double buffering pays for itself on the console:
         * the whole sequence lands as one present instead of blanking the
         * screen in front of the reader and repainting it afterwards. */
        fb_present_due();
        return;
    }

    fbc_cursor(0);

    switch (c) {
    case '\n':
        fbc_col = 0;
        if (++fbc_row >= fbc_rows) {
            fbc_scroll();
            fbc_row--;
        }
        break;
    case '\r':
        break;
    case '\t':
        fbc_col = (fbc_col / 8 + 1) * 8; /* tab stop, not a cell boundary */
        if (fbc_col >= fbc_cols) {
            fbc_col = 0;
            if (++fbc_row >= fbc_rows) {
                fbc_scroll();
                fbc_row--;
            }
        }
        break;
    case '\b':
        if (fbc_col > 0) {
            fbc_col--;
            fb_draw_char(fbc_col * FB_CELL_W, fbc_row * FB_CELL_H, ' ', fbc_fg, fbc_bg);
        }
        break;
    default:
        if (c >= 0x20 && c <= 0x7E) {
            fb_draw_char(fbc_col * FB_CELL_W, fbc_row * FB_CELL_H, c, fbc_fg, fbc_bg);
            if (++fbc_col >= fbc_cols) {
                fbc_col = 0;
                if (++fbc_row >= fbc_rows) {
                    fbc_scroll();
                    fbc_row--;
                }
            }
        }
    }

    fbc_cursor(1);
    fb_present_due();
}
void fb_console_init(void)
{
    fbc_cols = fb_width / FB_CELL_W;
    fbc_rows = fb_height / FB_CELL_H;
    fbc_row = fbc_col = 0;
    fb_clear(fbc_bg);
    fb_active = 1;

    int n = ring_get_count();
    for (int i = 0; i < n; i++) fb_console_putc(ring_get_char(i));

    /* Everything the console replayed is in the back surface; show it in
     * one piece rather than trickling it out through the present clock. */
    fb_flip();
}
/* published for the boot self-test (ktest/t_fb.c): the escape parser's
 * clamping and the scroll path are only visible through this state */
void fb_console_get(int *row, int *col, int *rows, int *cols)
{
    if (row) *row = fbc_row;
    if (col) *col = fbc_col;
    if (rows) *rows = fbc_rows;
    if (cols) *cols = fbc_cols;
}
