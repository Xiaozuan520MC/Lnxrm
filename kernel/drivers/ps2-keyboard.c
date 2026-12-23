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

#include <cpu.h>
#include <sys/input.h>
#include <sys/dipc.h>
#include <sys/ps2.h>
#include <console.h> /* kprintf */
#include <uapi/ps2-keyboard.h>

static struct lnxrm_kbd_state kbd_state;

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

u8 kbd_led_state(void)
{
    return lnxrm_kbd_led_byte(&kbd_state);
}

void kbd_process_sc(u8 sc)
{
    struct lnxrm_kbd_event ev;
    lnxrm_kbd_decode_ex(&kbd_state, sc, &ev);

    if (ev.ch) {
        input_push(ev.ch);
        input_push_key((int)ev.ch,
                       (u32)ev.mods & (INPUT_MOD_SHIFT | INPUT_MOD_CAPS));
    }
    if (ev.keycode)
        input_push_keycode((int)ev.keycode, ev.value, (u32)ev.mods);
}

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
            input_push_key((int)c,
                           mods & (INPUT_MOD_SHIFT | INPUT_MOD_CAPS));
        }
        if (keycode)
            input_push_keycode(keycode, value, mods & INPUT_MOD_MASK);
        if (c || keycode) fed++;
    }
    return fed;
}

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
