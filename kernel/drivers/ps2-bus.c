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

/* ps2-bus.c -- ring0 half of the user-space PS/2 drivers.  The i8042 OBF
 * holds one byte, so ring0 keeps IRQ1/IRQ12 and ports 0x60/0x64 and hands
 * each byte to the owning role's dipc ring (else the kernel fallback).
 * The /dev doors in vfs.c are the only user-facing entry; every 0x60 reader
 * goes through take_byte_locked() under ps2_lock, and only one role at a
 * time may run a command/reply. */
#include <sys/ps2.h>
#include <sys/spinlock.h>
#include <apic.h>
#include <sys/sched.h>
#include <cpu.h>
#include <sys/dipc.h>
#include <sys/klog.h>
#include <uapi/lnxrm_abi.h>
#include <uapi/ps2-keyboard.h>
#include <uapi/ps2-mouse.h>
#include <io.h>

#define PS2_DATA    0x60
#define PS2_STAT    0x64
#define PS2_ST_OBF  0x01 /* output buffer full: a byte waits in 0x60 */
#define PS2_ST_IBF  0x02 /* input buffer full: do not write yet */
#define PS2_ST_AUX  0x20 /* the waiting byte came from the aux port */

/* 200k port polls is a few milliseconds on real hardware and microseconds
 * under QEMU; the controller never legitimately needs more for IB. */
#define PS2_IB_BUDGET 200000u

static spinlock_t ps2_lock = SPINLOCK_INIT;
static struct task *ps2_owner[2];
/* Set while a role's init sequence runs: its IRQ handler must leave the
 * reply byte in OBF for ps2_read(). */
static bool ps2_hold[2];
/* Role currently allowed to run a command/reply sequence, or -1. */
static int ps2_init_role = -1;
/* Release is in its restore sequence: block a re-claim of this role. */
static bool ps2_releasing[2];
/* Restore could not run because the other role was initializing. */
static bool ps2_dirty[2];
/* Bytes dropped because the owner's dipc ring was full / gone. */
static volatile u32 ps2_drop[2];
static bool ps2_drop_warned[2];

/* ---- the /dev command whitelist ----
 *
 * A ring3 owner drives its device one byte at a time through /dev, so this
 * table is all that stands between it and the 8042: without it a write
 * could switch the AUX port (0xD4) or rewrite the controller's own
 * configuration (0x20/0x60).  Only the commands the two modules need are
 * listed; anything else is refused with -EINVAL before a byte reaches the
 * controller.  Commands that take a parameter arm `ps2_param` for the NEXT
 * byte, which is then checked by kind instead of against the table. */
enum {
    PS2_PARAM_NONE = 0,
    PS2_PARAM_ANY,
    PS2_PARAM_LED,
    PS2_PARAM_RATE,
    PS2_PARAM_RES, /* resolution: 0..3 */
};

struct ps2_cmd_rule { u8 cmd; u8 param; };

static const struct ps2_cmd_rule ps2_kbd_cmds[] = {
    {0xFF, PS2_PARAM_NONE}, /* reset: 0xFA, 0xAA, 0x00 */
    {0xF6, PS2_PARAM_NONE}, /* set defaults */
    {0xF5, PS2_PARAM_NONE}, /* disable scanning */
    {0xF4, PS2_PARAM_NONE}, /* enable scanning */
    {0xF3, PS2_PARAM_ANY},  /* typematic: next byte is rate/delay */
    {0xED, PS2_PARAM_LED},  /* LEDs: next byte is the mask */
    {0xF2, PS2_PARAM_NONE}, /* identify */
    {0xEE, PS2_PARAM_NONE}, /* echo */
};

