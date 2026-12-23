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

#ifdef __cplusplus
extern "C" {
#endif

#define LNXRM_MOUSE_CHANNEL "mouse"

#define LNXRM_MOUSE_F_SYNC  0x08 /* always set: without it the stream is desynced */
#define LNXRM_MOUSE_F_XS    0x10 /* dx sign, 9th bit */
#define LNXRM_MOUSE_F_YS    0x20 /* dy sign, 9th bit */
#define LNXRM_MOUSE_F_XOV   0x40 /* dx overflow: force dx to 0, never garbage */
#define LNXRM_MOUSE_F_YOV   0x80
#define LNXRM_MOUSE_F_BTNS  0x07 /* LB|MB|RB, already where buttons want to be */

#define LNXRM_MOUSE_PKT_MIN   3 /* standard packet: flags, dx, dy */
#define LNXRM_MOUSE_PKT_WHEEL 4 /* IntelliMouse: + sign-extended wheel nibble */

struct lnxrm_mouse_dec {
    unsigned char pkt[4]; /* at most LNXRM_MOUSE_PKT_WHEEL bytes */
    int n;                /* bytes collected so far */
    int bytes;            /* LNXRM_MOUSE_PKT_MIN or LNXRM_MOUSE_PKT_WHEEL */
};

struct lnxrm_mouse_packet {
    int dx, dy;
    unsigned buttons;
    int wheel;
};

static inline int lnxrm_mouse_wheel(unsigned char b)
{
    int w = b & 0x0F;
    return w >= 8 ? w - 16 : w;
}

static inline int lnxrm_mouse_decode(struct lnxrm_mouse_dec *d, unsigned char b,
                                     struct lnxrm_mouse_packet *out)
{
    if (d->n == 0) {
        if (!(b & LNXRM_MOUSE_F_SYNC)) return -1;
        d->pkt[0] = b;
        d->n = 1;
        return 0;
    }
    if (d->n >= (int)(sizeof d->pkt / sizeof d->pkt[0])) {
        d->n = 0;
        return -1;
    }
    d->pkt[d->n++] = b;
    if (d->n < d->bytes) return 0;

    d->n = 0;
    unsigned char f = d->pkt[0];
    int dx = d->pkt[1] - ((f & LNXRM_MOUSE_F_XS) ? 256 : 0);
    int dy = d->pkt[2] - ((f & LNXRM_MOUSE_F_YS) ? 256 : 0);
    if (f & LNXRM_MOUSE_F_XOV) dx = 0;
    if (f & LNXRM_MOUSE_F_YOV) dy = 0;
    dy = -dy; /* PS/2 wire: positive y = up; ours is screen-space (down) */

    out->dx = dx;
    out->dy = dy;
    out->buttons = f & LNXRM_MOUSE_F_BTNS;
    out->wheel = (d->bytes == LNXRM_MOUSE_PKT_WHEEL) ? lnxrm_mouse_wheel(d->pkt[3]) : 0;
    return 1;
}

#ifdef __cplusplus
}
#endif
