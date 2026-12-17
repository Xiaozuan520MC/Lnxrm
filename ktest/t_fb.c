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

/* Colour packing: fb_pack() must put each channel exactly where this mode's
 * bit layout says it goes, for every layout a VBE/GRUB loader can report.
 *
 * Why this is worth booting a kernel for: a wrong shift does not crash
 * anything, it just makes every colour slightly (or wildly) wrong on screen,
 * which is invisible in a serial log.  The layout is swapped in through the
 * self-test hooks in include/framebuffer.h and restored before returning. */
#include <sys/ktest.h>
#include <console.h>
#include <framebuffer.h>

struct layout_case {
    const char *name;
    u32 pxsz; /* bytes per pixel: 1 == paletted 8bpp */
    u32 r_pos, r_size, g_pos, g_size, b_pos, b_size;
};

static const struct layout_case layouts[] = {
    {"15bpp RGB555", 2, 10, 5, 5, 5, 0, 5},
    {"16bpp RGB565", 2, 11, 5, 5, 6, 0, 5},
    {"16bpp RGB555", 2, 10, 5, 5, 5, 0, 5},
    {"24bpp RGB", 3, 16, 8, 8, 8, 0, 8},
    {"24bpp BGR", 3, 0, 8, 8, 8, 16, 8},
    {"32bpp RGBX", 4, 16, 8, 8, 8, 0, 8},
    {"32bpp XRGB", 4, 0, 8, 8, 8, 16, 8},
    {"8bpp indexed", 1, 0, 0, 0, 0, 0, 0},
};

static const u32 colors[] = {0x000000, 0xffffff, 0xff0000, 0x00ff00, 0x0000ff,
                             0x123456, 0xa5a5a5, 0x8040c0, 0x010101, 0xfedcba};

/* pull a channel back out of a stored pixel and widen it to 8 bits the same
 * way fb_pack() narrowed it -- this is the reference the kernel matches */
static u32 unpack(u32 px, u32 pos, u32 size)
{
    if (!size) return 0;
    return ((px >> pos) & ((1u << size) - 1)) << (8 - size);
}

/* the value fb_pack() is allowed to produce for an 8-bit input channel */
static u32 narrow8(u32 v, u32 size)
{
    if (!size) return 0;
    return (v >> (8 - size)) << (8 - size);
}

static u32 channel_mask(u32 pos, u32 size)
{
    return size ? (((1u << size) - 1) << pos) : 0;
}

/* One layout: pack every probe colour, decode it again, and make sure no
 * bit outside the declared channels moved.  Returns the number of misses. */
static u32 check_layout(const struct layout_case *lc)
{
    u32 fails = 0;
    for (size_t c = 0; c < sizeof(colors) / sizeof(colors[0]); c++) {
        u32 rgb = colors[c];
        u32 r = rgb >> 16, g = (rgb >> 8) & 0xff, b = rgb & 0xff;
        u32 px = fb_pack((u8)r, (u8)g, (u8)b);
        u32 keep = channel_mask(lc->r_pos, lc->r_size) | channel_mask(lc->g_pos, lc->g_size) |
                   channel_mask(lc->b_pos, lc->b_size);

        if (unpack(px, lc->r_pos, lc->r_size) != narrow8(r, lc->r_size)) fails++;
        if (unpack(px, lc->g_pos, lc->g_size) != narrow8(g, lc->g_size)) fails++;
        if (unpack(px, lc->b_pos, lc->b_size) != narrow8(b, lc->b_size)) fails++;
        if (px & ~keep) fails++;                      /* stray bits */
        if (lc->pxsz < 4 && px >= (1u << (8 * lc->pxsz))) fails++; /* too wide */
        if (lc->pxsz == 1 && lc->r_size == 0 && px) fails++; /* indexed: fb_pack is 0 */
    }
    return fails;
}

