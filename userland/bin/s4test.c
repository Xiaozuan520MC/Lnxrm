// SPDX-License-Identifier: Apache-2.0

/* /bin/s4test -- S4 dynamic-link probe.
 *
 * Linked with -ls4 ONLY: libulib is not a direct dependency of this program,
 * so the "libs4.bump" line can only appear if ld.so followed libs4.so's
 * DT_NEEDED into libulib.so.  Reading and changing s4_global exercises the
 * R_X86_64_GLOB_DAT slot the linker emits for a shared-object global. */
#include "ulib.h"

extern int s4_global;
extern void s4_bump(void);

static void put_dec(long v)
{
    char b[24];
    int i = sizeof(b);

    if (v == 0) b[--i] = '0';
    while (v > 0) {
        b[--i] = (char)('0' + v % 10);
        v /= 10;
    }
    kwrite(1, &b[i], (size_t)(sizeof(b) - (size_t)i));
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    kwrite(1, "s4.start\n", 9);
    s4_bump();

    if (s4_global == 41) {
        kwrite(1, "s4.pass\n", 8);
        return 0;
    }

    kwrite(1, "s4.fail global=", 15);
    put_dec(s4_global);
    kwrite(1, "\n", 1);
    return 1;
}
