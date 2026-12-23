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
#include <uapi/lnxrm_abi.h>

struct task; /* input_event.c waitlist hooks (CONFIG_KTEST only) */

#ifdef __cplusplus
extern "C" {
#endif

void input_push_key(int key, u32 flags); /* one decoded keystroke + mods */
void input_push_keycode(int keycode, u32 value, u32 mods);
void input_push_mouse(int dx, int dy, u32 buttons, int wheel); /* one packet */
void input_inject(const struct lnxrm_input_event *ev, u32 n);

long input_event_pop(struct lnxrm_input_event *out); /* 0 ok, -1 empty */
long input_event_wait(struct lnxrm_input_event *out, u64 ms);
u32 input_event_pending(void);

#ifdef CONFIG_KTEST
struct task *input_waitlist_head_for_test(void);
void input_waitlist_push_for_test(struct task *t);
struct task *input_waitlist_take_one_for_test(void);
#endif
void input_event_stats(struct lnxrm_input_info *out);

#ifdef __cplusplus
}
#endif