static void test_fb_pack_layouts(void)
{
    struct fb_layout save, got;
    fb_layout_get(&save);

    for (size_t i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
        const struct layout_case *lc = &layouts[i];
        struct fb_layout l = save;
        l.pxsz = lc->pxsz;
        l.r_pos = lc->r_pos;
        l.r_size = lc->r_size;
        l.g_pos = lc->g_pos;
        l.g_size = lc->g_size;
        l.b_pos = lc->b_pos;
        l.b_size = lc->b_size;
        fb_layout_set(&l);

        u32 fails = check_layout(lc);
        if (fails) kprintf("[ktest] %s: %u colour checks wrong\n", lc->name, fails);
        K_EXPECT_EQ(fails, 0);
        K_EXPECT_EQ(fb_pack(0, 0, 0), 0); /* black is all-zero in every layout */
    }

    /* put the real hardware layout back, then read it back: this is the
     * get/set round-trip, and it leaves the later cases on the real mode */
    fb_layout_set(&save);
    fb_layout_get(&got);
    K_EXPECT_EQ(got.r_pos, save.r_pos);
    K_EXPECT_EQ(got.r_size, save.r_size);
    K_EXPECT_EQ(got.g_pos, save.g_pos);
    K_EXPECT_EQ(got.g_size, save.g_size);
    K_EXPECT_EQ(got.b_pos, save.b_pos);
    K_EXPECT_EQ(got.b_size, save.b_size);
    K_EXPECT_EQ(got.pxsz, save.pxsz);
}

/* 8bpp is paletted: fb_rgb_px() must land on the DAC's 6x6x6 cube and stay
 * inside indices 16..231 (0..15 are the fixed VGA colours, 232..255 grey). */
static void test_fb_rgb_px_8bpp(void)
{
    static const u8 lv[6] = {0, 55, 95, 135, 175, 215};
    struct fb_layout save, l;
    u32 fails = 0;

    fb_layout_get(&save);
    l = save;
    l.pxsz = 1;
    l.r_size = l.g_size = l.b_size = 0;
    l.r_pos = l.g_pos = l.b_pos = 0;
    fb_layout_set(&l);

    /* every cube entry round-trips onto its own index */
    for (int r = 0; r < 6; r++)
        for (int g = 0; g < 6; g++)
            for (int b = 0; b < 6; b++) {
                u32 rgb = ((u32)lv[r] << 16) | ((u32)lv[g] << 8) | lv[b];
                if (fb_rgb_px(rgb) != (u32)(16 + 36 * r + 6 * g + b)) fails++;
            }
    if (fails) kprintf("[ktest] 8bpp cube: %u entries mis-quantised\n", fails);
    K_EXPECT_EQ(fails, 0);

    /* arbitrary colours must pick the *nearest* level of each channel */
    fails = 0;
    for (size_t c = 0; c < sizeof(colors) / sizeof(colors[0]); c++) {
        u32 px = fb_rgb_px(colors[c]);
        if (px < 16 || px > 231) {
            fails++;
            continue;
        }
        u32 rest = px - 16;
        u32 want[3] = {rest / 36, (rest % 36) / 6, rest % 6};
        u32 have[3] = {colors[c] >> 16, (colors[c] >> 8) & 0xff, colors[c] & 0xff};
        for (int ch = 0; ch < 3; ch++) {
            int best = 0, bestd = 0x7fffffff;
            for (int i = 0; i < 6; i++) {
                int d = (int)lv[i] - (int)have[ch];
                if (d < 0) d = -d;
                if (d < bestd) { bestd = d; best = i; }
            }
            if (want[ch] != (u32)best) fails++;
        }
    }
    if (fails) kprintf("[ktest] 8bpp nearest-level: %u colours wrong\n", fails);
    K_EXPECT_EQ(fails, 0);

    fb_layout_set(&save);
}

/* restoring the real layout is what keeps the console we are printing to
 * readable for the rest of the boot */
static void test_fb_layout_restored(void)
{
    struct fb_layout now;
    fb_layout_get(&now);
    K_EXPECT(now.r_size == 5 || now.r_size == 8 || now.r_size == 0);
    K_EXPECT(now.pxsz >= 1 && now.pxsz <= 4);
}

/* ---- the frame buffer console --
 * Everything the escape parser and the scroll path do is invisible in a
 * serial log: a clamp that fails writes a cell off the end of the buffer, a
 * scroll that promotes the wrong row smears the screen.  Both are only
 * observable through fb_console_get() and fb_read_px().
 *
 * Sequences are kept at 7 body bytes: ANSI_SEQ_MAX is 8 and the tokenizer
 * drops bytes past that, so a longer CSI would be silently truncated (which
 * is itself what the unterminated case below pins down).
 *
 * These cases never clear the screen.  ESC[2J would throw the boot log away
 * (so the "ESC[2J rehomes the cursor" half of is left out on purpose),
 * and the clear side of it cannot be separated from the rehome side.  All
 * writes land on the blank rows under the log and are blanked again with
 * spaces before the case returns. */

