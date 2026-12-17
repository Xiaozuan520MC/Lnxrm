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

/* /bin/dltest -- dynamic-loading probe.
 *
 * libdl1.so is never a link-time dependency of this program: everything
 * below goes through libulib's dlopen()/dlsym()/dlclose() wrappers, which
 * call the vtable ld.so fills in at startup.  The test walks the whole
 * contract: RTLD_LOCAL visibility, reference counting, constructor and
 * destructor ordering, a DT_NEEDED dependency of the loaded module, TLS
 * carved from the loader's surplus, fork isolation, and a failed dlopen
 * that must leave the process running. */
#include "ulib.h"

#define LIB "/lib/libdl1.so"

static int total_ok = 1;

static void check(const char *tag, long ok)
{
    xprintf("%s=%d\n", tag, ok);
    if (!ok) total_ok = 0;
}

int run_dltest(void)
{
    xputs("dltest.start\n");

    /* The bridge itself: dlopen(NULL) names the global scope, where the
     * startup objects (libulib included) live. */
    void *g = dlopen(0, LNXRM_RTLD_NOW);
    check("dltest.api", g != 0);
    check("dltest.global.lookup", dlsym(g, "xputs") != 0);

    /* Startup constructors must have run before main, dependency
     * first (m2deep's constructor sets m2_deep_ctor, m2base counts it). */
    int *m2ctor = (int *)dlsym(0, "m2_ctor_count");
    int (*m2call)(void) = (int (*)(void))dlsym(0, "m2_call");
    int (*m2deep)(void) = (int (*)(void))dlsym(0, "m2_deep_call");
    check("dltest.m2.startup", m2ctor && *m2ctor == 2);
    check("dltest.m2.rpath", m2call && m2call() == 10 &&
                             m2deep && m2deep() == 2);

    /* RTLD_LOCAL: the module, its libs4 dependency and both constructors
     * must appear; nothing is visible through the global handle. */
    void *h = dlopen(LIB, LNXRM_RTLD_NOW | LNXRM_RTLD_LOCAL);
    check("dltest.open.local", h != 0);
    int (*add)(int, int) = (int (*)(int, int))dlsym(h, "dl1_add");
    int *value = (int *)dlsym(h, "dl1_value");
    int (*ctor)(void) = (int (*)(void))dlsym(h, "dl1_ctor_state");
    int (*s4bump)(void) = (int (*)(void))dlsym(h, "dl1_s4_bump");
    int (*tget)(void) = (int (*)(void))dlsym(h, "dl1_tls_get");
    void (*tset)(int) = (void (*)(int))dlsym(h, "dl1_tls_set");
    check("dltest.syms", add && value && ctor && s4bump && tget && tset);
    if (add) check("dltest.add", add(40, 2) == 42);
    if (value) check("dltest.value", *value == 100);
    if (ctor) check("dltest.ctor", ctor() == 1);
    if (s4bump) check("dltest.s4", s4bump() == 41);
    check("dltest.local.hidden", dlsym(0, "dl1_add") == 0);

    /* TLS: the template value, then a store that must be private. */
    if (tget) check("dltest.tls", tget() == 7);
    if (tset && tget) {
        tset(33);
        check("dltest.tls.set", tget() == 33);
    }

    /* fork copies the whole TLS area; the child's store stays there. */
    int st = -1;
    long pid = kfork();
    if (pid == 0) {
        if (tset) tset(44);
        kexit(tget && tget() == 44 && add && add(1, 1) == 2 ? 0 : 1);
    }
    if (pid > 0) kwaitpid((int)pid, &st, 0);
    check("dltest.fork", st == 0);
    if (tget) check("dltest.fork.parent", tget() == 33);

    /* A second dlopen is a reference, not a second mapping: the same
     * handle, and one dlclose leaves the module fully usable. */
    void *h2 = dlopen(LIB, LNXRM_RTLD_NOW | LNXRM_RTLD_LOCAL);
    check("dltest.same", h2 == h);
    if (h2) dlclose(h2);
    check("dltest.alive", add && add(3, 4) == 7);

    /* The last reference runs the destructor and unmaps the module and
     * its private dependency.  The stale handle must stop working. */
    check("dltest.close", dlclose(h) == 0);
    check("dltest.unloaded", dlsym(h, "dl1_add") == 0);

    /* Reload with RTLD_GLOBAL: the constructor runs again, TLS is a fresh
     * template, and the symbols join the global scope. */
    h = dlopen(LIB, LNXRM_RTLD_NOW | LNXRM_RTLD_GLOBAL);
    check("dltest.reopen", h != 0);
    add = (int (*)(int, int))dlsym(h, "dl1_add");
    tget = (int (*)(void))dlsym(h, "dl1_tls_get");
    check("dltest.reopen.add", add && add(1, 2) == 3);
    check("dltest.reopen.tls", tget && tget() == 7);
    check("dltest.global.visible", dlsym(0, "dl1_add") != 0);
    dlclose(h);
    check("dltest.global.gone", dlsym(0, "dl1_add") == 0);

    /* A failed dlopen reports through dlerror() and must not take the
     * process with it: the next dlopen still works. */
    void *bad = dlopen("/lib/nosuch.so", LNXRM_RTLD_NOW);
    const char *err = dlerror();
    check("dltest.error", bad == 0);
    check("dltest.errmsg", err != 0 && err[0] != 0);
    h = dlopen(LIB, LNXRM_RTLD_NOW | LNXRM_RTLD_LOCAL);
    check("dltest.recover", h != 0);
    if (h) dlclose(h);

    /* RTLD_NOLOAD answers "is it loaded?" without mapping anything, and
     * RTLD_NODELETE keeps the module alive past dlclose. */
    check("dltest.noload",
          dlopen(LIB, LNXRM_RTLD_NOW | LNXRM_RTLD_NOLOAD) == 0);
    h = dlopen(LIB, LNXRM_RTLD_NOW | LNXRM_RTLD_LOCAL | LNXRM_RTLD_NODELETE);
    check("dltest.nodelete.open", h != 0);
    dlclose(h);
    void *probe = dlopen(LIB, LNXRM_RTLD_NOW | LNXRM_RTLD_NOLOAD);
    check("dltest.nodelete.kept", probe != 0);
    add = (int (*)(int, int))dlsym(probe, "dl1_add");
    check("dltest.nodelete.add", add && add(4, 5) == 9);
    dlclose(probe);

    /* RUNPATH resolves a bare soname before /lib.  The /lib decoy of
     * libm2dir.so returns 1, so 7 proves the /lib/m2 copy was chosen. */
    void *hd = dlopen("libm2dir.so", LNXRM_RTLD_NOW | LNXRM_RTLD_LOCAL);
    int (*dirv)(void) = hd ? (int (*)(void))dlsym(hd, "m2_dir_value") : 0;
    check("dltest.m2.runpath", hd != 0 && dirv != 0 && dirv() == 7);
    if (hd) dlclose(hd);

    /* base was loaded first as a global object, so alt's own
     * m2_value() must be interposed by base's 10.  The constructors and
     * destructors make the array order visible on the console. */
    void *ha = dlopen("/lib/libm2alt.so", LNXRM_RTLD_NOW | LNXRM_RTLD_LOCAL);
    int (*altcall)(void) = ha ? (int (*)(void))dlsym(ha, "m2_alt_call") : 0;
    int (*altstate)(void) = ha ? (int (*)(void))dlsym(ha, "m2_alt_ctor_state") : 0;
    check("dltest.m2.interpose", altcall != 0 && altcall() == 10);
    check("dltest.m2.initorder", altstate != 0 && altstate() == 3);
    if (ha) dlclose(ha);

    if (total_ok) {
        xputs("dltest.pass\n");
        return 0;
    }
    xputs("dltest.fail\n");
    return 1;
}
