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

#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LNXRM_TLS_MAX_MODULES 40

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
