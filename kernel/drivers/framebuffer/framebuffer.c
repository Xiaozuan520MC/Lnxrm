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

#include <framebuffer.h>
#include <uapi/lnxrm_abi.h>
#include <console.h>
#include <boot.h>
#include <mm/mm.h>
#include <cpu.h>
#include <sys/spinlock.h>
#include <io.h>
#include <font8x16.h>

extern struct boot_info bootinfo;

volatile u8 *fb_ptr;   /* what every fb_* routine draws into */
volatile u8 *fb_front; /* the visible LFB */
static volatile u8 *fb_back;  /* the offscreen draw surface; NULL = single buffered */

void fb_put_pixel(u32 x, u32 y, u32 color);

u32 fb_pitch;
u32 fb_bpp = 8;
u32 fb_pxsz = 1; /* bytes per stored pixel */

static u32 fb_r_pos, fb_r_size;
static u32 fb_g_pos, fb_g_size;
static u32 fb_b_pos, fb_b_size;

static const u8 palette16[16][3] = {
    {0x00, 0x00, 0x00}, /*  0 black       */
    {0x00, 0x00, 0xAA}, /*  1 blue        */
    {0x00, 0xAA, 0x00}, /*  2 green       */
    {0x00, 0xAA, 0xAA}, /*  3 cyan        */
    {0xAA, 0x00, 0x00}, /*  4 red         */
    {0xAA, 0x00, 0xAA}, /*  5 magenta     */
    {0xAA, 0x55, 0x00}, /*  6 brown       */
    {0xAA, 0xAA, 0xAA}, /*  7 light grey  */
    {0x55, 0x55, 0x55}, /*  8 dark grey   */
    {0x55, 0x55, 0xFF}, /*  9 light blue  */
    {0x55, 0xFF, 0x55}, /* 10 light green */
    {0x55, 0xFF, 0xFF}, /* 11 light cyan  */
    {0xFF, 0x55, 0x55}, /* 12 light red   */
    {0xFF, 0x55, 0xFF}, /* 13 light magenta*/
    {0xFF, 0xFF, 0x55}, /* 14 yellow      */
    {0xFF, 0xFF, 0xFF}, /* 15 white       */
};

u32 fb_pack(u8 r, u8 g, u8 b)
{
    u32 px = 0;
    if (fb_r_size) px |= ((u32)(r >> (8 - fb_r_size)) & ((1u << fb_r_size) - 1)) << fb_r_pos;
    if (fb_g_size) px |= ((u32)(g >> (8 - fb_g_size)) & ((1u << fb_g_size) - 1)) << fb_g_pos;
    if (fb_b_size) px |= ((u32)(b >> (8 - fb_b_size)) & ((1u << fb_b_size) - 1)) << fb_b_pos;
    return px;
}

static u32 fb_cube_level(u8 v)
{
    static const u8 lv[6] = {0, 55, 95, 135, 175, 215};
    u32 best = 0;
    int bestd = 0x7fffffff;
    for (u32 i = 0; i < 6; i++) {
        int d = (int)lv[i] - (int)v;
        if (d < 0) d = -d;
        if (d < bestd) {
            bestd = d;
            best = i;
        }
    }
    return best;
}

u32 fb_rgb_px(u32 rgb)
{
    u8 r = (u8)(rgb >> 16), g = (u8)(rgb >> 8), b = (u8)rgb;
    if (fb_pxsz == 1)
        return 16 + 36 * fb_cube_level(r) + 6 * fb_cube_level(g) + fb_cube_level(b);
    return fb_pack(r, g, b);
}

