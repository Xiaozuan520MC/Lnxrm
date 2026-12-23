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
#include <uapi/lnxrm_abi.h>
#include <uapi/lnxrm_keys.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LNXRM_KBD_CHANNEL "kbd"

#define LNXRM_KBD_MAP_N 128

struct lnxrm_kbd_state {
    unsigned shift : 1;        /* either shift key is down */
    unsigned caps : 1;         /* capslock latched */
    unsigned ext : 1;          /* an E0 prefix is pending for the NEXT byte */
    unsigned num : 1;          /* numlock latched */
    unsigned scroll : 1;       /* scrolllock latched */
    unsigned ctrl : 1;         /* either ctrl key is down */
    unsigned alt : 1;          /* either alt key is down */
    unsigned gui : 1;          /* either meta/super key is down */
    unsigned last_pressed : 1; /* last_key is still down (repeat detector) */
    unsigned e1 : 2;           /* bytes left to swallow after an E1 prefix */
    unsigned short last_key;   /* keycode of the last make, 0: none yet */
};

/* What one byte produced, for a caller that wants more than ASCII. */
struct lnxrm_kbd_event {
    unsigned short keycode; /* LNXRM_KEY_*, 0: no key behind this byte */
    unsigned char value;    /* 0 release, 1 press, 2 typematic repeat */
    unsigned char mods;     /* INPUT_MOD_* after this byte settled */
    char ch;                /* the ASCII product (KEY event), 0: none */
};

struct lnxrm_kbd_report {
    unsigned char keycode;
    unsigned char value;
    unsigned char mods;
    char ch;
};
LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_kbd_report) == 4, "kbd report");

static inline unsigned char lnxrm_kbd_led_byte(const struct lnxrm_kbd_state *st)
{
    return (unsigned char)((st->scroll ? 0x01u : 0u) | (st->num ? 0x02u : 0u) |
                           (st->caps ? 0x04u : 0u));
}

static inline unsigned char lnxrm_kbd_mods(const struct lnxrm_kbd_state *st)
{
    return (unsigned char)((st->shift ? INPUT_MOD_SHIFT : 0u) |
                           (st->caps ? INPUT_MOD_CAPS : 0u) |
                           (st->ctrl ? INPUT_MOD_CTRL : 0u) |
                           (st->alt ? INPUT_MOD_ALT : 0u) |
                           (st->gui ? INPUT_MOD_GUI : 0u) |
                           (st->num ? INPUT_MOD_NUM : 0u) |
                           (st->scroll ? INPUT_MOD_SCROLL : 0u));
}

static inline unsigned short lnxrm_kbd_base_keycode(unsigned code)
{
    return (code >= 0x01u && code <= 0x53u) ? (unsigned short)code : 0;
}

static inline void lnxrm_kbd_decode_ex(struct lnxrm_kbd_state *st, unsigned char sc,
                                       struct lnxrm_kbd_event *ev)
{
    static const char plain[LNXRM_KBD_MAP_N] = {
        0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
        '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
        0, 'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
        0, '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/',
        0, '*', 0, ' ', 0,
    };

    static const char shifted[LNXRM_KBD_MAP_N] = {
        0, 27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
        '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
        0, 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',
        0, '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?',
        0, '*', 0, ' ', 0,
    };

    static const unsigned char ext[LNXRM_KBD_MAP_N] = {
        [0x1C] = LNXRM_KEY_KPENTER,
        [0x1D] = LNXRM_KEY_RIGHTCTRL,
        [0x35] = LNXRM_KEY_KPSLASH,
        [0x38] = LNXRM_KEY_RIGHTALT,
        [0x47] = LNXRM_KEY_HOME,
        [0x48] = LNXRM_KEY_UP,
        [0x49] = LNXRM_KEY_PAGEUP,
        [0x4B] = LNXRM_KEY_LEFT,
        [0x4D] = LNXRM_KEY_RIGHT,
        [0x4F] = LNXRM_KEY_END,
        [0x50] = LNXRM_KEY_DOWN,
        [0x51] = LNXRM_KEY_PAGEDOWN,
        [0x52] = LNXRM_KEY_INSERT,
        [0x53] = LNXRM_KEY_DELETE,
        [0x5B] = LNXRM_KEY_LEFTMETA,
        [0x5C] = LNXRM_KEY_RIGHTMETA,
    };

    ev->keycode = 0;
    ev->value = 0;
    ev->mods = 0;
    ev->ch = 0;

    if (sc == 0xE0) {
        st->ext = 1;
        return;
    }
    if (sc == 0xE1) {
        st->ext = 0;
        st->e1 = 2;
        return;
    }
    if (st->e1) {
        st->e1--;
        return;
    }
    int release = (sc & 0x80) != 0;
    int e = st->ext;
    unsigned code = sc & 0x7fu; /* always < LNXRM_KBD_MAP_N */
    st->ext = 0;                /* the E0 prefix belongs to this code only */

    unsigned short kc = e ? ext[code] : lnxrm_kbd_base_keycode(code);

    switch (kc) {
    case LNXRM_KEY_LEFTSHIFT:
    case LNXRM_KEY_RIGHTSHIFT: st->shift = release ? 0u : 1u; break;
    case LNXRM_KEY_LEFTCTRL:
    case LNXRM_KEY_RIGHTCTRL: st->ctrl = release ? 0u : 1u; break;
    case LNXRM_KEY_LEFTALT:
    case LNXRM_KEY_RIGHTALT: st->alt = release ? 0u : 1u; break;
    case LNXRM_KEY_LEFTMETA:
    case LNXRM_KEY_RIGHTMETA: st->gui = release ? 0u : 1u; break;
    case LNXRM_KEY_CAPSLOCK: /* toggles on the make, not the break */
        if (!release) st->caps ^= 1u;
        break;
    case LNXRM_KEY_NUMLOCK: /* an E0-prefixed 45 is not this key: ext[] is 0 */
        if (!release) st->num ^= 1u;
        break;
    case LNXRM_KEY_SCROLLLOCK:
        if (!release) st->scroll ^= 1u;
        break;
    default: break;
    }

    ev->keycode = kc;
    ev->mods = lnxrm_kbd_mods(st);
    if (!kc) return; /* an index neither table names */

    if (release) {
        if (st->last_key == kc) st->last_pressed = 0;
        return;
    }

    ev->value = (unsigned char)(st->last_pressed && st->last_key == kc ? 2 : 1);
    st->last_key = kc;
    st->last_pressed = 1;

    if (e || plain[code] == 0) return;
    char c = st->shift ? shifted[code] : plain[code];
    if (st->caps) {
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        else if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
    }
    ev->ch = c;
}

#ifdef __cplusplus
}
#endif
