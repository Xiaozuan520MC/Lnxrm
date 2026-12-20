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

/* /dev/fb0's drawing doors: the single-owner gate, the surface mmap range
 * and every FBIO_* request.  Split out of vfs.c so the framebuffer driver
 * owns its own request space; the descriptor half (open/close and the
 * dev_ops table) stays in vfs.c. */
#include <sys/dev.h>
#include <sys/sched.h>
#include <sys/cred.h>
#include <framebuffer.h>
#include <console.h>
#include <mm/mm.h>
#include <uapi/lnxrm_abi.h>

/* The owner gate for requests that touch the surface.  Capability was
 * settled at open; this answers only "is this process the one sitting in
 * front of the screen?".  A refusal never takes the surface. */
static long fb_io_owner(const char *what)
{
    if (fb_claim(current->pid)) return 0;
    kprintf("[fb] denied %s: pid %u holds the surface, pid %u draws\n", what,
            (unsigned)fb_owner_get(), (unsigned)current->pid);
    return LNXRM_EACCES;
}

/* The mmap door: only the surface owner may map it, only the back surface
 * exists to map, and only a whole-page range inside the surface.  The
 * MAP_* / PROT rules (shared only, never executable, O_RDWR) are settled by
 * sys_mmap before this hook runs. */
long fb_dev_mmap(struct dev *d, u64 off, u64 len, u32 flags)
{
    (void)d;
    (void)flags;
    long err = fb_io_owner("fb_mmap");
    if (err) return err;
    u64 bytes = fb_back_bytes();
    if (!bytes) return LNXRM_ENODEV; /* single buffered: nothing to map */
    /* `len` arrives page-aligned (sys_mmap rounds it up before the door), so
     * the bound has to be page-aligned too: a mode whose pitch*height is not
     * a multiple of 4 KiB (most of them) otherwise looks "too big" by the
     * fraction of a page the rounding added, and a perfectly valid mapping of
     * the whole surface would be refused.  The surface itself is allocated in
     * whole frames (fb_back_init ALIGN_UPs), so every byte up to that bound is
     * a real page of it. */
    u64 limit = ALIGN_UP(bytes, PAGE_SIZE);
    if (off + len < off || off + len > limit) return LNXRM_EINVAL;
    return 0;
}

u64 fb_dev_mmap_pa(struct dev *d, u64 off)
{
    (void)d;
    return fb_back_page_pa(off); /* 0 = past the surface: the fault is fatal */
}

long fb_dev_ioctl(struct dev *d, u64 req, u64 arg)
{
    (void)d;
    struct lnxrm_fb_info info;
    struct lnxrm_fb_rect r;
    struct lnxrm_fb_char c;
    struct lnxrm_fb_str s;
    char kbuf[256];
    u64 fl;
    long err;

    switch (req) {
    case LNXRM_FBIO_INFO:
        /* Geometry only: reads and draws nothing, so it needs no owner. */
        info.width = fb_width;
        info.height = fb_height;
        info.bpp = fb_bpp;
        info.pitch = fb_pitch;
        return copy_to_user((void *)arg, &info, sizeof(info)) < 0
                   ? LNXRM_EFAULT : 0;

    case LNXRM_FBIO_CLEAR:
        if ((err = fb_io_owner("fb_clear")) != 0) return err;
        console_out_lock(&fl);
        fb_clear((u32)arg);
        console_out_unlock(fl);
        return 0;

    case LNXRM_FBIO_FILL:
        if ((err = fb_io_owner("fb_fill")) != 0) return err;
        if (!user_ptr_ok(arg, sizeof(r))) return LNXRM_EFAULT;
        if (copy_from_user(&r, (void *)arg, sizeof(r)) < 0) return LNXRM_EFAULT;
        console_out_lock(&fl);
        fb_fill_rect(r.x, r.y, r.w, r.h, r.color);
        console_out_unlock(fl);
        return 0;

    case LNXRM_FBIO_CHAR:
        if ((err = fb_io_owner("fb_char")) != 0) return err;
        if (!user_ptr_ok(arg, sizeof(c))) return LNXRM_EFAULT;
        if (copy_from_user(&c, (void *)arg, sizeof(c)) < 0) return LNXRM_EFAULT;
        console_out_lock(&fl);
        fb_draw_char(c.x, c.y, (char)c.ch, c.fg, c.bg);
        console_out_unlock(fl);
        return 0;

    case LNXRM_FBIO_PUTS:
        if ((err = fb_io_owner("fb_puts")) != 0) return err;
        if (!user_ptr_ok(arg, sizeof(s))) return LNXRM_EFAULT;
        if (copy_from_user(&s, (void *)arg, sizeof(s)) < 0) return LNXRM_EFAULT;
        if (copy_user_str(kbuf, (u64)s.str, sizeof(kbuf)) < 0)
            return LNXRM_EFAULT;
        console_out_lock(&fl);
        fb_puts(s.x, s.y, kbuf, s.fg, s.bg);
        console_out_unlock(fl);
        return 0;

    case LNXRM_FBIO_FLIP:
        if ((err = fb_io_owner("fb_flip")) != 0) return err;
        fb_flip();
        return 0;

    case LNXRM_FBIO_LAYOUT: {
        /* Describes the stored pixel; reads and draws nothing, so like INFO
         * it needs no owner.  This is the whole colour contract: the kernel
         * names the layout once and ring3 does the packing. */
        struct lnxrm_fb_layout l;
        fb_layout_describe(&l);
        return copy_to_user((void *)arg, &l, sizeof(l)) < 0 ? LNXRM_EFAULT : 0;
    }

    case LNXRM_FBIO_PRESENT:
        /* The mapped-surface present: the caller already wrote the pixels,
         * so the box it names is the only dirty information there is. */
        if ((err = fb_io_owner("fb_present")) != 0) return err;
        if (!user_ptr_ok(arg, sizeof(r))) return LNXRM_EFAULT;
        if (copy_from_user(&r, (void *)arg, sizeof(r)) < 0) return LNXRM_EFAULT;
        if (!r.w || !r.h || r.x >= fb_width || r.y >= fb_height ||
            r.w > fb_width - r.x || r.h > fb_height - r.y)
            return LNXRM_EINVAL;
        fb_mark_dirty_rect(r.x, r.y, r.w, r.h);
        fb_flip();
        return 0;

    default:
        /* A request this device does not implement: the same answer a
         * descriptor with no request door gives. */
        return LNXRM_ENOTTY;
    }
}
