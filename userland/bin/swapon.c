/* swapon(2) tool: enable swapping on a file.  One area at a time; the
 * kernel answers EBUSY when one is already active or mid-swapoff. */
#include "ulib.h"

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

int main(int argc, char **argv)
{
    if (argc < 2) {
        kwrite(1, "usage: swapon <file>\n", 21);
        return 2;
    }
    long r = kswapon(argv[1]);
    if (r != 0) {
        out("swapon=", r);
        return 1;
    }
    kwrite(1, "swapon ok\n", 10);
    return 0;
}