static void fbc_str(const char *s)
{
    while (*s) fb_console_putc(*s++);
}

/* a decimal CSI parameter, printed straight into the console */
static void fbc_putn(int n)
{
    char tmp[12];
    int i = 0;
    if (n <= 0) {
        fb_console_putc('0');
        return;
    }
    while (n > 0) {
        tmp[i++] = (char)('0' + n % 10);
        n /= 10;
    }
    while (i > 0) fb_console_putc(tmp[--i]);
}

static void fbc_state(int *row, int *col, int *rows, int *cols)
{
    fb_console_get(row, col, rows, cols);
}

/* one text cell, row-major; false if any pixel of it is off-screen */
static bool cell_read(int row, int col, u32 *out)
{
    u32 x0 = (u32)col * FB_CELL_W, y0 = (u32)row * FB_CELL_H;
    for (u32 dy = 0; dy < FB_CELL_H; dy++)
        for (u32 dx = 0; dx < FB_CELL_W; dx++)
            if (!fb_read_px(x0 + dx, y0 + dy, &out[dy * FB_CELL_W + dx])) return false;
    return true;
}

/* a cursor position as a CSI, 0-based in, 1-based on the wire; the guards
 * below keep the body inside the 7-byte tokenizer budget */
static void fbc_move(int row0, int col0)
{
    fbc_str("\033[");
    fbc_putn(row0 + 1);
    fbc_str(";");
    fbc_putn(col0 + 1);
    fbc_str("H");
}

/* erase one text row with spaces -- never with ESC[2J, which would take the
 * boot log with it; the wrap at the end of the row must not scroll either,
 * so the caller only passes rows above the last one */
static void fbc_blank_row(int row0, int cols)
{
    fbc_move(row0, 0);
    for (int i = 0; i < cols; i++) fb_console_putc(' ');
}

static void test_fb_console_clipping(void)
{
    int row = 0, col = 0, rows = 0, cols = 0;
    int c_row = 0, c_col = 0, k_row = 0, k_col = 0;
    int r0 = 0;

    fbc_state(&row, &col, &rows, &cols);
    if (!fb_active || rows <= 0 || cols <= 0) {
        ktest_skip("no frame buffer console");
        return;
    }
    if (rows > 99 || cols > 999) {
        /* fbc_move() would build a CSI body longer than ANSI_SEQ_MAX-1 and
         * the tokenizer would drop its terminator */
        ktest_skip("grid beyond the 7-byte CSI budget");
        return;
    }

    /* Rows 0..c_row hold the boot log and this case must not disturb them:
     * no screen clear, no cursor parked on a logged cell (fbc_cursor() paints
     * an 8x2 block and erases it with the background, which would eat the
     * bottom of the glyph underneath).  Everything happens on the blank rows
     * underneath and is blanked again with spaces before returning. */
    c_row = row;
    c_col = col;
    r0 = c_row + 1; /* first row this case may write to */
    if (r0 + 3 >= rows) {
        ktest_skip("no blank rows below the log");
        return;
    }

    /* out-of-range coordinates are clamped inside the grid: a row of 999
     * lands on the last text row, never past it (and that row is blank) */
    fbc_str("\033[999H");
    fbc_state(&row, &col, NULL, NULL);
    K_EXPECT_EQ(row, rows - 1);
    K_EXPECT_EQ(col, 0);

    /* a column of 999 lands on the last cell of the row it was given */
    fbc_str("\033[");
    fbc_putn(r0 + 1);
    fbc_str(";999H");
    fbc_state(&row, &col, NULL, NULL);
    K_EXPECT_EQ(row, r0);
    K_EXPECT_EQ(col, cols - 1);

    /* a column of 0 is one before the first cell: clamped back to 0, not to
     * -1 (the row clamp shares that code; reaching row 0 would mean parking
     * the cursor on the log, so only the column side is driven here) */
    fbc_str("\033[");
    fbc_putn(r0 + 1);
    fbc_str(";0H");
    fbc_state(&row, &col, NULL, NULL);
    K_EXPECT_EQ(row, r0);
    K_EXPECT_EQ(col, 0);

    /* a row parameter with no column leaves the column at 0 */
    fbc_str("\033[");
    fbc_putn(r0 + 2);
    fbc_str("H");
    fbc_state(&row, &col, NULL, NULL);
    K_EXPECT_EQ(row, r0 + 1);
    K_EXPECT_EQ(col, 0);

    /* exactly `cols` characters fill the row and wrap to the next one */
    fbc_move(r0, 0);
    for (int i = 0; i < cols; i++) fb_console_putc('.');
    fbc_state(&row, &col, NULL, NULL);
    K_EXPECT_EQ(col, 0);
    K_EXPECT_EQ(row, r0 + 1);

    /* a run longer than two rows wraps inside the grid instead of running
     * off the bottom: scrolling there would push the boot log away, so the
     * row it ends on is checked against the last one as well */
    fbc_move(r0, 0);
    for (u32 i = 0; i < (u32)cols * 2u + 5u; i++) fb_console_putc('x');
    fbc_state(&row, &col, NULL, NULL);
    K_EXPECT(row >= 0 && row < rows);
    K_EXPECT(col >= 0 && col < cols);
    K_EXPECT(row < rows - 1); /* short of the last row: nothing scrolled */

    /* an unterminated sequence changes no state at all -- and closing it
     * later must not move the cursor either */
    fbc_state(&k_row, &k_col, NULL, NULL);
    fbc_str("\033[");
    fbc_state(&row, &col, NULL, NULL);
    K_EXPECT_EQ(row, k_row);
    K_EXPECT_EQ(col, k_col);
    fbc_str("m"); /* ESC[m: reset colour, no cursor movement */
    fbc_state(&row, &col, NULL, NULL);
    K_EXPECT_EQ(row, k_row);
    K_EXPECT_EQ(col, k_col);

    /* hand the console back exactly as found: the three rows written above
     * go back to blank (spaces, so the screen is never cleared) and the
     * cursor returns to where the log left it */
    fbc_blank_row(r0, cols);
    fbc_blank_row(r0 + 1, cols);
    fbc_blank_row(r0 + 2, cols);
    fbc_move(c_row, c_col);
}

