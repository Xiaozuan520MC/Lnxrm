// SPDX-License-Identifier: Apache-2.0

/* /lib/libdl1.so -- the P3 dlopen test module.
 *
 * No program links it at build time: /bin/dltest reaches it only through
 * dlopen(), which is what exercises mapping, DT_NEEDED traversal,
 * constructors/destructors and the TLS surplus.  libs4.so is a real
 * dependency (s4_bump) so the load must follow an edge of its own. */
#include "ulib.h"

extern int s4_global;
extern void s4_bump(void);

int dl1_value = 100;

static int dl1_ctor_ran;
static __thread int dl1_tls = 7;

__attribute__((constructor)) static void dl1_init(void)
{
    dl1_ctor_ran = 1;
    xputs("dl1.ctor\n");
}

__attribute__((destructor)) static void dl1_fini(void)
{
    xputs("dl1.dtor\n");
}

int dl1_add(int a, int b) { return a + b; }
int dl1_ctor_state(void) { return dl1_ctor_ran; }
int dl1_tls_get(void) { return dl1_tls; }
void dl1_tls_set(int v) { dl1_tls = v; }

int dl1_s4_bump(void)
{
    s4_bump();
    return s4_global;
}
