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

/* Two implementations exported under one versioned name: VERS_1 is a
 * non-default (hidden) version reached only through s4_ver@VERS_1, VERS_2
 * is the default reached by an unversioned reference. */
int s4_ver_v1(void) { return 1; }
int s4_ver_v2(void) { return 2; }
__asm__(".symver s4_ver_v1,s4_ver@VERS_1");
__asm__(".symver s4_ver_v2,s4_ver@@VERS_2");

/* General-dynamic TLS: compiled -fPIC with the default model, so accesses
 * go through __tls_get_addr and the loader must fill DTPMOD64/DTPOFF64.
 * s4_tls_zero lives in .tbss, which exercises the load-time zero fill. */
__thread int s4_tls = 5;
__thread int s4_tls_zero;

int s4_tls_get(void) { return s4_tls; }
void s4_tls_set(int v) { s4_tls = v; }
int s4_tls_zero_get(void) { return s4_tls_zero; }
