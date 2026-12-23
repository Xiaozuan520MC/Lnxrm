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

#include <types.h>
#include <io.h>
#include <console.h>
#include <cpu.h>
#include <sys/input.h>
#include <apic.h>
#include <sys/spinlock.h>
#include <sys/dipc.h>
#include <sys/ps2.h>
#include <uapi/lnxrm_abi.h>
#include <uapi/ps2-mouse.h>

#define MS_DATA   0x60
#define MS_STATUS 0x64
#define ST_OBF    0x01 /* output buffer holds a byte for us */
#define ST_AUX    0x20 /* ...and it came from the aux (mouse) port */

#define MSR_SZ 64

static struct lnxrm_mouse_dec ms_dec = {{0}, 0, LNXRM_MOUSE_PKT_MIN};

struct ms_event {
    int dx, dy;
    u32 buttons;
    int wheel;
};

static struct ms_event msring[MSR_SZ];
static volatile u32 ms_r, ms_w;
static volatile u32 ms_packets, ms_moved, ms_resyncs, ms_dropped;
static volatile u32 ms_inited;
static spinlock_t ms_lock = SPINLOCK_INIT;

static u32 ms_count(volatile u32 *c)
{
    return __atomic_load_n(c, __ATOMIC_RELAXED);
}

u32 ms_pending(void)
{
    u32 r = __atomic_load_n(&ms_r, __ATOMIC_SEQ_CST);
    u32 w = __atomic_load_n(&ms_w, __ATOMIC_SEQ_CST);
    return (w - r) % MSR_SZ;
}

int ms_bytes_per_packet(void)
{
    return ms_dec.bytes;
}

void ms_set_packet_bytes(int n) /* ktest framing control; init sets it once */
{
    if (n == LNXRM_MOUSE_PKT_MIN || n == LNXRM_MOUSE_PKT_WHEEL) ms_dec.bytes = n;
}

static void ms_push(int dx, int dy, u32 buttons, int wheel)
{
    u64 flags;
    spin_lock_irqsave(&ms_lock, &flags);
    u32 w = ms_w, r = __atomic_load_n(&ms_r, __ATOMIC_SEQ_CST);
    if ((w + 1) % MSR_SZ == r) {
        __atomic_add_fetch(&ms_dropped, 1u, __ATOMIC_RELAXED);
        spin_unlock_irqrestore(&ms_lock, flags);
        return;
    }
    msring[w].dx = dx;
    msring[w].dy = dy;
    msring[w].buttons = buttons;
    msring[w].wheel = wheel;
    __atomic_store_n(&ms_w, (w + 1) % MSR_SZ, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&ms_packets, 1u, __ATOMIC_RELAXED);
    if (dx || dy) __atomic_add_fetch(&ms_moved, 1u, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&ms_lock, flags);
}

static void ms_feed_packet(int dx, int dy, u32 buttons, int wheel)
{
    ms_push(dx, dy, buttons, wheel);
    input_push_mouse(dx, dy, buttons, wheel);
}

void mouse_reset_state(void)
{
    ms_dec.pkt[0] = 0;
    ms_dec.pkt[1] = 0;
    ms_dec.pkt[2] = 0;
    ms_dec.pkt[3] = 0;
    ms_dec.n = 0;
    ms_dec.bytes = LNXRM_MOUSE_PKT_MIN;
}

void ms_feed_byte(u8 b)
{
    u64 flags;
    spin_lock_irqsave(&ms_lock, &flags);
    struct lnxrm_mouse_packet p;
    int rc = lnxrm_mouse_decode(&ms_dec, b, &p);
    if (rc == 0) {
        spin_unlock_irqrestore(&ms_lock, flags);
        return;
    }
    if (rc < 0) {
        __atomic_add_fetch(&ms_resyncs, 1u, __ATOMIC_RELAXED);
        spin_unlock_irqrestore(&ms_lock, flags);
        return;
    }
    spin_unlock_irqrestore(&ms_lock, flags);
    ms_feed_packet(p.dx, p.dy, p.buttons, p.wheel);
}

static long mouse_sink(const u8 *buf, u32 len)
{
    if (len != sizeof(struct lnxrm_mouse_packet)) return LNXRM_EINVAL;
    struct lnxrm_mouse_packet p;
    memcpy(&p, buf, sizeof p); /* buf is a byte array: align before reading */
    ms_feed_packet(p.dx, p.dy, p.buttons, p.wheel);
    return 1; /* one packet fed, like input_pop's one-event answer */
}

