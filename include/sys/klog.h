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

enum { LOG_ERR = 0, LOG_WARN = 1, LOG_INFO = 2, LOG_DEBUG = 3 };

void klog_init(void);

void klog_setlevel(int lvl); /* clamped into 0..LOG_DEBUG */
int klog_getlevel(void);
int klog_shown(int lvl);     /* would `lvl` reach the console right now? */

/* Level-tagged printf: always recorded, printed only when klog_shown(lvl). */
void klogf(int lvl, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

u32 klog_count(void); /* records appended so far == the next seq */
int klog_fetch(u32 seq, int *lvl, char *buf, size_t n); /* 0 ok, -1 gone */

void klog_dump(int max);

void klog_record(int lvl, const char *msg);

#ifdef __cplusplus
}
#endif
