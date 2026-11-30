// SPDX-License-Identifier: Apache-2.0

/* S4 test library: exports a global variable and a function, and calls into
 * libulib so that this object itself carries DT_NEEDED libulib.so.  A
 * program that links only -ls4 therefore exercises recursive dependency
 * loading and R_X86_64_GLOB_DAT for s4_global. */
#include "ulib.h"

int s4_global = 40;

void s4_bump(void)
{
    s4_global++;
    xputs("libs4.bump\n");
}
