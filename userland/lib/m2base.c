// SPDX-License-Identifier: Apache-2.0

/* libm2base.so -- M2 startup/RPATH/interposition probe.
 *
 * DT_NEEDED libm2deep.so lives in /lib/m2 and is found through this
 * object's DT_RPATH.  The constructor records that the dependency's own
 * constructor already ran, which proves dependency-first ordering. */
#include "ulib.h"

extern int m2_deep_value(void);
extern int m2_deep_ctor;

int m2_ctor_count;

__attribute__((constructor)) static void m2_base_ctor(void)
{
    m2_ctor_count = m2_deep_ctor + 1;
}

int m2_value(void) { return 10; }
int m2_call(void) { return m2_value(); }
int m2_deep_call(void) { return m2_deep_value(); }