static void fb_setup_palette(void)
{
    if (fb_pxsz != 1) return; /* colour modes never touch the DAC */

    outb(0x3C8, 0);
    for (int i = 0; i < 16; i++) {
        outb(0x3C9, palette16[i][0] >> 2);
        outb(0x3C9, palette16[i][1] >> 2);
        outb(0x3C9, palette16[i][2] >> 2);
    }
    outb(0x3C8, 16);
    for (int r = 0; r < 6; r++)
        for (int g = 0; g < 6; g++)
            for (int b = 0; b < 6; b++) {
                outb(0x3C9, (r ? (r * 40 + 55) : 0) >> 2);
                outb(0x3C9, (g ? (g * 40 + 55) : 0) >> 2);
                outb(0x3C9, (b ? (b * 40 + 55) : 0) >> 2);
            }
    outb(0x3C8, 232);
    for (int i = 0; i < 24; i++) {
        u8 v = (u8)(8 + i * 10);
        outb(0x3C9, v >> 2);
        outb(0x3C9, v >> 2);
        outb(0x3C9, v >> 2);
    }
}


#define DISPI_INDEX 0x1CE
#define DISPI_DATA  0x1CF

u32 fb_width = 640;
u32 fb_height = 480;

static u16 dispi_read(u16 idx)
{
    outw(DISPI_INDEX, idx);
    return inw(DISPI_DATA);
}

static void dispi_write(u16 idx, u16 val)
{
    outw(DISPI_INDEX, idx);
    outw(DISPI_DATA, val);
}

static u32 vbe_sync_mode(void)
{
    u16 id = dispi_read(0); /* Bochs=0xB0C5, VirtualBox=0xB0C8 */
    if (id != 0xB0C5 && id != 0xB0C8) return 0;

    u16 w = dispi_read(1);
    u16 h = dispi_read(2);
    u16 bpp = dispi_read(3);
    u16 en = dispi_read(4);   /* ENABLE (register 5 is the 64 KiB bank window) */
    u16 virt = dispi_read(6); /* VIRT_WIDTH in pixels */

    if (en & 0x03 && w == fb_width && h == fb_height && bpp == fb_bpp)
        return (u32)(virt ? virt : w) * (u32)bpp / 8;

    dispi_write(4, 0);         /* disable VBE */
    dispi_write(1, fb_width);  /* X resolution */
    dispi_write(2, fb_height); /* Y resolution */
    dispi_write(3, (u16)fb_bpp);
    dispi_write(4, 0x03);      /* enable VBE (bit 0) + LFB (bit 1) */
    virt = dispi_read(6);
    return (u32)(virt ? virt : fb_width) * (u32)fb_bpp / 8;
}



void fb_copy_fwd(volatile void *dst, const volatile void *src, size_t n)
{
    volatile u8 *d = dst;
    const volatile u8 *s = src;

    if (((uptr)d & 7) == ((uptr)s & 7)) {
        while (n && ((uptr)d & 7)) {
            *d++ = *s++;
            n--;
        }
        volatile u64 *d64 = (volatile u64 *)(void *)d;
        const volatile u64 *s64 = (const volatile u64 *)(const void *)s;
        while (n >= 8) {
            *d64++ = *s64++;
            n -= 8;
        }
        d = (volatile u8 *)(void *)d64;
        s = (const volatile u8 *)(const void *)s64;
    }
    while (n--)
            *d++ = *s++;
}

/* ---- double buffering */
#define FB_PRESENT_TICKS  2    /* HZ=100 -> a dirty box shows within 20 ms */
#define FB_PRESENT_CHARS 1024  /* unlocked-output backstop, see above */

static volatile u8 fb_dirty;    /* a present is owed: the box below is live */
static u64 fb_last_present;     /* jiffies of the last present */
static u32 fb_chars_since;      /* chars printed since it (pre-timer clock) */

static u32 fb_dx0, fb_dy0, fb_dx1, fb_dy1;
static spinlock_t fb_box_lock = SPINLOCK_INIT;

void fb_mark_dirty(u32 x, u32 y, u32 w, u32 h)
{
    if (!fb_back) return;
    u64 x0 = x, y0 = y, x1 = (u64)x + w, y1 = (u64)y + h;
    if (x1 > fb_width) x1 = fb_width;
    if (y1 > fb_height) y1 = fb_height;
    if (x0 >= x1 || y0 >= y1) return;
    u64 fl;
    spin_lock_irqsave(&fb_box_lock, &fl);
    if (!fb_dirty) {
        fb_dx0 = (u32)x0;
        fb_dy0 = (u32)y0;
        fb_dx1 = (u32)x1;
        fb_dy1 = (u32)y1;
        fb_dirty = 1;
    } else {
        if (x0 < fb_dx0) fb_dx0 = (u32)x0;
        if (y0 < fb_dy0) fb_dy0 = (u32)y0;
        if (x1 > fb_dx1) fb_dx1 = (u32)x1;
        if (y1 > fb_dy1) fb_dy1 = (u32)y1;
    }
    spin_unlock_irqrestore(&fb_box_lock, fl);
}