static const struct ps2_cmd_rule ps2_mouse_cmds[] = {
    {0xFF, PS2_PARAM_NONE}, {0xF6, PS2_PARAM_NONE},
    {0xF5, PS2_PARAM_NONE}, {0xF4, PS2_PARAM_NONE},
    {0xF3, PS2_PARAM_RATE}, /* sample rate via the F3 quirk */
    {0xF0, PS2_PARAM_RATE}, /* set sample rate */
    {0xF2, PS2_PARAM_NONE}, {0xEE, PS2_PARAM_NONE},
    {0xE6, PS2_PARAM_NONE}, /* set scaling 1:1 */
    {0xE7, PS2_PARAM_NONE}, /* set scaling 2:1 */
    {0xE8, PS2_PARAM_RES},  /* set resolution: next byte is 0..3 */
    {0xE9, PS2_PARAM_NONE}, /* status request */
    {0xEB, PS2_PARAM_NONE}, /* read data */
    {0xEC, PS2_PARAM_NONE}, /* reset wrap mode */
};

static u8 ps2_param[2];

/* The ten legal samples for 0xF0 (value 0 keeps the current rate). */
static bool ps2_rate_ok(u8 b)
{
    switch (b) {
    case 0: case 1: case 2: case 3: case 5:
    case 10: case 20: case 40: case 60: case 80:
    case 100: case 200:
        return true;
    default:
        return false;
    }
}

void ps2_cmd_reset(int role)
{
    if (role == LNXRM_PS2_KBD || role == LNXRM_PS2_MOUSE)
        ps2_param[role] = PS2_PARAM_NONE;
}

bool ps2_cmd_allowed(int role, u8 byte)
{
    if (role != LNXRM_PS2_KBD && role != LNXRM_PS2_MOUSE) return false;

    if (ps2_param[role] != PS2_PARAM_NONE) {
        u8 kind = ps2_param[role];
        ps2_param[role] = PS2_PARAM_NONE; /* a bad parameter must not poison */
        if (kind == PS2_PARAM_LED) return (byte & (u8)~0x07u) == 0;
        if (kind == PS2_PARAM_RATE) return ps2_rate_ok(byte);
        if (kind == PS2_PARAM_RES) return byte <= 3;
        return true; /* PS2_PARAM_ANY */
    }

    const struct ps2_cmd_rule *t;
    size_t n;
    if (role == LNXRM_PS2_KBD) {
        t = ps2_kbd_cmds;
        n = sizeof(ps2_kbd_cmds) / sizeof(ps2_kbd_cmds[0]);
    } else {
        t = ps2_mouse_cmds;
        n = sizeof(ps2_mouse_cmds) / sizeof(ps2_mouse_cmds[0]);
    }
    for (size_t i = 0; i < n; i++) {
        if (t[i].cmd != byte) continue;
        ps2_param[role] = t[i].param;
        return true;
    }
    return false;
}

/* A held role's byte that drain pulled out of OBF.  One slot is enough:
 * OBF itself holds one byte, and drain refuses to pull another while this
 * slot is occupied, so the owner always sees replies in wire order.
 *
 * INVARIANT: ps2_hold[role] is only ever set while ps2_owner[role] is
 * non-NULL (claim sets both, release clears them together).  drain relies
 * on it: a held byte belongs to a live owner and is preserved for that
 * owner's ps2_read(), never routed into a channel that has no owner. */
static u8 ps2_reply_buf[2];
static bool ps2_reply_valid[2];
/* Defensive: how many drains in a row found the slot still full.  If an
 * owner wedges without reading, OBF would otherwise stay occupied forever
 * (one held byte stops both ports).  After this many attempts the stale
 * reply is dropped and a WARN names the role.  This is a liveness net, not
 * a correctness path: a live owner reads the slot on its next ps2_read(). */
#define PS2_REPLY_STALL_MAX 1000u
static u32 ps2_reply_stall[2];

/* Take policies.  The policy decides whether a byte may be consumed while
 * its role is held, and whether a byte of the other role is in scope. */
enum ps2_take_mode {
    PS2_TAKE_IRQ_KBD,   /* non-AUX only, and only while KBD is not held */
    PS2_TAKE_IRQ_MOUSE, /* AUX only, and only while MOUSE is not held */
    PS2_TAKE_DRAIN,     /* clear OBF; preserve a held role's reply */
    PS2_TAKE_OWNER,     /* synchronous owner: own replies are consumable */
};

/* Three-state answer: "empty" and "there is a byte but it is not mine /
 * its role is held" are different -- the latter must never be mistaken for
 * an empty OBF, or the byte can sit in OBF and stall both ports. */
