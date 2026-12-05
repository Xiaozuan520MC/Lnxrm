// SPDX-License-Identifier: Apache-2.0

/* Decoy libm2dir.so in /lib: found only if DT_RUNPATH is ignored. */
int m2_dir_value(void) { return 1; }