static void fb_present_held(void)
{
    if (!fb_back || !fb_front) return;
    u32 x0, y0, x1, y1;
    u64 fl;
    spin_lock_irqsave(&fb_box_lock, &fl);
    if (!fb_dirty) {
        spin_unlock_irqrestore(&fb_box_lock, fl);
        return;
    }
    x0 = fb_dx0;
    y0 = fb_dy0;
    x1 = fb_dx1;
    y1 = fb_dy1;
    fb_dx0 = fb_dy0 = fb_dx1 = fb_dy1 = 0; /* empty: consumed */
    fb_dirty = 0;
    spin_unlock_irqrestore(&fb_box_lock, fl);

    size_t row_bytes = (size_t)(x1 - x0) * fb_pxsz;
    for (u32 y = y0; y < y1; y++)
        fb_copy_fwd((volatile void *)(fb_front + (u64)y * fb_pitch + (u64)x0 * fb_pxsz),
                    (const volatile void *)(fb_back + (u64)y * fb_pitch + (u64)x0 * fb_pxsz),
                    row_bytes);
    __asm__ volatile("mfence" ::: "memory");
    fb_chars_since = 0;
    fb_last_present = jiffies;
}

void fb_flip(void)
{
    if (!fb_back || !fb_front) return;
    u64 fl;
    console_out_lock(&fl);
    fb_present_held();
    console_out_unlock(fl);
}

void fb_flip_unlocked(void)
{
    if (!fb_back || !fb_front) return;
    fb_present_held();
}

int fb_double_buffered(void) { return fb_back != NULL; }

/* ---- the mmap door on /dev/fb0 */
static u64 fb_back_pa_tab[FB_DB_MAX_BYTES / 4096];
static u32 fb_back_npages;

u64 fb_back_bytes(void) { return fb_back ? (u64)fb_pitch * fb_height : 0; }

u64 fb_back_page_pa(u64 off)
{
    u64 bytes = fb_back_bytes();
    if (!bytes || off >= bytes) return 0;
    u32 i = (u32)(off / PAGE_SIZE);
    if (i >= fb_back_npages) return 0;
    return fb_back_pa_tab[i];
}

void fb_mark_dirty_rect(u32 x, u32 y, u32 w, u32 h) { fb_mark_dirty(x, y, w, h); }

void fb_layout_describe(struct lnxrm_fb_layout *out)
{
    memset(out, 0, sizeof(*out));
    out->width = fb_width;
    out->height = fb_height;
    out->pitch = fb_pitch;
    out->bpp = fb_bpp;
    out->pxsz = fb_pxsz;
    out->r_pos = fb_r_pos;
    out->r_size = fb_r_size;
    out->g_pos = fb_g_pos;
    out->g_size = fb_g_size;
    out->b_pos = fb_b_pos;
    out->b_size = fb_b_size;
    out->kind = fb_pxsz == 1 ? LNXRM_FB_KIND_INDEXED : LNXRM_FB_KIND_TRUECOLOR;
    out->flags = fb_back ? LNXRM_FB_LAYOUT_MAPPABLE : 0;
}

static bool fb_present_wanted(void)
{ return fb_back && fb_dirty && jiffies == 0; }

void fb_console_flush(void)
{
    if (fb_present_wanted()) fb_present_held();
}

void fb_present_due(void)
{
    if (!fb_present_wanted()) return;
    if (++fb_chars_since < FB_PRESENT_CHARS) return;
    fb_present_held();
}

void fb_tick_flush(void)
{
    if (!fb_back || !fb_dirty) return;
    if (jiffies - fb_last_present < FB_PRESENT_TICKS) return;
    u64 fl;
    console_out_lock(&fl);
    fb_present_held();
    console_out_unlock(fl);
}





