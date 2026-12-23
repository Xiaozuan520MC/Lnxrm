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

struct dev;

long fb_dev_mmap(struct dev *d, u64 off, u64 len, u32 flags);
u64 fb_dev_mmap_pa(struct dev *d, u64 off);
long fb_dev_ioctl(struct dev *d, u64 req, u64 arg);

extern volatile u8 *fb_ptr;
extern volatile u8 *fb_front;

/* Backstop present for output that never crosses console_out_lock. */
void fb_present_due(void);
void fb_copy_fwd(volatile void *dst, const volatile void *src, size_t n);
void fb_mark_dirty(u32 x, u32 y, u32 w, u32 h);
void fb_put_pixel(u32 x, u32 y, u32 color);

#ifdef __cplusplus
}
#endif