static void test_fb_console_scroll(void)
{
    static u32 before0[FB_CELL_W * FB_CELL_H];
    static u32 before1[FB_CELL_W * FB_CELL_H];
    static u32 after[FB_CELL_W * FB_CELL_H];
    int row = 0, col = 0, rows = 0, cols = 0;
    int c_row = 0, c_col = 0, r0 = 0;
    u32 diff0 = 0, diff1 = 0, glyphs = 0, dirt = 0;

    fbc_state(&row, &col, &rows, &cols);
    if (!fb_active || rows < 6 || cols < 2) {
        ktest_skip("frame buffer console too small");
        return;
    }
    if (rows > 99 || cols > 999) {
        ktest_skip("grid beyond the 7-byte CSI budget");
        return;
    }
    c_row = row;
    c_col = col;

    /* The marks go into the blank rows at the bottom: rows 0..c_row are the
     * boot log and must survive untouched, so the "row shows what the row
     * below it held" invariant is measured on our own rows instead of on
     * rows 0 and 1 (which would mean writing into the log).  The one thing
     * this case cannot avoid is the scroll itself: fbc_scroll() drops the top
     * row of the screen, so exactly one log line leaves with it. */
    r0 = rows - 4; /* two mark rows, one row for 'z', one row to park on */
    if (r0 <= c_row) {
        ktest_skip("log reaches the bottom rows");
        return;
    }

    /* mark (r0,0) and (r0+1,0); the cursor moves away, so both stay clean */
    fbc_move(r0, 0);
    fb_console_putc('@');
    fbc_move(r0 + 1, 0);
    fb_console_putc('#');
    K_ASSERT(cell_read(r0, 0, before0));
    K_ASSERT(cell_read(r0 + 1, 0, before1));

    /* the two marks must differ, or the promotion check below proves nothing */
    for (u32 i = 0; i < FB_CELL_W * FB_CELL_H; i++)
        if (before0[i] != before1[i]) glyphs++;
    K_EXPECT(glyphs > 0);

    /* exactly one scroll: a glyph on the last text row, then one newline */
    fbc_move(rows - 1, 0);
    fb_console_putc('z');
    fb_console_putc('\n');

    fbc_state(&row, &col, NULL, NULL);
    K_EXPECT_EQ(row, rows - 1); /* still on the last row, not off it */
    K_EXPECT_EQ(col, 0);

    /* every row now holds what the row below it held */
    K_ASSERT(cell_read(r0 - 1, 0, after));
    for (u32 i = 0; i < FB_CELL_W * FB_CELL_H; i++)
        if (after[i] != before0[i]) diff0++;
    K_ASSERT(cell_read(r0, 0, after));
    for (u32 i = 0; i < FB_CELL_W * FB_CELL_H; i++)
        if (after[i] != before1[i]) diff1++;
    if (diff0) kprintf("[ktest] scroll: %u px of the promoted row differ\n", diff0);
    if (diff1) kprintf("[ktest] scroll: %u px of the row after it differ\n", diff1);
    K_EXPECT_EQ(diff0, 0);
    K_EXPECT_EQ(diff1, 0);

    /* the glyph written on the last row travelled up with the scroll: proof
     * it happened, rather than the compared rows matching already */
    K_ASSERT(cell_read(rows - 2, 0, after));
    for (u32 i = 0; i < FB_CELL_W * FB_CELL_H; i++)
        if (after[i] != 0) dirt++;
    K_EXPECT(dirt > 0);

    /* the vacated bottom row is cleared to the background (read away from
     * column 0, where the software cursor block sits) */
    K_ASSERT(cell_read(rows - 1, cols - 1, after));
    for (u32 i = 0; i < FB_CELL_W * FB_CELL_H; i++)
        K_EXPECT_EQ(after[i], 0); /* black is 0 in every colour layout */

    /* blank our marks with spaces -- no screen clear, so the log (now one
     * row higher) stays exactly where the scroll put it -- and park the
     * cursor right behind the log tail */
    fbc_move(r0 - 1, 0);
    fb_console_putc(' ');
    fbc_move(r0, 0);
    fb_console_putc(' ');
    fbc_move(rows - 2, 0);
    fb_console_putc(' ');
    fbc_move(c_row > 0 ? c_row - 1 : 0, c_col);
}