/* ---- LFB cache type (see mm.h's cache-type note) ---- */

#define MSR_IA32_PAT          0x00000277
#define MSR_IA32_MTRR_CAP     0x000000FE
#define MSR_IA32_MTRR_DEFTYPE 0x000002FF
#define MSR_IA32_MTRR_BASE    0x00000200 /* +2i base (type in bits 2:0), +2i+1 mask */
#define MTRR_PHYSMASK         0x000FFFFFFFFFF000ULL
#define PAT_TYPE_WC 0x01

static const char *const memtype_name[8] = {"UC", "WC", "rsvd", "rsvd", "WT", "WP", "WB", "UC-"};

#define MTRR_MAX_VAR 16

static struct {
    bool valid; /* a snapshot exists; APs adopt it */
    u64 deftype;
    u64 base[MTRR_MAX_VAR];
    u64 mask[MTRR_MAX_VAR];
} s_mtrr_bsp;
static bool s_bsp_seen; /* the first caller -- the BSP -- has been and gone */

static void fb_pat_wc_program(void)
{
    if (!bootinfo.fb.ok || !bootinfo.fb.phys_addr) return;
    u64 pat = rdmsr(MSR_IA32_PAT);
    for (int i = 0; i < 8; i++)
        if (((pat >> (8 * i)) & 0xFF) == PAT_TYPE_WC) return; /* one is enough */
    pat = (pat & ~(0xFFULL << 56)) | ((u64)PAT_TYPE_WC << 56); /* PAT[7] := WC */
    wrmsr(MSR_IA32_PAT, pat);
}

static int fb_mtrr_covering(u64 pa, u64 len, u32 *r_idx)
{
    u64 cap = rdmsr(MSR_IA32_MTRR_CAP);
    for (u32 i = 0; i < (u32)(cap & 0xFF); i++) {
        u64 mask = rdmsr(MSR_IA32_MTRR_BASE + 2 * i + 1) & MTRR_PHYSMASK;
        if (!mask) continue; /* disabled range */
        u64 base = rdmsr(MSR_IA32_MTRR_BASE + 2 * i) & MTRR_PHYSMASK;
        if ((pa & mask) != (base & mask)) continue;
        if (((pa + len - 1) & mask) != (base & mask)) continue;
        *r_idx = i;
        return (int)(rdmsr(MSR_IA32_MTRR_BASE + 2 * i) & 7);
    }
    return -1;
}

static void fb_mtrr_aperture_wc(u64 pa, u64 len)
{
    u64 cap = rdmsr(MSR_IA32_MTRR_CAP);
    u64 def = rdmsr(MSR_IA32_MTRR_DEFTYPE);
    if (!(def & (1ULL << 11))) return; /* variable MTRRs off: PAT alone */
    if (!(cap & (1ULL << 10))) return; /* no WC in MTRR_CAP */
    u32 n = (u32)(cap & 0xFF);
    u32 idx;
    if (fb_mtrr_covering(pa, len, &idx) >= 0) return; /* firmware already types it */
    u32 dflt = (u32)(def & 0xFF);
    if (dflt > 7 || (dflt != 0 && dflt != 5)) return; /* PAT WC gets through */

    u64 size = 1;
    while (size < len) size <<= 1;
    while (size <= FB_MAX_BYTES && (pa & (size - 1))) size <<= 1;
    if (size < len || size > FB_MAX_BYTES || (pa & (size - 1))) {
        kprintf("[fb] aperture %llx+%lu not pow2-aligned within %lu MiB - no WC range\n",
                (unsigned long long)pa, (unsigned long)len,
                (unsigned long)(FB_MAX_BYTES >> 20));
        return;
    }

    u32 slot = 0xFFFFFFFF;
    for (u32 i = 0; i < n; i++) {
        u64 m = rdmsr(MSR_IA32_MTRR_BASE + 2 * i + 1);
        u64 b = rdmsr(MSR_IA32_MTRR_BASE + 2 * i);
        if (!(m & MTRR_PHYSMASK)) { /* disabled range: the one to claim */
            if (slot == 0xFFFFFFFF) slot = i;
            continue;
        }
        u64 start = b & MTRR_PHYSMASK;
        u64 rsize = (((~m) & MTRR_PHYSMASK) | 0xFFF) + 1;
        if (pa < start + rsize && start < pa + size) {
            kprintf("[fb] MTRR[%u] %s partially overlaps the aperture block - no WC range\n",
                    i, memtype_name[b & 7]);
            return;
        }
    }
    if (slot == 0xFFFFFFFF) {
        kprintf("[fb] no free MTRR range for the aperture (default %s) - LFB stays on it\n",
                memtype_name[dflt]);
        return;
    }
    wrmsr(MSR_IA32_MTRR_BASE + 2 * slot, (pa & MTRR_PHYSMASK) | PAT_TYPE_WC);
    wrmsr(MSR_IA32_MTRR_BASE + 2 * slot + 1,
          ((~(size - 1)) & MTRR_PHYSMASK) | (1ULL << 11)); /* V: valid */
    kprintf("[fb] MTRR[%u] WC %llx+%lu KiB (default %s, nothing covered the aperture)\n",
            slot, (unsigned long long)pa, (unsigned long)(size >> 10),
            memtype_name[dflt]);
}

