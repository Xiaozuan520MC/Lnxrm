/*
 * Copyright 2026 Xiaozuan520MC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* /bin/s4test -- dynamic-link probe.
 *
 * Linked with -ls4 ONLY: libulib is not a direct dependency of this program,
 * so the "libs4.bump" line can only appear if ld.so followed libs4.so's
 * DT_NEEDED into libulib.so.  Reading and changing s4_global exercises the
 * R_X86_64_GLOB_DAT slot the linker emits for a shared-object global. */
#include "ulib.h"

extern int s4_global;
extern void s4_bump(void);

/* Unversioned: must bind the default definition (VERS_2).  Explicit:
 * s4_ver@VERS_1 is the non-default implementation, reachable only through
 * this .symver alias. */
extern int s4_ver(void);
extern int s4_ver_old(void);
__asm__(".symver s4_ver_old,s4_ver@VERS_1");

extern int s4_tls_get(void);
extern void s4_tls_set(int v);
extern int s4_tls_zero_get(void);
static __thread int main_tls = 9; /* local-exec: lld writes %fs:-N */
static __thread volatile int main_zero; /* .tbss; volatile keeps it alive */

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

int run_s4test(void)
{
    kwrite(1, "s4.start\n", 9);
    s4_bump();

    int vdef = s4_ver();
    int vold = s4_ver_old();
    kwrite(1, "s4.ver.default=", sizeof("s4.ver.default=") - 1);
    put_dec(vdef);
    kwrite(1, "\n", 1);
    kwrite(1, "s4.ver.old=", sizeof("s4.ver.old=") - 1);
    put_dec(vold);
    kwrite(1, "\n", 1);

    /* TLS: initial values come from the PT_TLS templates, the program's
     * own access is local-exec, libs4's goes through __tls_get_addr, and
     * fork must give the child a private copy of the whole block. */
    int tls_main = main_tls;
    int tls_lib = s4_tls_get();
    int tls_zero = main_zero + s4_tls_zero_get();
    main_tls = 11;
    s4_tls_set(6);
    int tls_main2 = main_tls;
    int tls_lib2 = s4_tls_get();

    int st = 0;
    long pid = kfork();
    if (pid == 0) {
        main_tls = 88;
        s4_tls_set(77);
        kexit(main_tls == 88 && s4_tls_get() == 77 ? 0 : 1);
    }
    if (pid < 0) st = -1;
    else kwaitpid((int)pid, &st, 0);
    int tls_parent_main = main_tls;
    int tls_parent_lib = s4_tls_get();

    kwrite(1, "s4.tls.main=", sizeof("s4.tls.main=") - 1);
    put_dec(tls_main);
    kwrite(1, "\ns4.tls.lib=", sizeof("\ns4.tls.lib=") - 1);
    put_dec(tls_lib);
    kwrite(1, "\ns4.tls.zero=", sizeof("\ns4.tls.zero=") - 1);
    put_dec(tls_zero);
    kwrite(1, "\ns4.tls.main2=", sizeof("\ns4.tls.main2=") - 1);
    put_dec(tls_main2);
    kwrite(1, "\ns4.tls.lib2=", sizeof("\ns4.tls.lib2=") - 1);
    put_dec(tls_lib2);
    kwrite(1, "\ns4.tls.child.ok=", sizeof("\ns4.tls.child.ok=") - 1);
    put_dec(st == 0 ? 1 : 0);
    kwrite(1, "\ns4.tls.parent.main=", sizeof("\ns4.tls.parent.main=") - 1);
    put_dec(tls_parent_main);
    kwrite(1, "\ns4.tls.parent.lib=", sizeof("\ns4.tls.parent.lib=") - 1);
    put_dec(tls_parent_lib);
    kwrite(1, "\n", 1);

    if (s4_global == 41 && vdef == 2 && vold == 1 && tls_main == 9 &&
        tls_lib == 5 && tls_zero == 0 && tls_main2 == 11 && tls_lib2 == 6 &&
        st == 0 && tls_parent_main == 11 && tls_parent_lib == 6) {
        kwrite(1, "s4.pass\n", 8);
        return 0;
    }

    kwrite(1, "s4.fail global=", 15);
    put_dec(s4_global);
    kwrite(1, " ver=", 5);
    put_dec(vdef);
    kwrite(1, "/", 1);
    put_dec(vold);
    kwrite(1, " tls=", 5);
    put_dec(tls_main);
    kwrite(1, "/", 1);
    put_dec(tls_lib);
    kwrite(1, " child=", 7);
    put_dec(st == 0 ? 1 : 0);
    kwrite(1, "\n", 1);
    return 1;
}