long mouse_pop(struct lnxrm_mouse_state *out)
{
    u64 flags;
    spin_lock_irqsave(&ms_lock, &flags);
    u32 r = ms_r, w = __atomic_load_n(&ms_w, __ATOMIC_SEQ_CST);
    if (r == w) {
        spin_unlock_irqrestore(&ms_lock, flags);
        return -1;
    }
    struct ms_event e = msring[r];
    __atomic_store_n(&ms_r, (r + 1) % MSR_SZ, __ATOMIC_SEQ_CST);
    spin_unlock_irqrestore(&ms_lock, flags);
    out->dx = e.dx;
    out->dy = e.dy;
    out->buttons = e.buttons;
    out->wheel = e.wheel;
    return 0;
}

void ms_stats(struct lnxrm_mouse_info *m)
{
    if (!m) return;
    m->pending = ms_pending();
    m->capacity = MSR_SZ - 1;
    m->packets_total = ms_count(&ms_packets);
    m->moved_total = ms_count(&ms_moved);
    m->resyncs = ms_count(&ms_resyncs);
    m->dropped = ms_count(&ms_dropped);
    m->inited = ms_count(&ms_inited);
}


static int aux_read(u32 budget, u8 *out)
{
    while (budget--) {
        u8 st = inb(MS_STATUS);
        if (!(st & ST_OBF)) continue;
        if (!(st & ST_AUX)) {
            (void)inb(MS_DATA); /* kbd byte: ours is the other port */
            continue;
        }
            *out = inb(MS_DATA);
        return 0;
    }
    return -1;
}

static void i8042_flush(void)
{
    for (int i = 0; i < 128; i++) {
        if (!(inb(MS_STATUS) & ST_OBF)) break;
        (void)inb(MS_DATA);
    }
}

static void i8042_cmd(u8 cmd)
{
    while (inb(MS_STATUS) & 2) {}
    outb(MS_STATUS, cmd);
}

static void i8042_write(u8 v)
{
    while (inb(MS_STATUS) & 2) {}
    outb(MS_DATA, v);
}

static void aux_cmd(u8 b) /* 0xD4 prefix: to the aux device */
{
    i8042_cmd(0xD4);
    i8042_write(b);
}

static int aux_ack(u8 port_reply, u32 budget)
{
    u8 r;
    return aux_read(budget, &r) == 0 && r == port_reply ? 0 : -1;
}

static int i8042_read_any(u32 budget, u8 *out)
{
    while (budget--) {
        u8 st = inb(MS_STATUS);
        if (st & ST_OBF) {
            *out = inb(MS_DATA);
            return 0;
        }
    }
    return -1;
}

#define ACK_BUDGET_FAST 200000u  /* FA replies */
#define ACK_BUDGET_SLOW 1000000u /* 0xFF reset: real mice burn ~0.75 s */

static void mouse_irq_handler(struct intr_frame *f)
{
    (void)f;
    for (int i = 0; i < 32; i++)
        if (!ps2_irq_pump(LNXRM_PS2_MOUSE)) break;
}

void ps2_mouse_init(void)
{
    mouse_reset_state();
    i8042_flush();
    i8042_cmd(0xA8); /* enable the aux port */

    i8042_cmd(0x20);
    u8 r;
    u32 cfg = 0;
    int got = i8042_read_any(ACK_BUDGET_FAST, &r);
    if (got == 0) cfg = r; /* read failure keeps whatever the ROM left */
    i8042_cmd(0x60);
    i8042_write((u8)((cfg | 0x02) & ~0x20));

    aux_cmd(0xFF);
    if (aux_ack(0xFA, ACK_BUDGET_SLOW) || aux_ack(0xAA, ACK_BUDGET_SLOW) ||
        aux_ack(0x00, ACK_BUDGET_FAST))
        goto fail;

    aux_cmd(0xF6); /* sane defaults */
    if (aux_ack(0xFA, ACK_BUDGET_FAST)) goto fail;

    aux_cmd(0xF4); /* enable streaming: packets may start any moment */
    if (aux_ack(0xFA, ACK_BUDGET_FAST)) goto fail;

    ioapic_set_irq(12, 44, 0);
    ioapic_unmask_irq(12);
    irq_install(12, mouse_irq_handler);
    irq_set_name(12, "i8042");

    __atomic_store_n(&ms_inited, 1u, __ATOMIC_RELAXED);
    kprintf("[mouse] PS/2 aux ready, IRQ12 -> vector 44, 3-byte fallback\n");
    return;

fail:
    i8042_cmd(0xA7); /* disable aux: dead port stays quiet */
    kprintf("[mouse] no aux device, IRQ12 left down\n");
}

void mouse_decode_init(void)
{
    int rc = dipc_create(LNXRM_MOUSE_CHANNEL, mouse_sink);
    if (rc == 0) {
        kprintf("[mouse] raw bytes available on dipc \"%s\"\n", LNXRM_MOUSE_CHANNEL);
    } else {
        kprintf("[mouse] channel \"%s\" not created (%d) -- mouse stays kernel-only\n",
                LNXRM_MOUSE_CHANNEL, rc);
    }
}