void fb_memtype_program(void)
{
    if (!bootinfo.fb.ok || !bootinfo.fb.phys_addr) return;
    u64 cap = rdmsr(MSR_IA32_MTRR_CAP);
    u32 n = (u32)(cap & 0xFF);

    if (s_bsp_seen) { /* AP */
        if (!s_mtrr_bsp.valid) return; /* the BSP reprogrammed nothing */
        fb_pat_wc_program();
        wrmsr(MSR_IA32_MTRR_DEFTYPE, s_mtrr_bsp.deftype & ~(1ULL << 11));
        for (u32 i = 0; i < n; i++)
            wrmsr(MSR_IA32_MTRR_BASE + 2 * i + 1, 0);
        for (u32 i = 0; i < n; i++) {
            wrmsr(MSR_IA32_MTRR_BASE + 2 * i, s_mtrr_bsp.base[i]);
            wrmsr(MSR_IA32_MTRR_BASE + 2 * i + 1, s_mtrr_bsp.mask[i]);
        }
        wrmsr(MSR_IA32_MTRR_DEFTYPE, s_mtrr_bsp.deftype);
        return;
    }
    s_bsp_seen = true;

    if (n > MTRR_MAX_VAR) {
        kprintf("[fb] %u MTRR ranges > %u - LFB stays on the firmware type\n",
                n, (unsigned)MTRR_MAX_VAR);
        return;
    }
    fb_pat_wc_program();
    if (fb_pitch && fb_height) /* geometry is set: this is the fb_init() call */
        fb_mtrr_aperture_wc(bootinfo.fb.phys_addr, (u64)fb_pitch * fb_height);
    s_mtrr_bsp.deftype = rdmsr(MSR_IA32_MTRR_DEFTYPE);
    for (u32 i = 0; i < n; i++) {
        s_mtrr_bsp.base[i] = rdmsr(MSR_IA32_MTRR_BASE + 2 * i);
        s_mtrr_bsp.mask[i] = rdmsr(MSR_IA32_MTRR_BASE + 2 * i + 1);
    }
    s_mtrr_bsp.valid = true;
}

