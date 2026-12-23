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


struct rtc_utc {
    int year; /* 4-digit, century byte resolved */
    int mon;  /* 1..12 */
    int day;  /* 1..31 */
    int hour; /* 0..23, 12-hour mode already converted */
    int min;
    int sec;
    bool ok;
};

bool rtc_utc_now(struct rtc_utc *out);

i64 rtc_days_from_civil(int y, int m, int d);

int wall_clock(i64 *sec, i64 *usec);

void rtc_format(i64 epoch_sec, char *buf, size_t bufsz);

#ifdef __cplusplus
}
#endif
