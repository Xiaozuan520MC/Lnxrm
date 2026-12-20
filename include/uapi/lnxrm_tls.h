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

/* The loader <-> TLS runtime ABI.
 *
 * The loader lays every module's TLS block out statically at exec time
 * (this kernel has neither dlopen nor threads), puts the table below at
 * the thread pointer, and libulib's __tls_get_addr reads it.  Both sides
 * include this header so an offset cannot drift between them.
 *
 * Layout is x86-64 variant II: TP points at the TCB, module blocks live at
 * NEGATIVE offsets, and module_base[id] is the TP-relative start of that
 * module's block.  There is no DTV: a module's storage exists for the
 * whole life of the process, so the id is a plain table index.
 */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The loader's object table is 32 slots; 40 keeps every 1-based module id
 * inside the TCB even after slots are reused by dlopen of TLS modules. */
#define LNXRM_TLS_MAX_MODULES 40

/* The object the compiler passes to __tls_get_addr for a general-dynamic
 * access (two 64-bit words, the x86-64 psABI's struct tls_index). */
struct lnxrm_tls_index {
    u64 ti_module; /* 1-based module id */
    u64 ti_offset; /* symbol offset within that module's block */
};

struct lnxrm_tcb {
    u64 self;  /* == the thread pointer, so %fs:0 names the TCB */
    u64 nmod;  /* ids in use are 1 .. nmod-1 */
    i64 module_base[LNXRM_TLS_MAX_MODULES];
};

#ifdef __cplusplus
}
#endif
