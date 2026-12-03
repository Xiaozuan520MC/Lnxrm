// SPDX-License-Identifier: Apache-2.0

#include "ulib.h"
#include <abi/lnxrm_tls.h>

size_t xstrlen(const char *s)
{
    size_t n = 0;
    while (*s++) n++;
    return n;
}

void xputs(const char *s)
{ kwrite(1, s, xstrlen(s)); }

/* The compiler's general-dynamic TLS entry point.  The loader lays every
 * module out statically (see abi/lnxrm_tls.h) and puts the module table in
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