static u64 fb_lfb_pte_flags(u64 pa, u64 len)
{
    fb_memtype_program(); /* WC slot + MTRR sync, before either is read */
    u64 pat = rdmsr(MSR_IA32_PAT);
    int idx = -1;
    for (int i = 0; i < 8; i++)
        if (((pat >> (8 * i)) & 0xFF) == PAT_TYPE_WC) {
            idx = i;
            break;
        }
    if (idx < 0) {
        kprintf("[fb] IA32_PAT=%016llx holds no WC slot\n", (unsigned long long)pat);
        kprintf("[fb] LFB cache: -> UC (IA32_PAT would have to be rewritten)\n");
        return PG_PCD | PG_PWT;
    }

    int type = -1;  /* -1: MTRRs disabled, the PAT slot decides alone */
    bool covered = false;
    u32 range = 0;
    u64 def = rdmsr(MSR_IA32_MTRR_DEFTYPE);
    if (def & (1ULL << 11)) {
        type = fb_mtrr_covering(pa, len, &range);
        covered = (type >= 0);
        if (!covered) type = (int)(def & 0xFF); /* nothing covers: default type */
        if (type > 7) type = 0;                 /* reserved encoding: assume UC */
    }
    int uc = (type >= 0) && type != 1 && type != 4 && type != 6;
    const char *verdict = uc ? "UC (firmware MTRR, scrolling stays slow)"
                             : "WC (write-combining)";
    if (type < 0)
        kprintf("[fb] LFB cache: IA32_PAT[%d]=WC MTRR=disabled -> %s\n", idx, verdict);
    else if (covered)
        kprintf("[fb] LFB cache: IA32_PAT[%d]=WC MTRR[%u] %s @%llx -> %s\n",
                idx, range, memtype_name[type],
                (unsigned long long)(rdmsr(MSR_IA32_MTRR_BASE + 2 * range) & MTRR_PHYSMASK),
                verdict);
    else
        kprintf("[fb] LFB cache: IA32_PAT[%d]=WC MTRR default %s -> %s\n",
                idx, memtype_name[type], verdict);

    u64 flags = 0;
    if (idx & 1) flags |= PG_PWT;
    if (idx & 2) flags |= PG_PCD;
    if (idx & 4) flags |= PG_PAT;
    return flags;
}

static void fb_back_init(void)
{
    u64 size = (u64)fb_pitch * fb_height;
    fb_back_npages = 0; /* not mappable until the whole surface exists */
    if (!size || size > FB_DB_MAX_BYTES) {
        kprintf("[fb] surface %lu B outside the %lu B window - single buffered\n",
                (unsigned long)size, (unsigned long)FB_DB_MAX_BYTES);
        return;
    }
    u64 need = ALIGN_UP(size, PAGE_SIZE);
    for (u64 off = 0; off < need; off += PAGE_SIZE) {
        u64 pa = pmm_alloc();
        if (!pa) {
            kprintf("[fb] back surface wants %lu KiB - RAM too low, single buffered\n",
                    (unsigned long)(need >> 10));
            return;
        }
        vmm_map_kernel_page(FB_DB_VMA + off, pa, PG_P | PG_W);
        fb_back_pa_tab[off / PAGE_SIZE] = pa;
    }
    fb_back = (volatile u8 *)FB_DB_VMA;
    fb_ptr = fb_back;
    fb_back_npages = (u32)(need / PAGE_SIZE); /* mmap may hand these out now */
    kprintf("[fb] double buffered: back %p (%lu KiB, WB RAM) -> LFB on flip\n",
            (void *)fb_back, (unsigned long)(need >> 10));
}