enum ps2_take_result {
    PS2_TAKE_EMPTY,
    PS2_TAKE_CONSUMED,
    PS2_TAKE_HELD,
};

static bool role_ok(u64 role)
{
    return role == LNXRM_PS2_KBD || role == LNXRM_PS2_MOUSE;
}

static int byte_role(bool aux)
{
    return aux ? LNXRM_PS2_MOUSE : LNXRM_PS2_KBD;
}

static u32 role_irq(int role)
{
    return role == LNXRM_PS2_KBD ? 1 : 12;
}

static const char *role_name(int role)
{
    return role == LNXRM_PS2_KBD ? "kbd" : "mouse";
}

/* ---- port doors (callers hold ps2_lock) -------------------------------- */

static int wait_ib_locked(void)
{
    for (u32 i = 0; i < PS2_IB_BUDGET; i++)
        if (!(inb(PS2_STAT) & PS2_ST_IBF)) return 0;
    return LNXRM_EIO;
}

static int cmd_locked(u8 v)
{
    if (wait_ib_locked()) return LNXRM_EIO;
    outb(PS2_STAT, v);
    return 0;
}

static int data_locked(u8 v)
{
    if (wait_ib_locked()) return LNXRM_EIO;
    outb(PS2_DATA, v);
    return 0;
}

static int write_locked(int role, u8 v)
{
    if (role == LNXRM_PS2_MOUSE) {
        int rc = cmd_locked(0xD4); /* next 0x60 byte goes to the aux device */
        if (rc) return rc;
    }
    return data_locked(v);
}

/* ---- one byte, one reader --------------------------------------------- */

/* Caller holds ps2_lock.  Check and read 0x60 in the same critical section
 * so the IRQ stubs, the release drain and a synchronous read can never
 * double-read an OBF slot.
 *
 * PS2_TAKE_DRAIN is the only mode that may pull a held role's byte out of
 * OBF: it stores it in ps2_reply_buf[role] instead of routing it, so the
 * owner's synchronous ps2_read() still sees the reply in wire order.  If
 * that slot is already full, the byte is left in OBF (PS2_TAKE_HELD) and
 * the owner catches up on its next read.  This is what stops one held
 * byte from stalling both ports while still never handing an init ACK to
 * the event ring. */
static enum ps2_take_result take_byte_locked(int mode, u8 *b, bool *aux,
                                             bool *buffered)
{
    *buffered = false;

    u8 st = inb(PS2_STAT);
    if (!(st & PS2_ST_OBF)) return PS2_TAKE_EMPTY;

    bool a = (st & PS2_ST_AUX) != 0;
    int role = byte_role(a);

    if (ps2_hold[role] && mode != PS2_TAKE_OWNER) {
        if (mode == PS2_TAKE_DRAIN && !ps2_reply_valid[role]) {
            ps2_reply_buf[role] = inb(PS2_DATA);
            ps2_reply_valid[role] = true;
            *buffered = true;
            return PS2_TAKE_CONSUMED;
        }
        return PS2_TAKE_HELD;
    }

    switch (mode) {
    case PS2_TAKE_IRQ_KBD:
        if (a) return PS2_TAKE_HELD; /* AUX byte: not this reader's */
        break;
    case PS2_TAKE_IRQ_MOUSE:
        if (!a) return PS2_TAKE_HELD; /* keyboard byte: not this reader's */
        break;
    case PS2_TAKE_DRAIN:
    case PS2_TAKE_OWNER:
        break;
    }

    *b = inb(PS2_DATA);
    *aux = a;
    return PS2_TAKE_CONSUMED;
}

/* Caller holds ps2_lock.  A reply drain already pulled out of OBF for a
 * held role, in wire order ahead of whatever is still in OBF. */
static bool reply_take_locked(int role, u8 *b)
{
    if (!ps2_reply_valid[role]) return false;
    *b = ps2_reply_buf[role];
    ps2_reply_valid[role] = false;
    ps2_reply_stall[role] = 0; /* owner is reading again */
    return true;
}

/* ---- routing ----------------------------------------------------------- */