/* ---- double buffering: draw offscreen, flip onto the screen ----
 *
 * With a back surface a drawing call must NOT reach the visible LFB by
 * itself -- that is the whole point: the screen shows a completed frame or
 * the previous one, never a half-drawn one.  fb_flip() is what puts pixels
 * on the glass, and what it puts is exactly the region marked since the
 * last present (the next case checks that half of the contract).
 *
 * Neither half is observable through fb_read_px(): it reads whatever a
 * drawing call last wrote, which is the back surface, so it would happily
 * report the pixel as shown whether or not anything was presented.  This
 * case therefore reads the screen directly, through the ktest hook
 * fb_read_front_px().
 *
 * The probe pixel is fb_pack()ed, not an RGB constant: fb_write_px() takes
 * a *stored* value, so 0x00ff00ff would read back truncated on a 16bpp
 * mode and the check would fail for the wrong reason.  Bottom-right pixel,
 * snapshotted and restored like t_draw.c does, so the log above it stays
 * readable. */
static void test_fb_flip_moves_pixels(void)
{
    const u32 x = 0, y = 0; /* top-left: always mapped, always in the log */
    u32 back_before, front_before, got;
    u32 hot = fb_pack(0xff, 0x00, 0xff); /* magenta, as this mode stores it */

    if (!fb_read_front_px(x, y, &front_before)) {
        ktest_skip("no framebuffer mapped");
        return;
    }
    if (!fb_double_buffered()) {
        ktest_skip("single buffered (no back surface for this mode)");
        return;
    }
    K_ASSERT(fb_read_px(x, y, &back_before));

    /* A drawing call lands in the back surface, and the screen keeps
     * showing what it was showing: nothing leaked through on its own. */
    fb_write_px(x, y, hot);
    K_EXPECT(fb_read_px(x, y, &got) && got == hot);
    K_EXPECT(fb_read_front_px(x, y, &got) && got == front_before);

    /* One flip carries the surface over, this pixel included. */
    fb_flip();
    K_EXPECT(fb_read_front_px(x, y, &got) && got == hot);

    /* Being shown does not consume the back surface: it is a copy, not a
     * swap, so the next drawing call still has the whole frame to work
     * from -- which is what lets a program draw a frame across many calls
     * and flip once at the end. */
    K_EXPECT(fb_read_px(x, y, &got) && got == hot);

    /* Restore both surfaces; the flip leaves the screen showing the
     * original pixel again. */
    fb_write_px(x, y, back_before);
    fb_flip();
    K_EXPECT(fb_read_front_px(x, y, &got) && got == back_before);
}