void fb_init(void)
{
    struct fb_info *fb = &bootinfo.fb;
    if (!fb->ok || !fb->phys_addr) return;
    /* Reject obviously invalid mode data (garbage from buggy BIOSes). */
    if (fb->width == 0 || fb->height == 0 || fb->pitch == 0 || fb->width > FB_MAX_DIM ||
        fb->height > FB_MAX_DIM || (u64)fb->pitch * fb->height > FB_MAX_BYTES ||
        (fb->bpp != 8 && fb->bpp != 15 && fb->bpp != 16 && fb->bpp != 24 && fb->bpp != 32)) {
        kprintf("[fb] invalid mode %dx%d %u bpp pitch=%u - skipping fb\n", fb->width, fb->height,
                fb->bpp, fb->pitch);
        return;
    }

    fb_width = fb->width;
    fb_height = fb->height;
    fb_bpp = fb->bpp;
    fb_pxsz = (fb->bpp + 7) / 8;

    fb_r_pos = fb->r_pos;
    fb_r_size = fb->r_size;
    fb_g_pos = fb->g_pos;
    fb_g_size = fb->g_size;
    fb_b_pos = fb->b_pos;
    fb_b_size = fb->b_size;
    if (!fb_r_size && !fb_g_size && !fb_b_size) {
        if (fb_bpp == 15) {
            fb_r_size = fb_g_size = fb_b_size = 5;
            fb_r_pos = 10;
            fb_g_pos = 5;
            fb_b_pos = 0;
        } else if (fb_bpp == 16) {
            fb_r_size = fb_b_size = 5;
            fb_g_size = 6;
            fb_r_pos = 11;
            fb_g_pos = 5;
            fb_b_pos = 0;
        } else if (fb_bpp >= 24) {
            fb_r_size = fb_g_size = fb_b_size = 8;
            fb_r_pos = 16;
            fb_g_pos = 8;
            fb_b_pos = 0;
        }
    }
    if (fb_r_size > 8 || fb_g_size > 8 || fb_b_size > 8 || fb_r_pos > 31 || fb_g_pos > 31 ||
        fb_b_pos > 31) {
        kprintf("[fb] bad channel layout r%u/%u g%u/%u b%u/%u - skipping fb\n", fb_r_pos, fb_r_size,
                fb_g_pos, fb_g_size, fb_b_pos, fb_b_size);
        return;
    }
    if (fb->pitch < fb_width * fb_pxsz) {
        kprintf("[fb] pitch %u too small for %u bpp - skipping fb\n", fb->pitch, fb_bpp);
        return;
    }

    u32 dispi_pitch = vbe_sync_mode();
    if (dispi_pitch && dispi_pitch >= fb_width * fb_pxsz && dispi_pitch != fb->pitch) {
        kprintf("[fb] pitch adjusted to %u by DISPI\n", dispi_pitch);
        fb->pitch = dispi_pitch;
    }
    fb_pitch = fb->pitch;

    u64 pa = fb->phys_addr;
    u64 size = (u64)fb_pitch * fb_height;
    u64 pte = fb_lfb_pte_flags(pa, size);
    for (u64 off = 0; off < size; off += PAGE_SIZE)
        vmm_map_kernel_page(FB_VMA + off, pa + off, pte);

    fb_front = (volatile u8 *)FB_VMA;
    fb_ptr = fb_front;

    kprintf("[fb] mapped at %p (phys=0x%lx), %ux%u %u bpp, pitch=%u\n", (void *)fb_ptr, pa,
            fb_width, fb_height, fb_bpp, fb_pitch);

    fb_setup_palette();

    /* Start drawing offscreen; a no-op that logs why when it cannot. */
    fb_back_init();

    fb_console_init();
}

static inline void fb_store(volatile u8 *dst, u32 px)
{
    if (fb_pxsz == 4)
        *(volatile u32 *)dst = px;
    else if (fb_pxsz == 2)
        *(volatile u16 *)dst = (u16)px;
    else
        for (u32 i = 0; i < fb_pxsz; i++) dst[i] = (u8)(px >> (8 * i));
}

static inline void fb_store_px(u32 x, u32 y, u32 px)
{
    if (x >= fb_width || y >= fb_height || !fb_ptr) return;
    fb_store(fb_ptr + (u64)y * fb_pitch + (u64)x * fb_pxsz, px);
}

void fb_put_pixel(u32 x, u32 y, u32 color)
{
    fb_store_px(x, y, fb_rgb_px(color));
    fb_mark_dirty(x, y, 1, 1); /* no-op when clipped off-screen */
}


void fb_layout_get(struct fb_layout *l)
{
    l->r_pos = fb_r_pos;
    l->r_size = fb_r_size;
    l->g_pos = fb_g_pos;
    l->g_size = fb_g_size;
    l->b_pos = fb_b_pos;
    l->b_size = fb_b_size;
    l->pxsz = fb_pxsz;
}

void fb_layout_set(const struct fb_layout *l)
{
    fb_r_pos = l->r_pos;
    fb_r_size = l->r_size;
    fb_g_pos = l->g_pos;
    fb_g_size = l->g_size;
    fb_b_pos = l->b_pos;
    fb_b_size = l->b_size;
    fb_pxsz = l->pxsz;
}

