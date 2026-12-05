// SPDX-License-Identifier: Apache-2.0

/* libm2deep.so (real copy, in /lib/m2): only reachable through
 * libm2base's DT_RPATH.  The /lib copy of the same soname returns 1. */
int m2_deep_ctor;

__attribute__((constructor)) static void m2_deep_ctor_fn(void)
{
    m2_deep_ctor = 1;
}

int m2_deep_value(void) { return 2; }
