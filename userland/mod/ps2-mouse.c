// SPDX-License-Identifier: Apache-2.0

/* ps2-mouse.km -- the ring3 PS/2 aux driver (S4.3).
 *
 * An ordinary ET_DYN ELF in /mod: init spawns it as root, and nothing in
 * the kernel links against or waits for it.
 *
 * It owns the device side: 0xFF reset, defaults, the IntelliMouse
 * rate-triple probe + 0xF2 identify, streaming enable, and the
 * authoritative 3/4-byte framing the probe negotiated.  The kernel keeps
 * only a plain 3-byte fallback.
 *
 * ps2_claim(LNXRM_PS2_MOUSE) masks IRQ12 and makes this process the owner;
 * ps2_read polls reset/ACK replies; ps2_write sends device bytes (the
 * broker adds 0xD4); ps2_irq(1) unmasks IRQ12 and starts the raw-byte
 * channel.  The module then blocks in kdipc_recv(LNXRM_MOUSE_CHANNEL) and
 * sends finished packets back through the sink, landing in mouse_get 37 and
 * the unified queue like the kernel fallback.  Every init step is bounded:
 * on failure it releases the role and exits, and the mouse keeps working. */
#include "ulib.h"
#include <abi/ps2-mouse.h>

#define ROLE LNXRM_PS2_MOUSE

/* One reply byte, polling briefly before sleeping: a normal device
 * answers in well under a millisecond, a reset may take ~750 ms. */
static long read_byte(int budget_ms)
{
    for (int ms = 0; ms < budget_ms; ms++) {
        for (int i = 0; i < 8; i++) {
            long v = kps2_read(ROLE);
            if (v >= 0) return v;
            if (v != LNXRM_EAGAIN) return v; /* -EACCES: lost the role */
        }
        ksleep_ms(1, 0);
    }
    return -1;
}

static int cmd_ack(unsigned char cmd, int budget_ms)
{
    if (kps2_write(ROLE, cmd) < 0) return -1;
    return read_byte(budget_ms) == 0xFA ? 0 : -1;
}

static void drain(void)
{
    for (int i = 0; i < 128; i++)
        if (kps2_read(ROLE) < 0) break;
}

/* The impossible-in-practice rate triple 200/200/x switches an
 * IntelliMouse family device to its 4-byte reporting mode.  Vendors
 * disagree about x, so try the known triples and ask 0xF2 afterwards:
 * id 3/4 means the wheel byte is real.  A quiet/plain device just stays
 * 3-byte; that is not a failure of the driver. */
static int probe_wheel(void)
{
    static const unsigned char tries[3][3] = {
        {200, 200, 10}, /* MS IntelliMouse */
        {200, 200, 80}, /* Explorer, QEMU IMEX */
        {200, 100, 80}, /* wheel clones, QEMU IMPS/2 */
    };
    for (int i = 0; i < 3; i++) {
        int ok = 1;
        for (int j = 0; j < 3; j++) {
            if (cmd_ack(0xF3, 200) || cmd_ack(tries[i][j], 200)) {
                ok = 0;
                break;
            }
        }
        if (!ok) break; /* device went quiet: keep 3-byte framing */
        if (cmd_ack(0xF2, 200)) break;
        long id = read_byte(200);
        if (id == 0x03 || id == 0x04) return LNXRM_MOUSE_PKT_WHEEL;
    }
    return LNXRM_MOUSE_PKT_MIN;
}

/* Full device init.  Returns the negotiated packet size, or -1. */
static int mouse_init(void)
{
    drain();

    if (kps2_write(ROLE, 0xFF) < 0) return -1; /* reset */
    if (read_byte(1000) != 0xFA) return -1;
    if (read_byte(1000) != 0xAA) return -1; /* self-test passed */
    if (read_byte(1000) != 0x00) return -1; /* device id */

    if (cmd_ack(0xF6, 500)) return -1; /* defaults */
    int bytes = probe_wheel();
    if (cmd_ack(0xF4, 500)) return -1; /* streaming on */
    return bytes;
}

/* The broker serializes initialization between the two PS/2 modules:
 * -EAGAIN means the other device is still resetting/probing. */
static int claim_retry(void)
{
    for (int i = 0; i < 300; i++) {
        long rc = kps2_claim(ROLE);
        if (rc == 0) return 0;
        if (rc != LNXRM_EAGAIN) return (int)rc;
        ksleep_ms(10, 0);
    }
    return LNXRM_EBUSY;
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    long fd = kdipc_open(LNXRM_MOUSE_CHANNEL, 0);
    if (fd < 0) {
        xputs("ps2-mouse.km: no dipc channel \"" LNXRM_MOUSE_CHANNEL "\"\n");
        return 1;
    }

    int rc = claim_retry();
    if (rc != 0) {
        xputs("ps2-mouse.km: cannot claim the aux port\n");
        kclose((int)fd);
        return 1;
    }

    int bytes = mouse_init();
    if (bytes < 0) {
        xputs("ps2-mouse.km: aux init failed, kernel fallback kept\n");
        kps2_release(ROLE);
        kclose((int)fd);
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

    /* Init is done: unmask IRQ12 and let IRQ12 mirror raw bytes here. */
    if (kps2_irq(ROLE, 1) < 0) {
        kps2_release(ROLE);
        kclose((int)fd);
        return 1;
    }

    char buf[64];
    for (;;) {
        long n = kdipc_recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (n == LNXRM_EINTR) continue;
            break;
        }
        for (long i = 0; i < n; i++) {
            struct lnxrm_mouse_packet p;
            if (lnxrm_mouse_decode(&dec, (unsigned char)buf[i], &p) > 0) {
                if (kdipc_send((int)fd, &p, sizeof p, 0) < 0) {
                    kclose((int)fd);
                    return 1;
                }
            }
        }
    }

    kclose((int)fd);
    return 0;
}
