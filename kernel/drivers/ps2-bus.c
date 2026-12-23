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

#define PS2_IB_BUDGET 200000u

static spinlock_t ps2_lock = SPINLOCK_INIT;
static struct task *ps2_owner[2];
static bool ps2_hold[2];
static int ps2_init_role = -1;
/* Release is in its restore sequence: block a re-claim of this role. */
static bool ps2_releasing[2];
static bool ps2_dirty[2];
/* Bytes dropped because the owner's dipc ring was full / gone. */
static volatile u32 ps2_drop[2];
static bool ps2_drop_warned[2];

/* ---- the /dev command whitelist */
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

static u8 ps2_reply_buf[2];
static bool ps2_reply_valid[2];
#define PS2_REPLY_STALL_MAX 1000u
static u32 ps2_reply_stall[2];

enum ps2_take_mode {
    PS2_TAKE_IRQ_KBD,   /* non-AUX only, and only while KBD is not held */
    PS2_TAKE_IRQ_MOUSE, /* AUX only, and only while MOUSE is not held */
    PS2_TAKE_DRAIN,     /* clear OBF; preserve a held role's reply */
    PS2_TAKE_OWNER,     /* synchronous owner: own replies are consumable */
};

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

static bool reply_take_locked(int role, u8 *b)
{
    if (!ps2_reply_valid[role]) return false;
    *b = ps2_reply_buf[role];
    ps2_reply_valid[role] = false;
    ps2_reply_stall[role] = 0; /* owner is reading again */
    return true;
}


static void route_byte_locked(int role, u8 b)
{
    if (ps2_owner[role]) {
        const char *name = role == LNXRM_PS2_KBD ? LNXRM_KBD_CHANNEL
                                                 : LNXRM_MOUSE_CHANNEL;
        if (dipc_push(name, &b, 1) != 1) {
            u32 n = __atomic_add_fetch(&ps2_drop[role], 1u, __ATOMIC_RELAXED);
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
    }
    spin_unlock_irqrestore(&ps2_lock, flags);
}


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

    spin_lock_irqsave(&ps2_lock, &flags);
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
