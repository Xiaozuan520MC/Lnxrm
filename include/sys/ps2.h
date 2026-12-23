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

struct task;

void ps2_task_exit(struct task *t);

/* ---- syscall bodies (kernel/syscall.c only unpacks registers) ---- */
long sys_ps2_claim(u64 role);
long sys_ps2_release(u64 role);
long sys_ps2_cmd(u64 role, u64 val);
long sys_ps2_write(u64 role, u64 val);
long sys_ps2_read(u64 role);
long sys_ps2_irq(u64 role, u64 on);

bool ps2_cmd_allowed(int role, u8 byte);
void ps2_cmd_reset(int role);

bool ps2_irq_pump(int role);

#ifdef CONFIG_KTEST
long ps2_ktest_claim(int role, struct task *t);
long ps2_ktest_irq(int role, int on, struct task *t);
long ps2_ktest_release(int role, struct task *t);
int ps2_ktest_init_role(void); /* -1 or LNXRM_PS2_*: the role holding the gate */
int ps2_ktest_dirty(int role); /* 1: restore still owed; -1: bad role */
#endif

void kbd_reset_state(void);
void mouse_reset_state(void);

u8 kbd_led_state(void);

#ifdef __cplusplus
}
#endif
