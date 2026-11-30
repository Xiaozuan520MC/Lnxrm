// SPDX-License-Identifier: Apache-2.0

/* ps2-keyboard.km -- the ring3 PS/2 keyboard driver (S4.3).
 *
 * An ordinary ET_DYN ELF in /mod: init spawns it as root, and nothing in
 * the kernel links against or waits for it.
 *
 * It owns the device side: 0xF6 defaults, 0xF3 0x00 typematic, 0xF4
 * streaming, and the 0xED lock LEDs whenever the shared decoder toggles
 * caps/num/scroll.  The Set-1 state machine is the same
 * lnxrm_kbd_decode_ex() the kernel fallback compiles.
 *
 * ps2_claim(LNXRM_PS2_KBD) masks IRQ1 and makes this process the owner;
 * ps2_read polls the init ACKs, ps2_write sends 0x60 bytes, and ps2_irq(1)
 * unmasks IRQ1 and starts the raw-byte channel.  The module then blocks in
 * kdipc_recv(LNXRM_KBD_CHANNEL), decodes every byte, and sends one 4-byte
 * lnxrm_kbd_report per produced key back through the sink -- exactly where
 * the kernel's own decode would have put it.
 *
 * Every init step is bounded: on failure the process releases the role
 * (the broker restores defaults) and exits; the keyboard keeps working
 * through the kernel fallback. */
#include "ulib.h"
#include <abi/ps2-keyboard.h>

#define ROLE LNXRM_PS2_KBD

static long read_byte(int budget_ms)
{
    for (int ms = 0; ms < budget_ms; ms++) {
        for (int i = 0; i < 8; i++) {
            long v = kps2_read(ROLE);
            if (v >= 0) return v;
            if (v != LNXRM_EAGAIN) return v;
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

/* 0xED takes the LED byte (bit0 scroll, bit1 num, bit2 caps), built by the
 * shared lnxrm_kbd_led_byte() so this file never spells the bit order.
 * Best effort: a failed write only costs the LED, never the keyboard. */
static void led_sync(int led)
{
    (void)kps2_write(ROLE, 0xED);
    (void)kps2_write(ROLE, led);
}

static int keyboard_init(void)
{
    drain();
    if (cmd_ack(0xF6, 500)) return -1; /* defaults */
    if (cmd_ack(0xF3, 200)) return -1; /* typematic: next byte is the param */
    if (cmd_ack(0x00, 200)) return -1; /* 30 cps, 250 ms delay */
    if (cmd_ack(0xF4, 500)) return -1; /* streaming on */
    /* F6 turned every LED off; put the decoder's (all zero, fresh claim)
     * state back.  Best effort: the ACKs arrive in the byte stream after
     * irq(on) and decode to nothing. */
    led_sync(0);
    return 0;
}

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

    long fd = kdipc_open(LNXRM_KBD_CHANNEL, 0);
    if (fd < 0) {
        xputs("ps2-keyboard.km: no dipc channel \"" LNXRM_KBD_CHANNEL "\"\n");
        return 1;
    }

    int rc = claim_retry();
    if (rc != 0) {
        xputs("ps2-keyboard.km: cannot claim the keyboard port\n");
        kclose((int)fd);
        return 1;
    }

    if (keyboard_init() < 0) {
        xputs("ps2-keyboard.km: init failed, kernel fallback kept\n");
        kps2_release(ROLE);
        kclose((int)fd);
        return 1;
    }

    struct lnxrm_kbd_state st;
    st.shift = 0;
    st.caps = 0;
    st.ext = 0;
    st.num = 0;
    st.scroll = 0;
    st.ctrl = 0;
    st.alt = 0;
    st.gui = 0;
    st.last_pressed = 0;
    st.e1 = 0;
    st.last_key = 0;
    int led_prev = 0; /* the LED byte keyboard_init() just sent */

    if (kps2_irq(ROLE, 1) < 0) {
        kps2_release(ROLE);
        kclose((int)fd);
        return 1;
    }

    char buf[64];
    char out[256]; /* one 4-byte lnxrm_kbd_report per input byte */
    for (;;) {
        long n = kdipc_recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (n == LNXRM_EINTR) continue;
            break;
        }

        long on = 0;
        for (long i = 0; i < n; i++) {
            struct lnxrm_kbd_event ev;
            lnxrm_kbd_decode_ex(&st, (unsigned char)buf[i], &ev);
            if (!ev.ch && !ev.keycode) continue; /* nothing to report */
            /* The report's keycode field is one byte: this decoder's two
             * tables name nothing above 0x7F (see lnxrm_keys.h). */
            out[on++] = (char)ev.keycode;
            out[on++] = (char)ev.value;
            out[on++] = (char)ev.mods;
            out[on++] = ev.ch;
        }

        /* The LED command may be issued while scanning is on; its 0xFA
         * ACKs arrive in the byte stream and the decoder ignores them. */
        int led = (int)lnxrm_kbd_led_byte(&st);
        if (led != led_prev) {
            led_prev = led;
            led_sync(led_prev);
        }

        if (on == 0) continue;
        if (kdipc_send((int)fd, out, (size_t)on, 0) < 0) break;
    }

    kclose((int)fd);
    return 0;
}
