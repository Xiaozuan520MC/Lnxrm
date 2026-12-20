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

#include "ulib.h"
#include <uapi/lnxrm_tls.h>

size_t xstrlen(const char *s)
{
    size_t n = 0;
    while (*s++) n++;
    return n;
}

void xputs(const char *s)
{ kwrite(1, s, xstrlen(s)); }

/* The compiler's general-dynamic TLS entry point.  The loader lays every
 * module out statically (see uapi/lnxrm_tls.h) and puts the module table in
 * the TCB at the thread pointer; there is no DTV because this kernel has
 * neither dlopen nor threads. */
void *__tls_get_addr(struct lnxrm_tls_index *ti);

void *__tls_get_addr(struct lnxrm_tls_index *ti)
{
    u64 tp;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(tp));
    const struct lnxrm_tcb *tcb = (const struct lnxrm_tcb *)tp;
    if (!ti || ti->ti_module == 0 || ti->ti_module >= tcb->nmod ||
        ti->ti_module >= LNXRM_TLS_MAX_MODULES)
        return 0;
    return (void *)(tp + (u64)tcb->module_base[ti->ti_module] +
                    ti->ti_offset);
}

/* ld.so fills this before the program's first instruction; until then the
 * wrappers below fail cleanly instead of jumping through a null pointer. */
struct lnxrm_dl_api __lnxrm_dl_api;

void *dlopen(const char *path, int flags)
{
    if (!__lnxrm_dl_api.open) return 0;
    return __lnxrm_dl_api.open(path, flags);
}

void *dlsym(void *handle, const char *name)
{
    if (!__lnxrm_dl_api.sym) return 0;
    return __lnxrm_dl_api.sym(handle, name);
}

int dlclose(void *handle)
{
    if (!__lnxrm_dl_api.close) return -1;
    return __lnxrm_dl_api.close(handle);
}

const char *dlerror(void)
{
    if (!__lnxrm_dl_api.error) return "dlopen unavailable";
    return __lnxrm_dl_api.error();
}

/* ---- .km metadata scan -------------------------------------------------
 *
 * One 512-byte window is enough: the record is ~200 bytes, so a scan only
 * has to keep the last size-1 bytes between reads and never needs to seek.
 * The magic is compared as 8 raw bytes -- the field has no terminator -- and
 * the record is copied out whole so the caller sees the same layout the
 * compiler emitted. */
#define KMOD_SCAN_BUF 512

static int meta_bytes_eq(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}

static void meta_bytes_copy(void *dst, const void *src, size_t n)
{
    char *d = dst;
    const char *s = src;
    while (n--) *d++ = *s++;
}

/* A field is usable only if its NUL lives inside its own array; a record
 * that fills the array has no terminator and would make every reader run
 * off the end. */
static int meta_field_terminated(const char *s, size_t cap)
{
    for (size_t i = 0; i < cap; i++)
        if (!s[i]) return 1;
    return 0;
}

int kmod_meta_read(int fd, struct lnxrm_kmod_meta *out)
{
    char buf[KMOD_SCAN_BUF];
    const size_t rec = sizeof(struct lnxrm_kmod_meta);
    size_t keep = 0;

    for (;;) {
        long r = kread(fd, buf + keep, sizeof(buf) - keep);
        if (r <= 0) return 0; /* EOF or a dead read: no record either way */
        size_t have = keep + (size_t)r;

        for (size_t i = 0; i + rec <= have; i++) {
            if (!meta_bytes_eq(buf + i, LNXRM_KMOD_MAGIC,
                               sizeof(LNXRM_KMOD_MAGIC) - 1))
                continue;
            meta_bytes_copy(out, buf + i, rec);
            if (out->version != LNXRM_KMOD_VERSION) return -1;
            if (out->size != rec) return -1;
            if (!meta_field_terminated(out->name, sizeof(out->name)) ||
                !meta_field_terminated(out->requires, sizeof(out->requires)) ||
                !meta_field_terminated(out->args, sizeof(out->args)))
                return -1;
            return 1;
        }

        keep = rec - 1;
        if (keep > have) keep = have;
        meta_bytes_copy(buf, buf + have - keep, keep);
    }
}

void xprinti(long v)
{
    char buf[24];
    int i = 23;
    int neg = v < 0;
    if (neg) v = -v;
    buf[i--] = 0;
    if (!v) buf[i--] = '0';
    while (v) {
        buf[i--] = '0' + (v % 10);
        v /= 10;
    }
    if (neg) buf[i--] = '-';
    xputs(&buf[i + 1]);
}

void xphex(u64 v)
{
    static const char h[] = "0123456789abcdef";
    char buf[19];
    for (int i = 0; i < 16; i++) buf[i] = h[(v >> (60 - i * 4)) & 0xF];
    buf[16] = 0;
    xputs("0x");
    xputs(buf);
}

typedef __builtin_va_list va_list;
#define va_start(ap, last) __builtin_va_start(ap, last)
#define va_end(ap)         __builtin_va_end(ap)

void xprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            putc_(*fmt);
            continue;
        }
        fmt++;
        switch (*fmt) {
        case 'd':
            xprinti(__builtin_va_arg(ap, long));
            break;
        case 'u':
            xprinti((long)__builtin_va_arg(ap, unsigned long));
            break;
        case 'x':
            xphex(__builtin_va_arg(ap, u64));
            break;
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            xputs(s ? s : "(null)");
            break;
        }
        case 'c':
            putc_((char)__builtin_va_arg(ap, int));
            break;
        case '%':
            putc_('%');
            break;
        default:
            putc_('%');
            putc_(*fmt);
        }
    }
    va_end(ap);
}

/* ---- /dev/fb0 mmap + direct write (the blit path) ---------------------- */

void *kfb_map(int fd, long bytes)
{
    if (bytes <= 0) return NULL;
    long a = kmmap_file(bytes, LNXRM_PROT_READ | LNXRM_PROT_WRITE,
                        LNXRM_MAP_SHARED, fd, 0);
    return a < 0 ? NULL : (void *)a;
}

long kfb_unmap(void *fb, long bytes)
{
    if (!fb || bytes <= 0) return LNXRM_EINVAL;
    return kmunmap((long)fb, bytes);
}

long kfb_blit(int fd, void *fb, const struct lnxrm_fb_layout *l, const u32 *src,
              u32 x, u32 y, u32 w, u32 h, u32 src_pitch)
{
    if (!fb || !l || !src || !w || !h || !l->pxsz) return LNXRM_EINVAL;
    if (l->pxsz > 4) return LNXRM_EINVAL; /* a layout the kernel cannot emit */
    if (!src_pitch) src_pitch = w;
    if (x >= l->width || y >= l->height || w > l->width - x || h > l->height - y)
        return LNXRM_EINVAL;

    u8 *base = (u8 *)fb;
    for (u32 row = 0; row < h; row++) {
        const u32 *s = src + (u64)row * src_pitch;
        u8 *d = base + (u64)(y + row) * l->pitch + (u64)x * l->pxsz;
        for (u32 col = 0; col < w; col++) {
            u32 px = kfb_pack_px(l, s[col]);
            /* Store the packed value; pxsz is the only width the kernel and
             * this code must agree on, and it is 1..4 by construction. */
            for (u32 b = 0; b < l->pxsz; b++) d[b] = (u8)(px >> (8 * b));
            d += l->pxsz;
        }
    }
    struct lnxrm_fb_rect r;
    r.x = x;
    r.y = y;
    r.w = w;
    r.h = h;
    r.color = 0;
    return kfb_present(fd, &r);
}
