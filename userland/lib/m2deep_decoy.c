// SPDX-License-Identifier: Apache-2.0

/* Decoy libm2deep.so in /lib: the same soname, a different value.  A
 * loader that ignores DT_RPATH finds this one and returns 1. */
int m2_deep_value(void) { return 1; }
