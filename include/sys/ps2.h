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

/* PS/2 bus broker: the only ring0 part of the keyboard/mouse stack.  Roles
 * are LNXRM_PS2_KBD (0) / LNXRM_PS2_MOUSE (1), at most one owner each; only
 * one role may hold the command/reply gate at a time, so the other's claim
 * answers -EAGAIN.  claim/release/cmd/write/irq answer 0 or a negative
 * errno; ps2_read answers a byte in 0..255 (0 is legal) or -EAGAIN. */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct task;

/* Release every role owned by a task that is exiting (sys_exit). */
void ps2_task_exit(struct task *t);

/* ---- syscall bodies (kernel/syscall.c only unpacks registers) ---- */
long sys_ps2_claim(u64 role);
long sys_ps2_release(u64 role);
long sys_ps2_cmd(u64 role, u64 val);
long sys_ps2_write(u64 role, u64 val);
long sys_ps2_read(u64 role);
long sys_ps2_irq(u64 role, u64 on);

/* The /dev doors' command whitelist.  vfs.c calls ps2_cmd_allowed() before
 * forwarding a byte from /dev/ps2-kbd or /dev/ps2-mouse (write, and CMD
 * ioctl); false means -EINVAL and nothing reaches the controller.  A
 * command that takes a parameter arms the NEXT byte, which is validated by
 * kind.  ps2_cmd_reset() drops that pending state on open/close. */
bool ps2_cmd_allowed(int role, u8 byte);
void ps2_cmd_reset(int role);

/* IRQ door: consume and route at most one byte for `role`; answers whether
 * a byte was consumed.  IRQ1 calls it once, IRQ12 loops it.  A pending byte
 * of the other role, or a role still in its claim window, answers false and
 * leaves the byte in OBF for its rightful reader. */
bool ps2_irq_pump(int role);

#ifdef CONFIG_KTEST
/* Hand-built fake-task hooks (ktest only): run the syscall bodies with an
 * explicit owner so the deferred-restore window can be driven without a
 * ring3 module.  Release/claim still touch the real controller ports. */
long ps2_ktest_claim(int role, struct task *t);
long ps2_ktest_irq(int role, int on, struct task *t);
long ps2_ktest_release(int role, struct task *t);
int ps2_ktest_init_role(void); /* -1 or LNXRM_PS2_*: the role holding the gate */
int ps2_ktest_dirty(int role); /* 1: restore still owed; -1: bad role */
#endif

/* Drop a decoder's modifier/framing state (claim/release). */
void kbd_reset_state(void);
void mouse_reset_state(void);

/* The kernel decoder's current 0xED LED byte (scroll bit0, num bit1, caps
 * bit2).  ktest-only view: the physical LED belongs to the ring3 module. */
u8 kbd_led_state(void);

#ifdef __cplusplus
}
#endif
