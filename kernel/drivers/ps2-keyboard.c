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

/* ps2-keyboard.c: the keyboard decode, and the ring0 half of the "kbd"
 * channel.
 *
 * IRQ1 hands each raw byte to exactly one decoder: the ring3 module while
 * an owner exists (ps2_irq_pump -> dipc_push), the kernel otherwise
 * (kbd_process_sc).  The module runs the SAME lnxrm_kbd_decode_ex() from
 * include/uapi/ps2-keyboard.h and sends one 4-byte lnxrm_kbd_report per
 * produced key back through kbd_sink, which lands it where kbd_process_sc
 * would: console inbuf, KEY event, KEYCODE event.  A boot with the module,
 * a boot without it and sys_kbd_inject 35 therefore look identical.
 *
 * ktest's kbd_inject_scancode() drives the same state machine without a
 * keyboard; sys_kbd_inject 35 pushes ASCII straight into the console ring
 * and never decodes, so the 34/35 contract is untouched.  Each side keeps
 * its own struct lnxrm_kbd_state: one byte reaches one decoder only. */
#include <cpu.h>
#include <sys/input.h>
#include <sys/dipc.h>
#include <sys/ps2.h>
#include <console.h> /* kprintf */
#include <uapi/ps2-keyboard.h>

static struct lnxrm_kbd_state kbd_state;

/* Drop the fallback decoder's modifiers/prefix.  A ring3 claim starts from
 * a clean state, and a release hands the kernel a decoder that has not
 * seen the module's half of the stream. */
void kbd_reset_state(void)
{
    kbd_state.shift = 0;
    kbd_state.caps = 0;
    kbd_state.ext = 0;
    kbd_state.num = 0;
    kbd_state.scroll = 0;
    kbd_state.ctrl = 0;
    kbd_state.alt = 0;
    kbd_state.gui = 0;
    kbd_state.last_pressed = 0;
    kbd_state.e1 = 0;
    kbd_state.last_key = 0;
}

/* The LED byte the kernel decoder currently implies (ktest's view of the
 * three latches; the ring3 module owns the actual 0xED command). */
u8 kbd_led_state(void)
{
    return lnxrm_kbd_led_byte(&kbd_state);
}

/* One make-code, decoded, pushed to every queue that wants it.  The ASCII
 * product goes to the console and the unified queue's KEY event; the keycode
 * event (press/release/repeat + the full modifier state) follows it for
 * compositors.  Order is KEY then KEYCODE: a reader that understands only
 * KEY sees the same sequence, with KEYCODE events in between it can skip. */
void kbd_process_sc(u8 sc)
{
    struct lnxrm_kbd_event ev;
    lnxrm_kbd_decode_ex(&kbd_state, sc, &ev);

    if (ev.ch) {
        input_push(ev.ch);
        /* 39: the unified queue gets the same decoded character plus the
         * recipe (which modifiers were engaged) -- the character is
         * already transformed, the flags say *why*.  Read the modifiers
         * AFTER the decode, which is where they settled: the case flip
         * above changes the character, never the state that produced it. */
        input_push_key((int)ev.ch,
                       (u32)ev.mods & (INPUT_MOD_SHIFT | INPUT_MOD_CAPS));
    }
    if (ev.keycode)
        input_push_keycode((int)ev.keycode, ev.value, (u32)ev.mods);
}

/* The ring3 module's return path: one 4-byte lnxrm_kbd_report per
 * byte that produced anything, delivered with dipc_send(55).  The tail is
 * kbd_process_sc's own -- input_push into the console inbuf, then
 * input_push_key with the recipe, then input_push_keycode with the full
 * modifier state -- so a takeover by the module is invisible to
 * sys_kbd_get 34, the shell and the unified queue39-41.  Four-byte
 * records because a character alone cannot say which physical key moved,
 * whether it went down or up, or why it is upper-case; a length that is
 * not a multiple of four is a truncated record, not a keystroke, and is
 * refused rather than half-applied.  Called outside dipc_lock (see
 * sys_dipc_send), so taking con_lock/evq_lock here is the same lock order
 * the IRQ producers already use. */
static long kbd_sink(const u8 *buf, u32 len)
{
    if (len & 3) return LNXRM_EINVAL;
    long fed = 0;
    for (u32 i = 0; i + 3 < len; i += 4) {
        int keycode = buf[i];
        u32 value = buf[i + 1];
        u32 mods = buf[i + 2];
        char c = (char)buf[i + 3];
        if (c) {
            input_push(c);
            /* Mask to the two bits a KEY event defines: a module that sent
             * anything else would be inventing recipe bits the KEY event
             * has no name for. */
            input_push_key((int)c,
                           mods & (INPUT_MOD_SHIFT | INPUT_MOD_CAPS));
        }
        if (keycode)
            input_push_keycode(keycode, value, mods & INPUT_MOD_MASK);
        if (c || keycode) fed++;
    }
    return fed;
}

/* Bind IRQ1's raw byte stream to a ring3 reader -- and give that reader
 * its way back in (the sink).  Called once from start_kernel, and
 * deliberately LATE: see the call site. */
void kbd_decode_init(void)
{
    int rc = dipc_create(LNXRM_KBD_CHANNEL, kbd_sink);
    if (rc == 0) {
        kprintf("[kbd] raw scancodes available on dipc \"%s\"\n", LNXRM_KBD_CHANNEL);
    } else {
        kprintf("[kbd] channel \"%s\" not created (%d) -- keyboard stays kernel-only\n",
                LNXRM_KBD_CHANNEL, rc);
    }
}