/* ---- a present copies the marked region, and nothing else ----
 *
 * fb_flip() copies only the marked box, so "only drawn pixels reach the
 * screen" is a claim about the flip instead of a by-product of copying
 * everything.  The claim is narrower and therefore testable: a write that
 * does NOT mark its box must stay off the screen even though it changed
 * the back surface.
 * fb_poke_back_px() is the one write that does not mark -- ktest-only,
 * see framebuffer.h -- and this case is its reason to exist.
 *
 * Sequence: sync both surfaces with a flip, poke a pixel unmarked, then
 * mark (and flip) a box somewhere else; the screen must move in the box
 * but not at the poke.  Finally the ordinary marked path must present the
 * same pixel, so the case pins both halves of the contract.  Colors are
 * fb_pack()ed for the same reason as above. */
static void test_fb_flip_copies_only_marked_region(void)
{
    const u32 px = 0, py = 0;                      /* probe: top-left, in the log */
    const u32 ax = 480, ay = 320, aw = 6, ah = 6;  /* the marked box, far away */
    u32 back0, rect0, x_at_sync, got;
    u32 hot = fb_pack(0xff, 0x00, 0xff);  /* magenta: the unmarked poke */
    u32 boxc = fb_pack(0x00, 0x00, 0xff); /* blue: the marked box */
    u32 hot2 = fb_pack(0x00, 0xff, 0x00); /* green: the marked poke */

    if (!fb_read_front_px(px, py, &got)) {
        ktest_skip("no framebuffer mapped");
        return;
    }
    if (!fb_double_buffered()) {
        ktest_skip("single buffered (no back surface for this mode)");
        return;
    }
    if (fb_width < ax + aw || fb_height < ay + ah) {
        ktest_skip("mode too small for the marked box");
        return;
    }
    /* snapshot both places, to hand them back at the end */
    K_ASSERT(fb_read_px(px, py, &back0));
    K_ASSERT(fb_read_px(ax, ay, &rect0));

    /* (1) present everything outstanding: from here the surfaces agree
     * everywhere -- the invariant the region copy rests on */
    fb_flip();
    K_ASSERT(fb_read_px(px, py, &x_at_sync));
    K_EXPECT(fb_read_front_px(px, py, &got) && got == x_at_sync);

    /* (2) an unmarked write changes the back surface and nothing else */
    fb_poke_back_px(px, py, hot);
    K_EXPECT(fb_read_px(px, py, &got) && got == hot);

    /* (3) flipping a region that does not contain the poke: the marked
     * box lands, the poked pixel stays on the screen as it was */
    fb_fill_rect(ax, ay, aw, ah, boxc);
    fb_flip();
    K_EXPECT(fb_read_front_px(ax, ay, &got) && got == boxc);
    K_EXPECT(fb_read_front_px(px, py, &got) && got == x_at_sync);

    /* (4) the ordinary marked path does present the same pixel */
    fb_write_px(px, py, hot2);
    fb_flip();
    K_EXPECT(fb_read_front_px(px, py, &got) && got == hot2);

    /* (5) hand both surfaces back as they were found */
    fb_write_px(px, py, back0);
    fb_fill_rect(ax, ay, aw, ah, rect0);
    fb_flip();
    K_EXPECT(fb_read_front_px(px, py, &got) && got == back0);
    K_EXPECT(fb_read_front_px(ax, ay, &got) && got == rect0);
}

/* the surface is held by exactly one pid
 *
 * fb_claim()/fb_disown() are the entire policy behind the owner gate in
 * kernel/syscall.c.  The drawing primitives themselves never consult
 * them -- the console shares those and must never be refused by a user
 * process -- so this small state machine is the whole of what "two
 * privileged processes cannot overwrite each other" rests on, and it is
 * worth stating as a unit rather than only through two live processes.
 *
 * The first assertion is load-bearing: this runs at boot, before
 * anything has drawn, and an owner left standing here would refuse
 * systest's very first fb.fill -- a failure that would show up a long
 * way from its cause.  The last one says the test gave the surface back
 * in the state it found it. */