/* Caller holds ps2_lock.  An owned role gets the byte through its dipc
 * ring even before the module called irq(on); no owner means the kernel
 * fallback.  A full/gone ring drops and counts -- never fall back, which
 * would split one device's stream between two decoders. */
static void route_byte_locked(int role, u8 b)
{
    if (ps2_owner[role]) {
        const char *name = role == LNXRM_PS2_KBD ? LNXRM_KBD_CHANNEL
                                                 : LNXRM_MOUSE_CHANNEL;
        if (dipc_push(name, &b, 1) != 1) {
            u32 n = __atomic_add_fetch(&ps2_drop[role], 1u, __ATOMIC_RELAXED);
            /* Report the first burst immediately; release reports the rest
             * and clears the counter.  A long-running driver that fills its
             * ring must not lose bytes silently until it exits. */
            if (n >= 32 && !ps2_drop_warned[role]) {
                ps2_drop_warned[role] = true;
                klogf(LOG_WARN, "[ps2] %s dropped %u bytes\n",
                      role_name(role), n);
            }
        }
        return;
    }
    if (role == LNXRM_PS2_KBD)
        kbd_process_sc(b);
    else
        ms_feed_byte(b);
}

/* Take whatever sits in OBF after an IRQ mask window.  The edge that
 * announced it may have been consumed while the handler was returning
 * early, so the byte would otherwise wait forever.  Held roles keep their
 * bytes in OBF for their own synchronous reader. */
static void drain_pending(void)
{
    u64 flags;
    spin_lock_irqsave(&ps2_lock, &flags);
    for (int i = 0; i < 64; i++) {
        u8 b;
        bool aux, buffered;
        enum ps2_take_result r =
            take_byte_locked(PS2_TAKE_DRAIN, &b, &aux, &buffered);
        if (r == PS2_TAKE_EMPTY) break;
        if (r == PS2_TAKE_HELD) {
            /* The reply slot is full: OBF's byte waits for the held owner.
             * A live owner clears the slot on its next ps2_read(), after
             * which a later drain can take this byte.  If it never does,
             * drop the stale slot after PS2_REPLY_STALL_MAX drains so one
             * wedged driver cannot pin OBF and stall both ports. */
            u8 st = inb(PS2_STAT);
            int held = (st & PS2_ST_AUX) ? LNXRM_PS2_MOUSE : LNXRM_PS2_KBD;
            if (++ps2_reply_stall[held] >= PS2_REPLY_STALL_MAX) {
                ps2_reply_stall[held] = 0;
                ps2_reply_valid[held] = false;
                klogf(LOG_WARN, "[ps2] %s stale init reply dropped\n",
                      role_name(held));
                continue;
            }
            break;
        }
        if (!buffered) route_byte_locked(byte_role(aux), b);
        /* buffered: a held role's reply is now waiting for its ps2_read() */
    }
    spin_unlock_irqrestore(&ps2_lock, flags);
}

/* ---- fallback restore on release -------------------------------------- */

/* Mouse reset answers 0xFA, 0xAA, 0x00.  A single stray 0x00 is not the
 * device ID; only the third step of that sequence ends the wait.  A
 * keyboard byte that arrives meanwhile is routed, not swallowed. */
static bool mouse_reset_replies(void)
{
    int stage = 0; /* 0: wait 0xFA, 1: wait 0xAA, 2: wait 0x00 */
    for (u32 i = 0; i < PS2_IB_BUDGET; i++) {
        u64 flags;
        u8 b;
        bool aux = true; /* a buffered reply for MOUSE is always an AUX byte */
        bool buffered, got;
        spin_lock_irqsave(&ps2_lock, &flags);
        got = reply_take_locked(LNXRM_PS2_MOUSE, &b);
        if (!got) {
            enum ps2_take_result r =
                take_byte_locked(PS2_TAKE_OWNER, &b, &aux, &buffered);
            got = (r == PS2_TAKE_CONSUMED);
        }
        if (got) {
            if (!aux) {
                route_byte_locked(LNXRM_PS2_KBD, b);
            } else if (stage == 0 && b == 0xFA) {
                stage = 1;
            } else if (stage == 1 && b == 0xAA) {
                stage = 2;
            } else if (stage == 2 && b == 0x00) {
                spin_unlock_irqrestore(&ps2_lock, flags);
                return true;
            } else if (b == 0xFE) {
                stage = 0; /* resend: start the sequence over */
            }
        }
        spin_unlock_irqrestore(&ps2_lock, flags);
    }
    return false;
}

