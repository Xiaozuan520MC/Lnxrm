/* Swapping smoke: one child and the parent each hold a large anonymous
 * range written with a page-index pattern, sleep so kswapd can evict the
 * cold pages, then read every page back.  Run with the guest RAM small
 * enough that the two ranges reach the low watermark. */
#include "ulib.h"

#define MB (1024UL * 1024UL)

static unsigned char pat(unsigned long off)
{
    return (unsigned char)((off >> 12) ^ (off >> 17) ^ 0x5a);
}

static int walk(unsigned char *p, unsigned long off0, unsigned long n, int check)
{
    for (unsigned long off = 0; off < n; off += 4096) {
        unsigned long a = off0 + off;
        if (check) {
            if (p[a] != pat(a)) return 1;
        } else {
            p[a] = pat(a);
        }
    }
    return 0;
}

static int worker(unsigned long mb, long hold_ms)
{
    unsigned long n = mb * MB;
    unsigned char *p = (unsigned char *)kmmap((long)n, LNXRM_PROT_READ | LNXRM_PROT_WRITE);
    if ((long)p < 0) return 1;
    /* Fill in slices with pauses: kswapd only runs on another CPU and needs
     * a chance to evict the slices that are already cold. */
    for (unsigned long off = 0; off < n; off += 2 * MB) {
        walk(p, off, (n - off) < 2 * MB ? (n - off) : 2 * MB, 0);
        ksleep_ms(100, NULL); /* give kswapd a window on another CPU */
    }
    ksleep_ms(hold_ms, NULL);
    int bad = walk(p, 0, n, 1);
    kmunmap((long)p, (long)n);
    return bad ? 3 : 0;
}

static void out(const char *tag, long v)
{
    char b[64];
    int i = 0;
    while (tag[i] && i < 48) { b[i] = tag[i]; i++; }
    char d[16];
    int k = 0;
    unsigned long u = v < 0 ? (unsigned long)(-v) : (unsigned long)v;
    do { d[k++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) b[i++] = '-';
    while (k) b[i++] = d[--k];
    b[i++] = '\n';
    kwrite(1, b, (size_t)i);
}

static unsigned long num(const char *s, unsigned long dflt)
{
    if (!s || !*s) return dflt;
    unsigned long v = 0;
    int any = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (unsigned long)(*s++ - '0');
        any = 1;
    }
    return any ? v : dflt; /* "0" is a value: no child */
}

int main(int argc, char **argv)
{
    unsigned long child_mb = num(argc > 1 ? argv[1] : NULL, 44);
    unsigned long parent_mb = num(argc > 2 ? argv[2] : NULL, 10);

    long child = -1;
    if (child_mb) {
        child = kfork();
        if (child == 0) kexit(worker(child_mb, 4000));
    }

    int p_rc = worker(parent_mb, 2000);
    int st = -1;
    if (child > 0) kwaitpid((int)child, &st, 0);
    int c_rc = (child > 0 && st != 0) ? (st > 0 ? st : -1) : 0;

    out("swaptest.parent=", p_rc);
    out("swaptest.child=", c_rc);
    out("swaptest.ok=", p_rc == 0 && c_rc == 0);
    return 0;
}