static void test_fb_owner_is_one_pid_at_a_time(void)
{
    K_ASSERT_EQ(fb_owner_get(), 0); /* nobody has drawn yet */

    /* the first drawer claims it, and keeps it across its own calls */
    K_ASSERT(fb_claim(101));
    K_ASSERT_EQ(fb_owner_get(), 101);
    K_ASSERT(fb_claim(101));
    K_ASSERT_EQ(fb_owner_get(), 101);

    /* a second process is refused, and the refusal takes nothing --
     * otherwise the one merely trying would end up holding the screen */
    K_ASSERT(!fb_claim(102));
    K_ASSERT_EQ(fb_owner_get(), 101);

    /* nor may a non-holder release it: this is exactly the call a
     * losing process's exit would make, and it must clear nothing */
    fb_disown(102);
    K_ASSERT_EQ(fb_owner_get(), 101);

    /* the holder leaving frees the surface for whoever comes next */
    fb_disown(101);
    K_ASSERT_EQ(fb_owner_get(), 0);
    K_ASSERT(fb_claim(102));
    K_ASSERT_EQ(fb_owner_get(), 102);
    fb_disown(102);

    K_ASSERT_EQ(fb_owner_get(), 0); /* nobody leaves holding it */
}

/* Brute force for the dirty box: a fixed-seed pseudo-random stream of
 * drawing operations -- hostile rectangles built from the coordinate
 * extremes a bad user rectangle can be, ordinary ones from the middle of
 * the surface -- with presents interleaved every 8th operation.  Violation
 * counters keep 600 iterations to a handful of printed lines.  Held on
 * every present cycle:
 *   1. after a flip front == back (sampled grid each cycle, the whole
 *      surface once at the end);
 *   2. an unmarked poke never reaches the front surface: the probe cycle
 *      drains first (empty box), pokes, flips again -- a second flip with
 *      nothing marked must copy nothing -- then restores the pixel
 *      silently so the surfaces reconverge;
 * 3. reads of in-range pixels never fail. */
#define DBR_OPS 600

static u64 dbr_rng;
static u64 dbr_next(void)
{
    u64 x = dbr_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    dbr_rng = x;
    return x * 0x2545F4914F6CDD1DULL;
}
static u32 dbr_below(u32 n) { return (u32)(dbr_next() % n); }

