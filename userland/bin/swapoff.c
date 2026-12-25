/* swapoff(2) tool: stop swapping and bring every swapped-out page back.
 * Memory-short retries return -ENOMEM and keep the area enabled. */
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
    (void)argc;
    (void)argv;
    long r = kswapoff();
    if (r != 0) {
        out("swapoff=", r);
        return 1;
    }
    kwrite(1, "swapoff ok\n", 11);
    return 0;
}