static bool fb_px_read(volatile u8 *base, u32 x, u32 y, u32 *out)
{
    if (!base || x >= fb_width || y >= fb_height) return false;
    volatile u8 *p = base + (u64)y * fb_pitch + (u64)x * fb_pxsz;
    u32 v = 0;
    if (fb_pxsz == 4)
        v = *(volatile u32 *)p;
    else if (fb_pxsz == 2)
        v = *(volatile u16 *)p;
    else
        for (u32 i = 0; i < fb_pxsz; i++) v |= (u32)p[i] << (8 * i);
    *out = v;
    return true;
}

bool fb_read_px(u32 x, u32 y, u32 *out) { return fb_px_read(fb_ptr, x, y, out); }

bool fb_read_front_px(u32 x, u32 y, u32 *out) { return fb_px_read(fb_front, x, y, out); }

void fb_poke_back_px(u32 x, u32 y, u32 raw)
{
    if (!fb_back || x >= fb_width || y >= fb_height) return;
    fb_store(fb_back + (u64)y * fb_pitch + (u64)x * fb_pxsz, raw);
}

void fb_write_px(u32 x, u32 y, u32 raw)
{
    if (!fb_ptr || x >= fb_width || y >= fb_height) return;
    fb_store(fb_ptr + (u64)y * fb_pitch + (u64)x * fb_pxsz, raw);
    fb_mark_dirty(x, y, 1, 1);
}

void fb_clear(u32 color)
{
    if (!fb_ptr) return;
    u32 px = fb_rgb_px(color);
    if (fb_pxsz == 1)
        memset((void *)fb_ptr, (int)px, (size_t)fb_pitch * fb_height);
    else
        for (u32 y = 0; y < fb_height; y++) {
            volatile u8 *row = fb_ptr + (u64)y * fb_pitch;
            for (u32 x = 0; x < fb_width; x++) fb_store(row + (u64)x * fb_pxsz, px);
        }
    fb_mark_dirty(0, 0, fb_width, fb_height); /* the whole surface changed */
}

void fb_fill_rect(u32 x, u32 y, u32 w, u32 h, u32 color)
{
    if (!fb_ptr) return;
    u32 px = fb_rgb_px(color);
    for (u32 row = y; row < y + h && row < fb_height; row++) {
        volatile u8 *base = fb_ptr + (u64)row * fb_pitch;
        for (u32 col = x; col < x + w && col < fb_width; col++)
            fb_store(base + (u64)col * fb_pxsz, px);
    }
    fb_mark_dirty(x, y, w, h); /* clamped; a fully off-screen rect marks nothing */
}

void fb_draw_char(u32 x, u32 y, char ch, u32 fg, u32 bg)
{
    if (!fb_ptr) return;
    int idx = (u8)ch - 0x20;
    if (idx < 0 || idx > 94) idx = 0; /* blank for unprintable */

    u32 fgpx = fb_rgb_px(fg), bgpx = fb_rgb_px(bg);
    const u8 *glyph = font8x16[idx];
    for (int row = 0; row < 16; row++) {
        u8 bits = glyph[row];
        for (int col = 0; col < 8; col++)
            fb_store_px(x + (u32)col, y + (u32)row, (bits & (0x80 >> col)) ? fgpx : bgpx);
    }
    fb_mark_dirty(x, y, FB_CELL_W, FB_CELL_H);
}

void fb_puts(u32 x, u32 y, const char *s, u32 fg, u32 bg)
{
    while (*s) {
        fb_draw_char(x, y, *s, fg, bg);
        x += FB_CELL_W;
        s++;
    }
}

/* ---- ownership: one surface, one owner */
static u32 fb_owner;

u32 fb_owner_get(void) { return fb_owner; }

bool fb_claim(u32 pid)
{
    u32 seen = fb_owner;
    for (;;) {
        if (seen && seen != pid) return false;
        if (__atomic_compare_exchange_n(&fb_owner, &seen, pid, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return true;
    }
}

void fb_disown(u32 pid)
{
    u32 held = pid; /* expected: clear only if `pid` still holds it */
    (void)__atomic_compare_exchange_n(&fb_owner, &held, 0, false,
                                      __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
