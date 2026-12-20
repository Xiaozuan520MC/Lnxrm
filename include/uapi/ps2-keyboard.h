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

/* The keyboard's scancode set 1 decode: the SINGLE source of it, compiled
 * into both halves of the keyboard channel.
 *
 *   kernel/drivers/ps2-keyboard.c   ring0 -- the IRQ1 path, syscalls 34/35
 *   userland/mod/ps2-keyboard.c            ring3 -- the /mod driver module
 *
 * One byte yields two products: the ASCII character (lnxrm_kbd_decode_ex's
 * ch) and the Linux keycode event (keycode/value/mods; ABI in lnxrm_abi.h
 * INPUT_EV_KEYCODE and lnxrm_keys.h).  It is a header because the two
 * halves are linked by different linkers: one file keeps the tables from
 * drifting.  Each side keeps its own struct lnxrm_kbd_state -- IRQ1 gives
 * each byte to exactly one decoder, so a break code seen by one must not
 * clear the other's shift bit. */
#pragma once
#include <uapi/lnxrm_abi.h>
#include <uapi/lnxrm_keys.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The dipc channel IRQ1 pushes its raw bytes into, named here so the
 * producer (arch/x86_64/isr.c), the binder (kernel/drivers/ps2-keyboard.c) and the
 * consumer (userland/mod/ps2-keyboard.c) cannot disagree about it. */
#define LNXRM_KBD_CHANNEL "kbd"

/* scancode set 1: index is the code with its break bit (0x80) masked off */
#define LNXRM_KBD_MAP_N 128

/* One decoder's modifier and prefix state.  Bits, so a stack copy is free
 * and there is nothing wide enough for an interrupt to tear.
 *
 * caps/num/scroll are the lock leds' own state, toggled on the make code
 * (never the break) exactly like capslock always was.  The LED byte the
 * 0xED command takes is built from them by lnxrm_kbd_led_byte below, so
 * the two halves of the channel cannot disagree about bit order. */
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

/* The module's return record: one per byte that produced anything.  Four
 * bytes, no padding.  The keycode fits in one byte because this decoder's
 * two tables never name a number above 0x7F (see lnxrm_keys.h).  A length
 * that is not a multiple of four is a truncated record and is refused by
 * kbd_sink(). */
struct lnxrm_kbd_report {
    unsigned char keycode;
    unsigned char value;
    unsigned char mods;
    char ch;
};
LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_kbd_report) == 4, "kbd report");

/* The 0xED parameter: bit0 scroll, bit1 num, bit2 caps -- the keyboard's
 * wiring order, not the order this struct declares its bits in. */
static inline unsigned char lnxrm_kbd_led_byte(const struct lnxrm_kbd_state *st)
{
    return (unsigned char)((st->scroll ? 0x01u : 0u) | (st->num ? 0x02u : 0u) |
                           (st->caps ? 0x04u : 0u));
}

/* The modifier/lock recipe a KEYCODE event carries.  Reads the state as it
 * stands after the byte settled, so the event that changes a modifier
 * already reports the new value (a shift release reports shift clear). */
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

/* Set-1's base map IS the Linux keycode for every key this decoder names:
 * wire index 0x01..0x53 is 1..83 and LNXRM_KEY_ESC..LNXRM_KEY_KPDOT are
 * 1..83.  Nothing above 0x53 has a base key (0x54 is where the wire starts
 * leaving gaps), so the table is that one range, not 128 literals. */
static inline unsigned short lnxrm_kbd_base_keycode(unsigned code)
{
    return (code >= 0x01u && code <= 0x53u) ? (unsigned short)code : 0;
}

/* Decode exactly ONE byte of the stream into both products.
 *
 * ev->ch follows the original contract exactly: the ASCII character, or 0
 * when the byte produced nothing a terminal can render (a break code, a
 * bare modifier, an E0-prefixed key, an unmapped index).  '\0' is not a
 * character this path can produce.
 *
 * ev->keycode/value follow the keyboard's event model: a make is value 1,
 * a make of the same key with no break in between is the typematic repeat
 * (value 2), a break is value 0.  Modifier and lock keys are included --
 * a compositor needs to know shift went down; the ASCII product simply
 * stays 0 for them.
 *
 * The tables are block-scope statics inside the function on purpose: they
 * are then emitted only in translation units that actually call this, and
 * no -Wunused-const-variable can fire on a table a TU included but did not
 * use. */
static inline void lnxrm_kbd_decode_ex(struct lnxrm_kbd_state *st, unsigned char sc,
                                       struct lnxrm_kbd_event *ev)
{
    /* clang-format off */   /* raw lookup table */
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

    /* the E0-prefixed keys: the editing block, right-hand modifiers and
     * the keypad's own enter/slash.  Everything else stays 0. */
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
    /* clang-format on */

    ev->keycode = 0;
    ev->value = 0;
    ev->mods = 0;
    ev->ch = 0;

    if (sc == 0xE0) {
        st->ext = 1;
        return;
    }
    /* Pause never travels as an E0 key: set 1 spells it E1 1D 45 E1 9D,
     * and the 1D/45 inside are not LEFTCTRL and NUMLOCK.  E1 swallows the
     * two bytes that follow it, for the make half and the break half. */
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

    /* Settle the modifier/latch state BEFORE reporting it, so the event
     * that changes a modifier already carries the new value. */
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

    /* A make of a key that is already down is the typematic repeat. */
    ev->value = (unsigned char)(st->last_pressed && st->last_key == kc ? 2 : 1);
    st->last_key = kc;
    st->last_pressed = 1;

    if (e || plain[code] == 0) return;
    char c = st->shift ? shifted[code] : plain[code];
    if (st->caps) {
        /* Capslock flips the case of letters and only letters: it must not
         * turn '1' into '!'.  The shift table already chose the symbol, so
         * this runs on the final character, not on the raw index. */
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
