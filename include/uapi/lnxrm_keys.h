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

/* The Linux keycode numbers this kernel reports: the INPUT_EV_KEYCODE
 * payload (unified input queue, 39-41) is one of these, never a raw
 * scancode and never an ASCII character.
 *
 * WHY LINUX NUMBERS
 *   A compositor or a text-mode program ported from Linux switches on
 *   KEY_UP/KEY_LEFTCTRL/KEY_F1 without a translation table, exactly like
 *   the errno numbers already match.  The values are the kernel's
 *   <linux/input-event-codes.h>; only the subset the PS/2 Set-1 decoder
 *   can produce is named here.
 *
 * WHY THIS IS NOT THE SCANCODE TABLE
 *   Set-1 codes travel on the wire; these numbers travel in the event
 *   queue.  include/uapi/ps2-keyboard.h owns the mapping between them, so
 *   a second keyboard type would only need its own mapping, not a new
 *   event ABI. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

enum lnxrm_keycode {
    LNXRM_KEY_ESC = 1,
    LNXRM_KEY_1 = 2,
    LNXRM_KEY_2 = 3,
    LNXRM_KEY_3 = 4,
    LNXRM_KEY_4 = 5,
    LNXRM_KEY_5 = 6,
    LNXRM_KEY_6 = 7,
    LNXRM_KEY_7 = 8,
    LNXRM_KEY_8 = 9,
    LNXRM_KEY_9 = 10,
    LNXRM_KEY_0 = 11,
    LNXRM_KEY_MINUS = 12,
    LNXRM_KEY_EQUAL = 13,
    LNXRM_KEY_BACKSPACE = 14,
    LNXRM_KEY_TAB = 15,
    LNXRM_KEY_Q = 16,
    LNXRM_KEY_W = 17,
    LNXRM_KEY_E = 18,
    LNXRM_KEY_R = 19,
    LNXRM_KEY_T = 20,
    LNXRM_KEY_Y = 21,
    LNXRM_KEY_U = 22,
    LNXRM_KEY_I = 23,
    LNXRM_KEY_O = 24,
    LNXRM_KEY_P = 25,
    LNXRM_KEY_LEFTBRACE = 26,
    LNXRM_KEY_RIGHTBRACE = 27,
    LNXRM_KEY_ENTER = 28,
    LNXRM_KEY_LEFTCTRL = 29,
    LNXRM_KEY_A = 30,
    LNXRM_KEY_S = 31,
    LNXRM_KEY_D = 32,
    LNXRM_KEY_F = 33,
    LNXRM_KEY_G = 34,
    LNXRM_KEY_H = 35,
    LNXRM_KEY_J = 36,
    LNXRM_KEY_K = 37,
    LNXRM_KEY_L = 38,
    LNXRM_KEY_SEMICOLON = 39,
    LNXRM_KEY_APOSTROPHE = 40,
    LNXRM_KEY_GRAVE = 41,
    LNXRM_KEY_LEFTSHIFT = 42,
    LNXRM_KEY_BACKSLASH = 43,
    LNXRM_KEY_Z = 44,
    LNXRM_KEY_X = 45,
    LNXRM_KEY_C = 46,
    LNXRM_KEY_V = 47,
    LNXRM_KEY_B = 48,
    LNXRM_KEY_N = 49,
    LNXRM_KEY_M = 50,
    LNXRM_KEY_COMMA = 51,
    LNXRM_KEY_DOT = 52,
    LNXRM_KEY_SLASH = 53,
    LNXRM_KEY_RIGHTSHIFT = 54,
    LNXRM_KEY_KPASTERISK = 55,
    LNXRM_KEY_LEFTALT = 56,
    LNXRM_KEY_SPACE = 57,
    LNXRM_KEY_CAPSLOCK = 58,
    LNXRM_KEY_F1 = 59,
    LNXRM_KEY_F2 = 60,
    LNXRM_KEY_F3 = 61,
    LNXRM_KEY_F4 = 62,
    LNXRM_KEY_F5 = 63,
    LNXRM_KEY_F6 = 64,
    LNXRM_KEY_F7 = 65,
    LNXRM_KEY_F8 = 66,
    LNXRM_KEY_F9 = 67,
    LNXRM_KEY_F10 = 68,
    LNXRM_KEY_NUMLOCK = 69,
    LNXRM_KEY_SCROLLLOCK = 70,
    LNXRM_KEY_KP7 = 71,
    LNXRM_KEY_KP8 = 72,
    LNXRM_KEY_KP9 = 73,
    LNXRM_KEY_KPMINUS = 74,
    LNXRM_KEY_KP4 = 75,
    LNXRM_KEY_KP5 = 76,
    LNXRM_KEY_KP6 = 77,
    LNXRM_KEY_KPPLUS = 78,
    LNXRM_KEY_KP1 = 79,
    LNXRM_KEY_KP2 = 80,
    LNXRM_KEY_KP3 = 81,
    LNXRM_KEY_KP0 = 82,
    LNXRM_KEY_KPDOT = 83,
    /* the E0-prefixed side of the keypad/editing block */
    LNXRM_KEY_KPENTER = 96,
    LNXRM_KEY_RIGHTCTRL = 97,
    LNXRM_KEY_KPSLASH = 98,
    LNXRM_KEY_RIGHTALT = 100,
    LNXRM_KEY_HOME = 102,
    LNXRM_KEY_UP = 103,
    LNXRM_KEY_PAGEUP = 104,
    LNXRM_KEY_LEFT = 105,
    LNXRM_KEY_RIGHT = 106,
    LNXRM_KEY_END = 107,
    LNXRM_KEY_DOWN = 108,
    LNXRM_KEY_PAGEDOWN = 109,
    LNXRM_KEY_INSERT = 110,
    LNXRM_KEY_DELETE = 111,
    LNXRM_KEY_LEFTMETA = 125,
    LNXRM_KEY_RIGHTMETA = 126,
};

#ifdef __cplusplus
}
#endif
