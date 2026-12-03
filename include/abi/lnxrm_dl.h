// SPDX-License-Identifier: Apache-2.0

/* The dlopen/dlclose ABI between libulib and ld.so.
 *
 * ld.so carries no PT_DYNAMIC and cannot relocate itself, so it cannot
 * export a normal symbol.  libulib instead defines one global vtable; the
 * loader fills it before returning to the program, and the public
 * dlopen/dlsym/dlclose/dlerror wrappers in libulib dispatch through it.
 */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Linux's RTLD_* values; RTLD_LAZY/NOW are accepted but binding is always
 * eager in this loader, and RTLD_NOLOAD/DEEPBIND are not implemented. */
#define LNXRM_RTLD_LAZY     0x0001
#define LNXRM_RTLD_NOW      0x0002
#define LNXRM_RTLD_NOLOAD   0x0004
#define LNXRM_RTLD_GLOBAL   0x0100
#define LNXRM_RTLD_LOCAL    0x0000
#define LNXRM_RTLD_NODELETE 0x1000

struct lnxrm_dl_api {
    void *(*open)(const char *path, int flags);
    void *(*sym)(void *handle, const char *name);
    int (*close)(void *handle);
    const char *(*error)(void);
};

#ifdef __cplusplus
}
#endif
