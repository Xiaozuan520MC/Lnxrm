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

/* Drawing primitives must clip: an off-screen rectangle or glyph is allowed
 * to be silly, it is not allowed to write a single byte.  Out-of-range
 * coordinates reach these functions from user space (ioctl LNXRM_FBIO_* on
 * /dev/fb0), so "zero writes" is a promise all four primitives keep.
 *
 * The probes are the four corners: if any stray write happens anywhere it
 * will show up in at least one of them (the rects are anchored at 0 or at
 * the far corner), and everything written on purpose is restored from a
 * raw snapshot so the console underneath stays readable. */
#include <sys/ktest.h>
#include <framebuffer.h>
#include <uapi/lnxrm_abi.h>

struct corners {
    u32 tl, tr, bl, br;
};

static void snap(struct corners *c)
{
    fb_read_px(0, 0, &c->tl);
    fb_read_px(fb_width - 1, 0, &c->tr);
    fb_read_px(0, fb_height - 1, &c->bl);
    fb_read_px(fb_width - 1, fb_height - 1, &c->br);
}

static bool same(const struct corners *a, const struct corners *b)
{
    return a->tl == b->tl && a->tr == b->tr && a->bl == b->bl && a->br == b->br;
}

static void test_fill_rect_clipping(void)
{
    struct corners before, after;
    u32 probe;
    if (!fb_read_px(0, 0, &probe)) {
        ktest_skip("no framebuffer mapped");
        return;
    }
    snap(&before);

    u32 hot = 0xff00ff;
    /* entirely off-screen: right/below the visible area, one pixel past it */
    fb_fill_rect(fb_width, 0, 32, 32, hot);
    fb_fill_rect(0, fb_height, 32, 32, hot);
    fb_fill_rect(fb_width + 7, fb_height + 9, 64, 64, hot);
    fb_fill_rect(fb_width - 1, fb_height + 1, 8, 8, hot); /* col on, row off */
    fb_fill_rect(fb_width + 1, fb_height - 1, 8, 8, hot); /* row on, col off */
    /* x+w / y+h wrap around: the loop bound must not be fooled */
    fb_fill_rect(0xffffffffu, 0, 16, 16, hot);
    fb_fill_rect(0, 0xffffffffu, 16, 16, hot);
    fb_fill_rect(fb_width, fb_height, 0xffffffffu, 0xffffffffu, hot);
    /* degenerate rectangles paint nothing */
    fb_fill_rect(0, 0, 0, 64, hot);
    fb_fill_rect(0, 0, 64, 0, hot);

    snap(&after);
    K_EXPECT(same(&before, &after));

    /* ...but a rect that starts inside and runs off the bottom-right corner
     * must paint exactly the pixels that are on screen. */
    u32 p00, p10, p01, p11, l = 0, t = 0;
    fb_read_px(fb_width - 3, fb_height - 1, &l); /* one pixel left of it */
    fb_read_px(fb_width - 1, fb_height - 3, &t); /* one pixel above it */
    fb_read_px(fb_width - 2, fb_height - 2, &p00);
    fb_read_px(fb_width - 1, fb_height - 2, &p10);
    fb_read_px(fb_width - 2, fb_height - 1, &p01);
    fb_read_px(fb_width - 1, fb_height - 1, &p11);

    fb_fill_rect(fb_width - 2, fb_height - 2, 100, 100, hot);

    u32 painted;
    K_EXPECT(fb_read_px(fb_width - 1, fb_height - 1, &painted));
    K_EXPECT_EQ(painted, fb_rgb_px(hot)); /* the visible corner was written */
    K_EXPECT(fb_read_px(fb_width - 3, fb_height - 1, &probe));
    K_EXPECT_EQ(probe, l); /* one pixel left of the rect: untouched */
    K_EXPECT(fb_read_px(fb_width - 1, fb_height - 3, &probe));
    K_EXPECT_EQ(probe, t); /* one pixel above the rect: untouched */

    /* put the four pixels the rect legally painted back exactly as found */
    fb_write_px(fb_width - 2, fb_height - 2, p00);
    fb_write_px(fb_width - 1, fb_height - 2, p10);
    fb_write_px(fb_width - 2, fb_height - 1, p01);
    fb_write_px(fb_width - 1, fb_height - 1, p11);
    snap(&after);
    K_EXPECT(same(&before, &after));
}

static void test_draw_char_clipping(void)
{
    struct corners before, after;
    u32 probe;
    if (!fb_read_px(0, 0, &probe)) {
        ktest_skip("no framebuffer mapped");
        return;
    }
    snap(&before);

    u32 hot = 0x00ffff;
    fb_draw_char(fb_width, fb_height, 'A', hot, hot);
    fb_draw_char(fb_width + 8, 0, 'A', hot, hot);
    fb_draw_char(0, fb_height, 'A', hot, hot);
    snap(&after);
    K_EXPECT(same(&before, &after));

    /* a glyph straddling the corner: only its on-screen pixel may move */
    u32 corner, left, above;
    fb_read_px(fb_width - 1, fb_height - 1, &corner);
    fb_read_px(fb_width - 2, fb_height - 1, &left);
    fb_read_px(fb_width - 1, fb_height - 2, &above);

    fb_draw_char(fb_width - 1, fb_height - 1, 'M', hot, hot);

    K_EXPECT(fb_read_px(fb_width - 1, fb_height - 1, &probe));
    K_EXPECT_EQ(probe, fb_rgb_px(hot)); /* fg == bg: any write is visible */
    K_EXPECT(fb_read_px(fb_width - 2, fb_height - 1, &probe));
    K_EXPECT_EQ(probe, left);
    K_EXPECT(fb_read_px(fb_width - 1, fb_height - 2, &probe));
    K_EXPECT_EQ(probe, above);

    fb_write_px(fb_width - 1, fb_height - 1, corner);
    snap(&after);
    K_EXPECT(same(&before, &after));
}