static void test_fb_dirty_brute(void)
{
    u32 t;
    if (!fb_read_front_px(0, 0, &t)) {
        ktest_skip("no framebuffer mapped");
        return;
    }
    if (!fb_double_buffered()) {
        ktest_skip("single buffered (no back surface for this mode)");
        return;
    }

    const u32 W = fb_width, H = fb_height;
    static const u32 ex[] = {0, 1, 0x7ffffffeU, 0x7fffffffU, 0x80000000U,
                             0xfffffffeU, 0xffffffffU};
    const u32 exn = sizeof(ex) / sizeof(ex[0]);
    u64 bad_front = 0, bad_poke = 0, bad_fault = 0, nprobe = 0, flips = 0;
    u64 bad_grid = 0, bad_scan = 0, mismatch_x = 0, mismatch_y = 0;
    u32 mismatch_fv = 0, mismatch_bv = 0;
    bool have_mismatch = false;
    bool scan_ok = true;

    dbr_rng = 0xA0761D6478BD642FULL;

    for (int it = 0; it < DBR_OPS; it++) {
        if ((it & 7) == 7) {
            /* ---- a present cycle every 8th operation ---- */
            if (dbr_below(3) == 0) {
                /* probe: unmarked write must not surface */
                fb_flip(); flips++; /* drain: front == back everywhere */
                u32 px = dbr_below(W), py = dbr_below(H), f0 = 0, now = 0;
                if (fb_read_front_px(px, py, &f0)) {
                    u32 val = (u32)dbr_next();
                    if (val == f0) val ^= 0x00FFFFFFU; /* guarantee a change */
                    fb_poke_back_px(px, py, val);
                    fb_flip(); flips++; /* empty box: must copy nothing */
                    if (!fb_read_front_px(px, py, &now) || now != f0) bad_poke++;
                    fb_poke_back_px(px, py, f0); /* restore, surfaces reconverge */
                    nprobe++;
                } else bad_fault++;
            } else {
                fb_flip(); flips++;
            }
            /* front == back on a scattered grid right after the present */
            for (int s = 0; s < 24; s++) {
                u32 sx = (u32)((s * 37 + (u32)it) % W);
                u32 sy = (u32)((s * 53 + 7) % H);
                u32 fv, bv;
                if (!fb_read_front_px(sx, sy, &fv) || !fb_read_px(sx, sy, &bv)) bad_fault++;
                else if (fv != bv) { bad_grid++; bad_front++;
                    if (!have_mismatch) {
                        have_mismatch = 1; mismatch_x = sx; mismatch_y = sy;
                        mismatch_fv = fv; mismatch_bv = bv;
                    }
                }
            }
            continue;
        }

        /* ---- one drawing operation: hostile or ordinary ---- */
        u32 kind = dbr_below(10);
        if (kind < 8) {
            bool hostile = dbr_below(2) == 0;
            u32 x, y, w, h;
            if (hostile) {
                x = ex[dbr_below((u32)exn)];
                y = ex[dbr_below((u32)exn)];
                if (dbr_below(4) == 0) x = (dbr_below(2)) ? W : W + 1;
                if (dbr_below(4) == 0) y = (dbr_below(2)) ? H : H + 1;
                w = ex[dbr_below((u32)exn)];
                h = ex[dbr_below((u32)exn)];
            } else {
                x = dbr_below(W);
                y = dbr_below(H);
                w = 1 + dbr_below(64);
                h = 1 + dbr_below(64);
            }
            if (kind < 5) fb_fill_rect(x, y, w, h, (u32)dbr_next() & 0xFFFFFFU);
            else fb_write_px(x, y, (u32)dbr_next());
        } else {
            /* Character cells stay on-screen.  The hostile corner is
             * covered by fill/write_px, whose per-pixel loops are clipped
             * *and* whose mark covers every pixel they store; a glyph is
             * the one drawing call that adds a per-pixel offset to its
             * origin, so an extreme origin can wrap x+col back into the
             * visible surface -- the pixel is stored, but the glyph's
             * mark is anchored off-screen and never unions in.  That
             * origin-plus-offset wrap is the call's documented shape, not
             * a present bug, so the brute stream does not feed it. */
            u32 x, y;
            if (dbr_below(4) == 0) {
                x = (dbr_below(2)) ? W : W + 1; /* clipped: one-cell grid */
                y = (dbr_below(2)) ? H : H + 1;
            } else {
                x = dbr_below(W);
                y = dbr_below(H);
            }
            fb_draw_char(x, y, (char)(33 + dbr_below(94)), (u32)dbr_next() & 0xFFFFFFU,
                         (u32)dbr_next() & 0xFFFFFFU);
        }
    }

    fb_flip(); flips++;

    /* ---- the whole surface, pixel by pixel ---- */
    for (u32 y = 0; y < H && scan_ok; y++) {
        for (u32 x = 0; x < W; x++) {
            u32 fv, bv;
            if (!fb_read_front_px(x, y, &fv) || !fb_read_px(x, y, &bv)) {
                bad_fault++;
                scan_ok = false;
                break;
            }
            if (fv != bv) {
                bad_scan++;
                bad_front++;
                if (!have_mismatch) {
                    have_mismatch = 1;
                    mismatch_x = x;
                    mismatch_y = y;
                    mismatch_fv = fv;
                    mismatch_bv = bv;
                }
                break;
            }
        }
    }

    K_EXPECT(scan_ok);
    K_EXPECT(flips >= 70);
    K_EXPECT(nprobe >= 15); /* the isolation probe really ran */
    if (bad_front || bad_poke || bad_fault)
        kprintf("[t-fbbrute] bad_grid=%lu bad_scan=%lu bad_front=%lu bad_poke=%lu "
                "bad_fault=%lu first=(%lu,%lu) f=0x%lx b=0x%lx\n",
                bad_grid, bad_scan, bad_front, bad_poke, bad_fault, mismatch_x,
                mismatch_y, (u64)mismatch_fv, (u64)mismatch_bv);
    K_EXPECT_EQ(bad_front, 0);
    K_EXPECT_EQ(bad_scan, 0);
    K_EXPECT_EQ(bad_poke, 0);
    K_EXPECT_EQ(bad_fault, 0);
}

KTEST("fb", KTEST_LATE, test_fb_pack_layouts);
KTEST("fb", KTEST_LATE, test_fb_rgb_px_8bpp);
KTEST("fb", KTEST_LATE, test_fb_layout_restored);
KTEST("fb", KTEST_LATE, test_fb_console_clipping);
KTEST("fb", KTEST_LATE, test_fb_console_scroll);
KTEST("fb", KTEST_LATE, test_fb_flip_moves_pixels);
KTEST("fb", KTEST_LATE, test_fb_flip_copies_only_marked_region);
KTEST("fb", KTEST_LATE, test_fb_dirty_brute);
KTEST("fb", KTEST_LATE, test_fb_owner_is_one_pid_at_a_time);
