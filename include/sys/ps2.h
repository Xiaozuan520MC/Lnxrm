// SPDX-License-Identifier: Apache-2.0

/* PS/2 bus broker (S4.3): the only ring0 part of the keyboard/mouse stack.
 *
 * The i8042 delivers one byte per OBF window, so IRQ1/IRQ12 must take it
 * immediately; the device protocols (reset, probes, typematic, LEDs, state
 * machines) live in the ring3 .km modules, reached through syscalls 60..65.
 *
 * ROLES
 *   LNXRM_PS2_KBD (0) and LNXRM_PS2_MOUSE (1); each has at most one owner.
 *   claim() masks that role's IRQ for a synchronous init sequence;
 *   irq(role,1) unmasks after it and starts the byte channel; release() (or
 *   process exit) restores the kernel fallback and unmasks.
 *
 * INITIALIZATION GATE
 *   One role at a time may run a command/reply sequence: the other role's
 *   claim answers -EAGAIN.  A release keeps its own role unreachable until
 *   the restore finishes; if the other role is initializing, the restore is
 *   deferred (ps2_dirty) and the next claim performs it inside its own gate.
 *
 * RETURN VALUES
 *   claim/release/cmd/write/irq: 0 or -EINVAL/-EBUSY/-EAGAIN/-EACCES/-EIO.
 *   read: a BYTE in 0..255 (0 is legal, 0xFA is 250), or -EAGAIN when OBF
 *   is empty or the byte belonged to the other role and was routed there.
 *   No call copies a user buffer, so -EFAULT cannot occur.
 *
 * IRQ SIDE
 *   ps2_irq_pump(role) takes at most one byte under the bus lock and routes
 *   it to the owner's dipc ring, else to the kernel decoder.  A byte whose
 *   role is in its claim window waits in that role's reply slot for its
 *   ps2_read(), never turned into input.  INVARIANT: ps2_hold[role] is only
 *   set while ps2_owner[role] is non-NULL. */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct task;

/* Release every role owned by a task that is exiting (sys_exit). */
void ps2_task_exit(struct task *t);

/* ---- syscall bodies (kernel/core/syscall.c only unpacks registers) ---- */
long sys_ps2_claim(u64 role);
long sys_ps2_release(u64 role);
long sys_ps2_cmd(u64 role, u64 val);
long sys_ps2_write(u64 role, u64 val);
long sys_ps2_read(u64 role);
long sys_ps2_irq(u64 role, u64 on);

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
