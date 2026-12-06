// SPDX-License-Identifier: Apache-2.0

/* ps2-keyboard.km -- the ring3 PS/2 keyboard driver (S4.3, Step4 POSIX).
 *
 * An ordinary ET_DYN ELF in /mod: init spawns it as root, and nothing in
 * the kernel links against or waits for it.
 *
 * It owns the device side: 0xF6 defaults, 0xF3 0x00 typematic, 0xF4
 * streaming, and the 0xED lock LEDs whenever the shared decoder toggles
 * caps/num/scroll.  The Set-1 state machine is the same
 * lnxrm_kbd_decode_ex() the kernel fallback compiles.
 *
 * The doors are now plain device files.  open("/dev/ps2-kbd") claims the
 * role (masking IRQ1); read() polls the init ACKs and later the raw byte
 * channel, write() sends 0x60 bytes, and ioctl(PS2IO_IRQ, 1) starts the
 * byte channel.  The raw bytes arrive on /dev/dipc-kbd, whose read() blocks
 * exactly like the old kdipc_recv(); each decoded key goes back through
 * write() to the same channel's sink -- exactly where the kernel's own
 * decode would have put it.
 *
 * Every init step is bounded: on failure the process closes both files
 * (close on the role releases it and the broker restores defaults) and
 * exits; the keyboard keeps working through the kernel fallback. */
#include "ulib.h"
#include <abi/ps2-keyboard.h>

#define O_RDWR 2
#define ROLE_PATH "/dev/ps2-kbd"
#define CHAN_PATH "/dev/dipc-kbd"

static long read_byte(int pfd, int budget_ms)
{
    for (int ms = 0; ms < budget_ms; ms++) {
        for (int i = 0; i < 8; i++) {
            unsigned char c;
            long r = kread(pfd, &c, 1);
            if (r == 1) return c;
            if (r != LNXRM_EAGAIN) return r;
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

/* 0xED takes the LED byte (bit0 scroll, bit1 num, bit2 caps), built by the
 * shared lnxrm_kbd_led_byte() so this file never spells the bit order.
 * Best effort: a failed write only costs the LED, never the keyboard. */
static void led_sync(int pfd, int led)
{
    unsigned char cmd = 0xED;
    unsigned char val = (unsigned char)led;
    (void)kwrite(pfd, &cmd, 1);
    (void)kwrite(pfd, &val, 1);
}

static int keyboard_init(int pfd)
{
    drain(pfd);
    if (cmd_ack(pfd, 0xF6, 500)) return -1; /* defaults */
    if (cmd_ack(pfd, 0xF3, 200)) return -1; /* typematic: next byte is the param */
    if (cmd_ack(pfd, 0x00, 200)) return -1; /* 30 cps, 250 ms delay */
    if (cmd_ack(pfd, 0xF4, 500)) return -1; /* streaming on */
    /* F6 turned every LED off; put the decoder's (all zero, fresh claim)
     * state back.  Best effort: the ACKs arrive in the byte stream after
     * irq(on) and decode to nothing. */
    led_sync(pfd, 0);
    return 0;
}

/* open() claims the role, so the broker's -EAGAIN (the other role is still
 * resetting) is retried here just as the old explicit claim loop did. */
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
        xputs("ps2-keyboard.km: no device " CHAN_PATH "\n");
        return 1;
    }

    long pfd = open_role_retry();
    if (pfd < 0) {
        xputs("ps2-keyboard.km: cannot claim the keyboard port\n");
        kclose((int)dfd);
        return 1;
    }

    if (keyboard_init((int)pfd) < 0) {
        xputs("ps2-keyboard.km: init failed, kernel fallback kept\n");
        kclose((int)pfd); /* releases the role */
        kclose((int)dfd);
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

    if (kioctl((int)pfd, LNXRM_PS2IO_IRQ, 1) < 0) {
        kclose((int)pfd);
        kclose((int)dfd);
        return 1;
    }

    char buf[64];
    char out[256]; /* one 4-byte lnxrm_kbd_report per input byte */
    for (;;) {
        long n = kread((int)dfd, buf, sizeof(buf));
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
            led_sync((int)pfd, led_prev);
        }

        if (on == 0) continue;
        if (kwrite((int)dfd, out, (size_t)on) < 0) break;
    }

    kclose((int)pfd); /* releases the role */
    kclose((int)dfd);
    return 0;
}