/* Packing a 0x00RRGGBB by the descriptor alone -- deliberately a second
 * implementation of what ring3 will do, so the test fails if the descriptor
 * and fb_rgb_px() ever drift apart. */
static u32 pack_by_layout(const struct lnxrm_fb_layout *l, u32 rgb)
{
    u32 r = (rgb >> 16) & 0xff, g = (rgb >> 8) & 0xff, b = rgb & 0xff;
    if (l->kind == LNXRM_FB_KIND_INDEXED) {
        static const u8 lv[6] = {0, 55, 95, 135, 175, 215};
        u32 ri = 0, gi = 0, bi = 0;
        int rd = 1 << 20, gd = 1 << 20, bd = 1 << 20;
        for (u32 i = 0; i < 6; i++) {
            int d = (int)lv[i] - (int)r; if (d < 0) d = -d;
            if (d < rd) { rd = d; ri = i; }
            d = (int)lv[i] - (int)g; if (d < 0) d = -d;
            if (d < gd) { gd = d; gi = i; }
            d = (int)lv[i] - (int)b; if (d < 0) d = -d;
            if (d < bd) { bd = d; bi = i; }
        }
        return 16u + 36u * ri + 6u * gi + bi;
    }
    u32 px = 0;
    if (l->r_size)
        px |= ((r >> (8 - l->r_size)) & ((1u << l->r_size) - 1)) << l->r_pos;
    if (l->g_size)
        px |= ((g >> (8 - l->g_size)) & ((1u << l->g_size) - 1)) << l->g_pos;
    if (l->b_size)
        px |= ((b >> (8 - l->b_size)) & ((1u << l->b_size) - 1)) << l->b_pos;
    return px;
}

/* The mmap door's kernel half.  The descriptor must name the mode the kernel
 * actually draws in, packing by the descriptor must equal fb_rgb_px(), and
 * the page list must cover exactly the back surface -- nothing before it,
 * nothing past it.  Together those three are what let ring3 write pixels it
 * packed itself without the kernel knowing any colour format. */
static void test_fb_layout_and_map(void)
{
    u32 probe;
    if (!fb_read_px(0, 0, &probe)) {
        ktest_skip("no framebuffer mapped");
        return;
    }

    struct lnxrm_fb_layout l;
    struct fb_layout want;
    fb_layout_describe(&l);
    fb_layout_get(&want);

    K_EXPECT_EQ((long)l.width, (long)fb_width);
    K_EXPECT_EQ((long)l.height, (long)fb_height);
    K_EXPECT_EQ((long)l.pitch, (long)fb_pitch);
    K_EXPECT_EQ((long)l.pxsz, (long)want.pxsz);
    K_EXPECT_EQ((long)l.r_pos, (long)want.r_pos);
    K_EXPECT_EQ((long)l.r_size, (long)want.r_size);
    K_EXPECT_EQ((long)l.g_pos, (long)want.g_pos);
    K_EXPECT_EQ((long)l.g_size, (long)want.g_size);
    K_EXPECT_EQ((long)l.b_pos, (long)want.b_pos);
    K_EXPECT_EQ((long)l.b_size, (long)want.b_size);
    K_EXPECT_EQ((long)l.kind, want.pxsz == 1 ? LNXRM_FB_KIND_INDEXED
                                             : LNXRM_FB_KIND_TRUECOLOR);
    K_EXPECT_EQ((long)(l.flags & LNXRM_FB_LAYOUT_MAPPABLE),
                (long)fb_double_buffered());

    /* Every corner of the colour cube, plus greys, through both packers. */
    static const u32 samples[] = {
        0x000000, 0xffffff, 0xff0000, 0x00ff00, 0x0000ff,
        0x123456, 0x808080, 0x00ffff, 0xff00ff, 0xffff00, 0x010203,
    };
    for (u32 i = 0; i < sizeof(samples) / sizeof(samples[0]); i++)
        K_EXPECT_EQ((long)pack_by_layout(&l, samples[i]),
                    (long)fb_rgb_px(samples[i]));

    u64 bytes = fb_back_bytes();
    if (!fb_double_buffered()) {
        K_EXPECT_EQ((long)bytes, 0);
        K_EXPECT_EQ((long)fb_back_page_pa(0), 0);
        return;
    }
    K_EXPECT_EQ((long)bytes, (long)((u64)l.pitch * l.height));
    u64 p0 = fb_back_page_pa(0);
    K_EXPECT(p0 != 0);
    K_EXPECT_EQ((long)(p0 & 0xfff), 0);      /* a frame, not an offset */
    K_EXPECT(fb_back_page_pa(bytes - 1) != 0); /* last byte is inside */
    K_EXPECT_EQ((long)fb_back_page_pa(bytes), 0); /* one past the end is not */
    if (bytes > 4096) K_EXPECT(fb_back_page_pa(4096) != p0);
}

KTEST("draw", KTEST_LATE, test_fill_rect_clipping);
KTEST("draw", KTEST_LATE, test_draw_char_clipping);
KTEST("draw", KTEST_LATE, test_fb_layout_and_map);
