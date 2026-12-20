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

/* ps2-mouse.km -- the ring3 PS/2 aux driver: an ET_DYN ELF in /mod that init
 * spawns as root and the kernel neither links against nor waits for.  The
 * doors are plain device files: open on /dev/ps2-mouse claims the role (masks
 * IRQ12), ioctl(PS2IO_IRQ, 1) starts streaming, /dev/dipc-mouse read() BLOCKS,
 * finished packets return via write() to its sink; failure closes and exits. */
#include "ulib.h"
#include <uapi/ps2-mouse.h>

#define O_RDWR 2
#define ROLE_PATH "/dev/ps2-mouse"
#define CHAN_PATH "/dev/dipc-mouse"

/* What init needs before this module may start: the role node it claims and
 * the channel it writes packets to.  Names only -- the kernel still decides
 * whether the opens succeed. */
LNXRM_KMOD_META("ps2-mouse", "/dev/ps2-mouse,/dev/dipc-mouse", "", 20,
                LNXRM_KMOD_MANAGED);

/* One reply byte, polling briefly before sleeping: a normal device
 * answers in well under a millisecond, a reset may take ~750 ms. */
static long read_byte(int pfd, int budget_ms)
{
    for (int ms = 0; ms < budget_ms; ms++) {
        for (int i = 0; i < 8; i++) {
            unsigned char c;
            long r = kread(pfd, &c, 1);
            if (r == 1) return c;
            if (r != LNXRM_EAGAIN) return r; /* -EACCES: lost the role */
        }
        ksleep_ms(1, 0);
    }
    return -1;
}

static int cmd_ack(int pfd, unsigned char cmd, int budget_ms)
{
    if (kwrite(pfd, &cmd, 1) != 1) return -1;
    return read_byte(pfd, budget_ms) == 0xFA ? 0 : -1;
}

static void drain(int pfd)
{
    for (int i = 0; i < 128; i++) {
        unsigned char c;
        if (kread(pfd, &c, 1) != 1) break;
    }
}

/* The impossible-in-practice rate triple 200/200/x switches an
 * IntelliMouse family device to its 4-byte reporting mode.  Vendors
 * disagree about x, so try the known triples and ask 0xF2 afterwards:
 * id 3/4 means the wheel byte is real.  A quiet/plain device just stays
 * 3-byte; that is not a failure of the driver. */
static int probe_wheel(int pfd)
{
    static const unsigned char tries[3][3] = {
        {200, 200, 10}, /* MS IntelliMouse */
        {200, 200, 80}, /* Explorer, QEMU IMEX */
        {200, 100, 80}, /* wheel clones, QEMU IMPS/2 */
    };
    for (int i = 0; i < 3; i++) {
        int ok = 1;
        for (int j = 0; j < 3; j++) {
            if (cmd_ack(pfd, 0xF3, 200) || cmd_ack(pfd, tries[i][j], 200)) {
                ok = 0;
                break;
            }
        }
        if (!ok) break; /* device went quiet: keep 3-byte framing */
        if (cmd_ack(pfd, 0xF2, 200)) break;
        long id = read_byte(pfd, 200);
        if (id == 0x03 || id == 0x04) return LNXRM_MOUSE_PKT_WHEEL;
    }
    return LNXRM_MOUSE_PKT_MIN;
}

/* Full device init.  Returns the negotiated packet size, or -1. */
static int mouse_init(int pfd)
{
    drain(pfd);

    unsigned char reset = 0xFF;
    if (kwrite(pfd, &reset, 1) != 1) return -1; /* reset */
    if (read_byte(pfd, 1000) != 0xFA) return -1;
    if (read_byte(pfd, 1000) != 0xAA) return -1; /* self-test passed */
    if (read_byte(pfd, 1000) != 0x00) return -1; /* device id */

    if (cmd_ack(pfd, 0xF6, 500)) return -1; /* defaults */
    int bytes = probe_wheel(pfd);
    if (cmd_ack(pfd, 0xF4, 500)) return -1; /* streaming on */
    return bytes;
}

/* open() claims the role, so the broker's -EAGAIN (the other device is
 * still resetting/probing) is retried here with a bounded poll. */
static long open_role_retry(void)
{
    for (int i = 0; i < 300; i++) {
        long fd = kopen(ROLE_PATH, O_RDWR);
        if (fd >= 0) return fd;
        if (fd != LNXRM_EAGAIN) return fd;
        ksleep_ms(10, 0);
    }
    return LNXRM_EBUSY;
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    long dfd = kopen(CHAN_PATH, O_RDWR);
    if (dfd < 0) {
        xputs("ps2-mouse.km: no device " CHAN_PATH "\n");
        return 1;
    }

    long pfd = open_role_retry();
    if (pfd < 0) {
        xputs("ps2-mouse.km: cannot claim the aux port\n");
        kclose((int)dfd);
        return 1;
    }

    int bytes = mouse_init((int)pfd);
    if (bytes < 0) {
        xputs("ps2-mouse.km: aux init failed, kernel fallback kept\n");
        kclose((int)pfd); /* releases the role */
        kclose((int)dfd);
        return 1;
    }

    /* The framing is now known, not guessed; the kernel's own decoder
     * stays at 3 bytes until this process releases the role. */
    struct lnxrm_mouse_dec dec;
    dec.pkt[0] = 0;
    dec.pkt[1] = 0;
    dec.pkt[2] = 0;
    dec.pkt[3] = 0;
    dec.n = 0;
    dec.bytes = bytes;

    /* Init is done: start the byte channel and let IRQ12 mirror raw bytes
     * into it. */
    if (kioctl((int)pfd, LNXRM_PS2IO_IRQ, 1) < 0) {
        kclose((int)pfd);
        kclose((int)dfd);
        return 1;
    }

    char buf[64];
    for (;;) {
        long n = kread((int)dfd, buf, sizeof(buf));
        if (n < 0) {
            if (n == LNXRM_EINTR) continue;
            break;
        }
        for (long i = 0; i < n; i++) {
            struct lnxrm_mouse_packet p;
            if (lnxrm_mouse_decode(&dec, (unsigned char)buf[i], &p) > 0) {
                if (kwrite((int)dfd, &p, sizeof p) < 0) {
                    kclose((int)pfd);
                    kclose((int)dfd);
                    return 1;
                }
            }
        }
    }

    kclose((int)pfd); /* releases the role */
    kclose((int)dfd);
    return 0;
}
