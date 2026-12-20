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
