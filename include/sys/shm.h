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

#define LNXRM_SHM_NAME_MAX 32

#define LNXRM_SHM_MAX_SIZE    (1ULL << 30)
#define LNXRM_SHM_MAX_OBJECTS 64

long sys_shm_open(const char *name, int flags, u64 size);
long sys_shm_unlink(const char *name);

#ifdef CONFIG_KTEST
u32 shm_live_objects(void);
#endif

#ifdef __cplusplus
}
#endif