/* Re-enable the kernel's plain device state: defaults + streaming.  The
 * mouse also gets a reset so an IntelliMouse wheel mode negotiated by the
 * module cannot outlive it (the kernel fallback only speaks 3-byte
 * packets).  Port errors are ignored: a missing device must not make a
 * dying process hang. */
static void restore_role(int role)
{
    u64 flags;

    if (role == LNXRM_PS2_KBD) {
        spin_lock_irqsave(&ps2_lock, &flags);
        (void)data_locked(0xF6);
        (void)data_locked(0xF4);
        spin_unlock_irqrestore(&ps2_lock, flags);
        return;
    }

    spin_lock_irqsave(&ps2_lock, &flags);
    (void)cmd_locked(0xD4);
    (void)data_locked(0xFF);
    spin_unlock_irqrestore(&ps2_lock, flags);

    if (!mouse_reset_replies())
        klogf(LOG_WARN, "[ps2] mouse reset replies incomplete\n");

    spin_lock_irqsave(&ps2_lock, &flags);
    (void)cmd_locked(0xD4);
    (void)data_locked(0xF6);
    (void)cmd_locked(0xD4);
    (void)data_locked(0xF4);
    spin_unlock_irqrestore(&ps2_lock, flags);
}

/* ---- release ----------------------------------------------------------- */

static long release_role(int role, struct task *t)
{
    u64 flags;
    bool owned, do_restore = false;

    spin_lock_irqsave(&ps2_lock, &flags);
    owned = ps2_owner[role] == t;
    if (owned) {
        ps2_releasing[role] = true; /* block a re-claim of this role */
        ps2_hold[role] = true;      /* keep IRQ handlers out of the sequence */
        if (ps2_init_role < 0 || ps2_init_role == role) {
            ps2_init_role = role;   /* take/keep the gate for our restore */
            do_restore = true;
            ps2_dirty[role] = false;
        } else {
            /* The other role is in its reset/probe sequence.  Running ours
             * now would interleave two command streams on one controller;
             * leave the device as-is and let the next claim restore it. */
            ps2_dirty[role] = true;
        }
    }
    spin_unlock_irqrestore(&ps2_lock, flags);
    if (!owned) return LNXRM_EACCES;

    ioapic_mask_irq(role_irq(role));
    if (do_restore)
        restore_role(role);
    else
        klogf(LOG_WARN, "[ps2] %s restore deferred (other role initializing)\n",
              role_name(role));

    if (role == LNXRM_PS2_KBD)
        kbd_reset_state();
    else
        mouse_reset_state();

    /* Hand the role back only now: ps2_releasing marked it unreachable for
     * the whole restore sequence. */
    spin_lock_irqsave(&ps2_lock, &flags);
    /* A reply nobody will read dies with the owner.  Clear it before the
     * owner pointer and the hold bit so no later drain can preserve a byte
     * for a role that has no owner.  All three writes are in one critical
     * section, so the ordering guards the invariant itself. */
    ps2_reply_valid[role] = false;
    ps2_reply_stall[role] = 0;
    ps2_owner[role] = NULL;
    ps2_releasing[role] = false;
    if (ps2_init_role == role) ps2_init_role = -1;
    ps2_hold[role] = false;
    spin_unlock_irqrestore(&ps2_lock, flags);

    ioapic_unmask_irq(role_irq(role));
    drain_pending();

    u32 dropped = __atomic_load_n(&ps2_drop[role], __ATOMIC_RELAXED);
    if (dropped)
        klogf(LOG_WARN, "[ps2] %s dropped %u bytes\n", role_name(role), dropped);
    __atomic_store_n(&ps2_drop[role], 0u, __ATOMIC_RELAXED);
    ps2_drop_warned[role] = false;
    klogf(LOG_DEBUG, "[ps2] %s released\n", role_name(role));
    return 0;
}

/* ---- syscall bodies ---------------------------------------------------- */

