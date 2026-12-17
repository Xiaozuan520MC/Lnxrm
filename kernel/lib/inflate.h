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

#ifndef __LNXRM_INFLATE_H
#define __LNXRM_INFLATE_H

#include <types.h>

/* Inflate a gzip stream from src into dst.
 *
 * src:      compressed gzip data
 * src_len:  length of compressed data
 * dst:      output buffer (must be large enough for the full stream)
 * dst_len:  on entry, size of dst; on success, updated to the actual
 *           number of bytes produced.
 *
 * Returns 0 on success, negative on error.
 */
int inflate(const void *src, size_t src_len, void *dst, size_t *dst_len);

#endif /* __LNXRM_INFLATE_H */
