// SPDX-License-Identifier: Apache-2.0

/* libm2dir.so (real copy, in /lib/m2): reached by a bare dlopen() name
 * through the program's DT_RUNPATH.  The /lib copy returns 1. */
int m2_dir_value(void) { return 7; }