/* The role operations take the owning task explicitly: the syscall wrappers
 * pass `current`, and the CONFIG_KTEST hooks at the bottom pass hand-built
 * fake tasks so the deferred-restore window can be driven deterministically
 * (no module can be scheduled into the middle of a ktest case). */
static long claim_role(int role, struct task *t)
{
    u64 flags;
    bool need_restore;
    spin_lock_irqsave(&ps2_lock, &flags);
    if (ps2_owner[role] == t && !ps2_releasing[role]) {
        spin_unlock_irqrestore(&ps2_lock, flags);
        return 0;
    }
    if (ps2_owner[role] || ps2_releasing[role]) {
        spin_unlock_irqrestore(&ps2_lock, flags);
        return LNXRM_EBUSY;
    }
    if (ps2_init_role >= 0 && ps2_init_role != role) {
        /* The other device's module is in its reset/probe sequence; both
         * cannot talk to the controller at once. */
        spin_unlock_irqrestore(&ps2_lock, flags);
        return LNXRM_EAGAIN;
    }
    ps2_owner[role] = t;
    ps2_init_role = role;
    ps2_hold[role] = true;
    ps2_reply_valid[role] = false; /* a previous owner's reply is dead */
    ps2_reply_stall[role] = 0;
    need_restore = ps2_dirty[role];
    ps2_dirty[role] = false;
    spin_unlock_irqrestore(&ps2_lock, flags);

    ioapic_mask_irq(role_irq(role));
    if (role == LNXRM_PS2_KBD)
        kbd_reset_state();
    else
        mouse_reset_state();

    /* Deferred restore from a release that could not run: do it now, inside
     * our own gate, before the new module starts its own sequence. */
    if (need_restore) restore_role(role);

    klogf(LOG_DEBUG, "[ps2] %s claimed by pid %u\n", role_name(role),
          t ? t->pid : 0);
    return 0;
}

static long irq_role(int role, bool on, struct task *t)
{
    u64 flags;
    spin_lock_irqsave(&ps2_lock, &flags);
    if (ps2_owner[role] != t) {
        spin_unlock_irqrestore(&ps2_lock, flags);
        return LNXRM_EACCES;
    }
    if (on) {
        /* The init sequence is over: the module is about to block in
         * dipc_recv, and the raw byte path takes over.  An init reply that
         * drain had preserved but nobody read is older than anything still
         * in OBF, so it enters the owner's ring first. */
        u8 b;
        if (reply_take_locked(role, &b))
            route_byte_locked(role, b);
        if (ps2_init_role == role) ps2_init_role = -1;
        ps2_hold[role] = false;
    } else {
        ps2_hold[role] = true;
    }
    spin_unlock_irqrestore(&ps2_lock, flags);

    if (on) {
        ioapic_unmask_irq(role_irq(role));
        drain_pending();
    } else {
        ioapic_mask_irq(role_irq(role));
    }
    return 0;
}

long sys_ps2_claim(u64 role)
{
    if (!role_ok(role)) return LNXRM_EINVAL;
    return claim_role((int)role, current);
}

long sys_ps2_release(u64 role)
{
    if (!role_ok(role)) return LNXRM_EINVAL;
    return release_role((int)role, current);
}

long sys_ps2_cmd(u64 role, u64 val)
{
    if (!role_ok(role) || val > 0xFF) return LNXRM_EINVAL;

    u64 flags;
    spin_lock_irqsave(&ps2_lock, &flags);
    if (ps2_owner[role] != current) {
        spin_unlock_irqrestore(&ps2_lock, flags);
        return LNXRM_EACCES;
    }
    int rc = cmd_locked((u8)val);
    spin_unlock_irqrestore(&ps2_lock, flags);
    return rc;
}

long sys_ps2_write(u64 role, u64 val)
{
    if (!role_ok(role) || val > 0xFF) return LNXRM_EINVAL;

    u64 flags;
    spin_lock_irqsave(&ps2_lock, &flags);
    if (ps2_owner[role] != current) {
        spin_unlock_irqrestore(&ps2_lock, flags);
        return LNXRM_EACCES;
    }
    int rc = write_locked((int)role, (u8)val);
    spin_unlock_irqrestore(&ps2_lock, flags);
    return rc;
}

long sys_ps2_read(u64 role)
{
    if (!role_ok(role)) return LNXRM_EINVAL;

    u64 flags;
    u8 b;
    bool aux, buffered;
    spin_lock_irqsave(&ps2_lock, &flags);
    if (ps2_owner[role] != current) {
        spin_unlock_irqrestore(&ps2_lock, flags);
        return LNXRM_EACCES;
    }

    /* drain may have pulled a held reply out of OBF; it is older than
     * anything still in OBF, so hand it back first. */
    if (reply_take_locked((int)role, &b)) {
        spin_unlock_irqrestore(&ps2_lock, flags);
        return b;
    }

    enum ps2_take_result r =
        take_byte_locked(PS2_TAKE_OWNER, &b, &aux, &buffered);
    if (r != PS2_TAKE_CONSUMED) {
        spin_unlock_irqrestore(&ps2_lock, flags);
        return LNXRM_EAGAIN; /* OBF empty */
    }
    if (aux == (role == LNXRM_PS2_MOUSE)) {
        spin_unlock_irqrestore(&ps2_lock, flags);
        return b; /* 0..255; 0 is a legal device byte */
    }

    /* The other device's byte: route it to that role's consumer and tell
     * the caller to poll again.  Keeping this under the lock preserves wire
     * order with the IRQ handlers. */
    route_byte_locked(byte_role(aux), b);
    spin_unlock_irqrestore(&ps2_lock, flags);
    return LNXRM_EAGAIN;
}

long sys_ps2_irq(u64 role, u64 on)
{
    if (!role_ok(role) || on > 1) return LNXRM_EINVAL;
    return irq_role((int)role, on != 0, current);
}

bool ps2_irq_pump(int role)
{
    if (role != LNXRM_PS2_KBD && role != LNXRM_PS2_MOUSE) return false;

    u64 flags;
    u8 b;
    bool aux, buffered, got = false;
    int mode = role == LNXRM_PS2_KBD ? PS2_TAKE_IRQ_KBD : PS2_TAKE_IRQ_MOUSE;

    spin_lock_irqsave(&ps2_lock, &flags);
    enum ps2_take_result r =
        take_byte_locked(mode, &b, &aux, &buffered);
    if (r == PS2_TAKE_CONSUMED) {
        route_byte_locked(byte_role(aux), b);
        got = true;
    }
    /* PS2_TAKE_HELD: the pending byte belongs to the other role or to a
     * role still in its claim window.  It stays in OBF for its IRQ/owner;
     * that role's IRQ12/IRQ1 or ps2_read() takes it.  While its IRQ is
     * masked this IRQ may run once more and do nothing -- a short window,
     * ended by that role's irq(on) or read. */
    spin_unlock_irqrestore(&ps2_lock, flags);
    return got;
}

void ps2_task_exit(struct task *t)
{
    if (!t) return;
    for (int role = 0; role < 2; role++) {
        if (ps2_owner[role] == t)
            (void)release_role(role, t);
    }
}

#ifdef CONFIG_KTEST
/* Deterministic deferred-restore window for ktest: the same bodies the
 * syscalls run, with the owner supplied by the caller.  No userland module
 * exists at KTEST_LATE, so a fake task is the only way to hold one role's
 * init gate open while the other releases. */
long ps2_ktest_claim(int role, struct task *t)
{
    if (!role_ok((u64)role) || !t) return LNXRM_EINVAL;
    return claim_role(role, t);
}

long ps2_ktest_irq(int role, int on, struct task *t)
{
    if (!role_ok((u64)role) || !t) return LNXRM_EINVAL;
    return irq_role(role, on != 0, t);
}

long ps2_ktest_release(int role, struct task *t)
{
    if (!role_ok((u64)role) || !t) return LNXRM_EINVAL;
    return release_role(role, t);
}

int ps2_ktest_init_role(void)
{
    return ps2_init_role;
}

int ps2_ktest_dirty(int role)
{
    return role_ok((u64)role) ? (int)ps2_dirty[role] : -1;
}
#endif
