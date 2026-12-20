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

/* /dev/input0 surface: the unified queue through a real descriptor (open gate,
 * read/ioctl pointer checks, error codes).  Nothing feeds the queue on a
 * headless boot and link order with t_kbd/t_mouse is not fixed, so every case
 * snapshots the counters and restores exactly what it took: foreign events
 * drained, console and aux rings returned empty, shift/caps state untouched. */
#include <sys/ktest.h>
#include <console.h>
#include <mm/mm.h>
#include <sys/sched.h>
#include <cpu.h>
#include <sys/input.h>
#include <sys/ps2.h>
#include <sys/vfs.h>
#include <uapi/lnxrm_abi.h>
#include <uapi/lnxrm_keys.h>
#include <uapi/ps2-keyboard.h>

#define EVT_VA   (USER_BASE + 0xF000) /* nobody else in ktest/ maps this */
#define EV_VA    (EVT_VA + 0x40)      /* one-event receiver */
#define EINFO_VA (EVT_VA + 0x80)      /* input_info receiver */
#define KINJ_VA  (EVT_VA + 0xC0)      /* kbd_inject scratch */
#define BAD_VA   (USER_BASE + 0xC000) /* kept unmapped for EFAULT probes */

/* scancode set 1 constants, the decode path's own (see isr.c) */
#define SC_A_MAKE     0x1E
#define SC_LSHIFT     0x2A
#define SC_CAPSLOCK   0x3A
#define SC_NUMLOCK    0x45
#define SC_SCROLLLOCK 0x46
#define SC_BREAK(sc) ((u8)((sc) | 0x80))

static void uput(u64 va, const void *src, size_t n)
{
    u64 ac = smap_enter();
    memcpy((void *)va, src, n);
    smap_leave(ac);
}

static void uget(void *dst, u64 va, size_t n)
{
    u64 ac = smap_enter();
    memcpy(dst, (const void *)va, n);
    smap_leave(ac);
}

/* /dev/input0 opened once for the whole file: every case below speaks to
 * the same queue, and KTEST_LATE has no userland to share it with. */
static long g_infd = -1;

static long in_fd(void)
{
    if (g_infd < 0) g_infd = sys_open("/dev/input0", O_RDWR);
    return g_infd;
}

static long in_pop_at(u64 va)
{
    return sys_read((int)in_fd(), (void *)va, sizeof(struct lnxrm_input_event));
}

/* success is normalised to 1 ("one event"), so the assertions keep
 * reading the same way */
static long in_pop(void)
{
    long r = in_pop_at(EV_VA);
    return r == (long)sizeof(struct lnxrm_input_event) ? 1 : r;
}

static long in_info(u64 va)
{
    return sys_ioctl((int)in_fd(), LNXRM_INPUTIO_INFO, va);
}

static long kbd_inject_dev(u64 va, size_t n)
{
    char buf[256];
    if (n > sizeof(buf)) n = sizeof(buf);
    uget(buf, va, n);
    return kbd_inject_bytes(buf, (u32)n);
}

static u64 page_map(void)
{
    u64 pa = pmm_alloc();
    /* K_ASSERT's bare `return` cannot leave a value in a u64 function, so
     * the two invariants here speak to the check functions directly; a
     * failure already made the case unrecoverable (return 0 -> the first
     * use panics), and the normal path is what any reader needs to know. */
    if (!ktest_check(!!(pa != 0), __FILE__, __LINE__, "pa != 0")) return 0;
    ktest_check_eq(vmm_map_user(current->mm->pml4, EVT_VA, pa, true, true, false),
                   0, __FILE__, __LINE__, "vmm_map_user(EVT_VA)", "0");
    return pa;
}

static void page_unmap(u64 pa)
{
    K_EXPECT_EQ(vmm_unmap_user(current->mm->pml4, EVT_VA), pa);
    pmm_free(pa);
    K_EXPECT_EQ(vmm_translate_in(current->mm->pml4, EVT_VA), 0);
}

/* Empty the queue on the kernel side and account for everything that
 * stood in it: every event carried a real type, a strictly-rising seq
 * and a zero tail, no matter which case (or neighbour file) pushed it. */
static u32 evq_drain(void)
{
    struct lnxrm_input_event e;
    u32 n = 0, last = 0;
    bool first = true;
    while (input_event_pop(&e) == 0) {
        if (!first) K_EXPECT(e.seq > last);
        K_EXPECT(e.type != INPUT_EV_NONE && e.type <= INPUT_EV_KEYCODE);
        /* mods: KEY (shift/caps recipe) and KEYCODE (full state) only */
        K_EXPECT(e.flags == 0 || e.type == INPUT_EV_KEY ||
                 e.type == INPUT_EV_KEYCODE);
        K_EXPECT_EQ(e.resv, 0u);
        last = e.seq;
        first = false;
        n++;
    }
    return n;
}

static void test_input_syscall_surface(void)
{
    u64 pa = page_map();
    u8 page[256]; /* kernel stack: a pointer the user-range check refuses */

    /* drain everything first, so "empty" is a fact, not a hope */
    u32 before = input_event_pending();
    K_EXPECT_EQ(evq_drain(), before);
    K_EXPECT_EQ(input_event_pending(), 0);

    /* empty answers: EAGAIN to a good receiver, EFAULT to every bad
     * pointer even with nothing to pop -- validation is atomic with the
     * attempt, exactly mouse_get's shape.  (The -13 gate answer belongs
     * to userland/systest; ktest tasks hold CAP_SYS_ADMIN and get through.) */
    K_EXPECT_EQ(in_pop(), LNXRM_EAGAIN);
    K_EXPECT_EQ(in_pop_at(0), LNXRM_EFAULT);
    K_EXPECT_EQ(in_pop_at(0xdeadbeef), LNXRM_EFAULT);
    K_EXPECT_EQ(in_pop_at((u64)page), LNXRM_EFAULT);
    K_EXPECT_EQ(in_pop_at(0x8000000000000000ULL),
                LNXRM_EFAULT);
    K_EXPECT_EQ(in_pop_at(BAD_VA), LNXRM_EFAULT);
    K_EXPECT_EQ(in_pop_at(EVT_VA + 0xFFF),
                LNXRM_EFAULT); /* 24 bytes straddle into the unmapped page */

    /* the round trip: 1 means "one event", and the 24 bytes arrive whole
     * -- fields intact, seq assigned by the queue, resv always 0 */
    struct lnxrm_input_event in = {.type = INPUT_EV_KEY,
                                   .a = 'q',
                                   .flags = INPUT_MOD_SHIFT};
    input_inject(&in, 1);
    K_EXPECT_EQ(input_event_pending(), 1u);
    K_EXPECT_EQ(in_pop(), 1);
    struct lnxrm_input_event e = {0};
    uget(&e, EV_VA, sizeof(e));
    K_EXPECT_EQ(e.type, INPUT_EV_KEY);
    K_EXPECT_EQ(e.a, 'q');
    K_EXPECT_EQ(e.b, 0);
    K_EXPECT_EQ(e.flags, (u32)INPUT_MOD_SHIFT);
    K_EXPECT(e.seq != 0);
    K_EXPECT_EQ(e.resv, 0u);
    K_EXPECT_EQ(in_pop(), LNXRM_EAGAIN);
    K_EXPECT_EQ(input_event_pending(), 0u); /* single-shot, honestly empty */

    /* input_info: the open reader's shape and its own EFAULT sweep */
    struct lnxrm_input_info ii = {0};
    K_EXPECT_EQ(in_info(EINFO_VA), 0);
    uget(&ii, EINFO_VA, sizeof(ii));
    K_EXPECT_EQ((long)ii.capacity, 63);
    K_EXPECT_EQ((long)ii.pending, 0);
    K_EXPECT(ii.dropped <= ii.pushed_total);
    K_EXPECT_EQ((long)(ii.keys + ii.rel + ii.btn + ii.wheel),
                (long)ii.pushed_total); /* every event counted by its type */
    K_EXPECT_EQ(in_info(0), LNXRM_EFAULT);
    K_EXPECT_EQ(in_info((u64)page), LNXRM_EFAULT);
    K_EXPECT_EQ(in_info(0x8000000000000000ULL),
                LNXRM_EFAULT);
    K_EXPECT_EQ(in_info(BAD_VA), LNXRM_EFAULT);
    K_EXPECT_EQ(in_info(EVT_VA + 0xFFF),
                LNXRM_EFAULT); /* 32 bytes straddle the page edge */

    /* teardown: exactly the frame we mapped, queue left as found */
    page_unmap(pa);
    K_EXPECT_EQ(input_event_pending(), 0);
    K_EXPECT_EQ(evq_drain(), 0);
}

static void test_input_keyboard_events(void)
{
    struct lnxrm_kbd_info c0, c1;
    struct lnxrm_input_info s0, s1, mid;
    u64 pa = page_map();
    struct lnxrm_input_event e;
    u32 last_seq = 0;
    bool seen = false;

    u32 kc_events = 0;

/* Pop events until the next KEY, accounting for the KEYCODE records that
 * now interleave with it (the dedicated case below checks their payload).
 * Every popped event still answers the seq/type invariants. */
#define POP_KEY_EVT(ch, want_flags)                                            \
    do {                                                                       \
        for (;;) {                                                             \
            K_ASSERT_EQ(in_pop(), 1);         \
            uget(&e, EV_VA, sizeof(e));                                        \
            K_EXPECT(e.type == INPUT_EV_KEY || e.type == INPUT_EV_KEYCODE);    \
            if (seen) K_EXPECT(e.seq > last_seq);                              \
            last_seq = e.seq;                                                  \
            seen = true;                                                       \
            if (e.type == INPUT_EV_KEYCODE) {                                  \
                K_EXPECT(e.b >= 0 && e.b <= 2); /* release/press/repeat */     \
                kc_events++;                                                   \
                continue;                                                      \
            }                                                                  \
            break;                                                             \
        }                                                                      \
        K_EXPECT_EQ(e.a, (long)(ch));                                          \
        K_EXPECT_EQ(e.flags, (u32)(want_flags));                               \
        K_EXPECT_EQ(e.b, 0);                                                   \
        K_EXPECT_EQ(e.resv, 0u);                                               \
    } while (0)

    K_ASSERT_EQ((long)kbd_pending(), 0); /* the ring we borrow starts empty */
    u32 q0 = input_event_pending();
    K_EXPECT_EQ(evq_drain(), q0);

    kbd_stats(&c0);
    input_event_stats(&s0);

    /* a modifier down is control state: nothing for the console and no KEY
     * event (the KEYCODE that does follow is consumed by the next pop) */
    kbd_inject_scancode(SC_LSHIFT);
    K_EXPECT_EQ((long)kbd_pending(), 0);

    /* 'a' with shift held: the console sees the transformed character and
     * the queue sees it with the recipe behind it */
    kbd_inject_scancode(SC_A_MAKE);
    K_EXPECT_EQ(kbd_get_byte(), 'A');
    POP_KEY_EVT('A', INPUT_MOD_SHIFT);

    /* break codes produce no KEY (their KEYCODE release is consumed too) */
    kbd_inject_scancode(SC_BREAK(SC_A_MAKE));
    kbd_inject_scancode(SC_BREAK(SC_LSHIFT));
    K_EXPECT_EQ((long)kbd_pending(), 0);

    /* plain 'a', shift released: no flags */
    kbd_inject_scancode(SC_A_MAKE);
    K_EXPECT_EQ(kbd_get_byte(), 'a');
    POP_KEY_EVT('a', 0);

    /* capslock: no event of its own, but the letters it rewrites carry
     * MOD_CAPS (and nothing else: shift is up) */
    kbd_inject_scancode(SC_CAPSLOCK);
    kbd_inject_scancode(SC_A_MAKE);
    K_EXPECT_EQ(kbd_get_byte(), 'A');
    POP_KEY_EVT('A', INPUT_MOD_CAPS);
    kbd_inject_scancode(SC_CAPSLOCK); /* even toggles: caps ends as it began */
    kbd_inject_scancode(SC_A_MAKE);
    K_EXPECT_EQ(kbd_get_byte(), 'a');
    POP_KEY_EVT('a', 0);
    /* that make's KEYCODE trails its KEY: take it too, so the queue is
     * empty and the count below covers every event */
    K_EXPECT_EQ(in_pop(), 1);
    uget(&e, EV_VA, sizeof(e));
    K_EXPECT_EQ(e.type, INPUT_EV_KEYCODE);
    K_EXPECT_EQ(e.a, (long)LNXRM_KEY_A);
    K_EXPECT_EQ(e.b, 1);
    kc_events++;

    /* kbd_inject 35 types console bytes and stays out of the queue --
     * synthetic terminal input is not a keystroke: only the real decode
     * path produces these */
    uput(KINJ_VA, (u8[]){'x'}, 1);
    input_event_stats(&mid);
    K_EXPECT_EQ(kbd_inject_dev(KINJ_VA, 1), 1);
    K_EXPECT_EQ(kbd_get_byte(), 'x');
    input_event_stats(&s1);
    K_EXPECT_EQ((long)s1.pushed_total, (long)mid.pushed_total);
    K_EXPECT_EQ((long)s1.pending, (long)mid.pending);
    K_EXPECT_EQ(kbd_get_byte(), LNXRM_EAGAIN);
    K_EXPECT_EQ((long)kbd_pending(), 0); /* console ring still clean */

    /* accounting: four KEY and nine KEYCODE events -- one per make/break
     * byte that names a key, plus the two capslock makes and shift's own
     * down/up (a modifier is a key now) -- nothing else, no drops, and
     * scancode injection faithfully left kbd_scans (the hardware detector)
     * exactly where it was */
    input_event_stats(&s1);
    kbd_stats(&c1);
    K_EXPECT_EQ(kc_events, 9u);
    K_EXPECT_EQ((long)s1.keys, (long)s0.keys + 4 + 9);
    K_EXPECT_EQ((long)s1.rel, (long)s0.rel);
    K_EXPECT_EQ((long)s1.btn, (long)s0.btn);
    K_EXPECT_EQ((long)s1.wheel, (long)s0.wheel);
    K_EXPECT_EQ((long)s1.pushed_total, (long)s0.pushed_total + 4 + 9);
    K_EXPECT_EQ((long)s1.dropped, (long)s0.dropped);
    K_EXPECT_EQ((long)s1.pending, 0);
    K_EXPECT_EQ((long)c1.ps2_scans, (long)c0.ps2_scans);
    K_EXPECT_EQ((long)c1.pushed_total, (long)c0.pushed_total + 5);
    K_EXPECT_EQ((long)c1.pending, 0);

#undef POP_KEY_EVT
    page_unmap(pa);
}

/* The keycode event model: one INPUT_EV_KEYCODE per byte that names a key,
 * carrying an lnxrm_keys.h number, 0 release / 1 press / 2 typematic
 * repeat, and the full modifier state.  ASCII keys keep their KEY event
 * first; arrows and modifiers produce only the keycode. */
static void test_input_keycodes(void)
{
    struct lnxrm_input_info s0, s1;
    struct lnxrm_input_event e;
    u64 pa = page_map();

    K_ASSERT_EQ((long)kbd_pending(), 0); /* the ring we borrow starts empty */
    u32 q0 = input_event_pending();
    K_EXPECT_EQ(evq_drain(), q0);
    /* Start from a resting decoder: the previous case ends with its last
     * 'a' still down (no break was ever sent for it), and the repeat
     * detector below must not read that as a typematic repeat. */
    kbd_reset_state();
    input_event_stats(&s0);

#define POP_EV(tp)                                                             \
    do {                                                                       \
        K_EXPECT_EQ(in_pop(), 1);             \
        uget(&e, EV_VA, sizeof(e));                                            \
        K_EXPECT_EQ(e.type, (tp));                                             \
        K_EXPECT_EQ(e.resv, 0u);                                               \
    } while (0)

#define POP_ASCII(ch, want_flags)                                              \
    do {                                                                       \
        POP_EV(INPUT_EV_KEY);                                                  \
        K_EXPECT_EQ(e.a, (long)(ch));                                          \
        K_EXPECT_EQ(e.b, 0);                                                   \
        K_EXPECT_EQ(e.flags, (u32)(want_flags));                               \
    } while (0)

#define POP_KC(kc, val, want_mods)                                             \
    do {                                                                       \
        POP_EV(INPUT_EV_KEYCODE);                                              \
        K_EXPECT_EQ(e.a, (long)(kc));                                          \
        K_EXPECT_EQ(e.b, (long)(val));                                         \
        K_EXPECT_EQ(e.flags, (u32)(want_mods));                                \
    } while (0)

    /* 'a': KEY then KEYCODE, value 1 */
    kbd_inject_scancode(SC_A_MAKE);
    K_EXPECT_EQ(kbd_get_byte(), 'a');
    POP_ASCII('a', 0);
    POP_KC(LNXRM_KEY_A, 1, 0);

    /* a second make with no break in between is the typematic repeat */
    kbd_inject_scancode(SC_A_MAKE);
    K_EXPECT_EQ(kbd_get_byte(), 'a');
    POP_ASCII('a', 0);
    POP_KC(LNXRM_KEY_A, 2, 0);

    kbd_inject_scancode(SC_BREAK(SC_A_MAKE));
    POP_KC(LNXRM_KEY_A, 0, 0);

    /* E0 arrow: keycode only -- no KEY and no console byte */
    kbd_inject_scancode(0xE0);
    kbd_inject_scancode(0x48);
    POP_KC(LNXRM_KEY_UP, 1, 0);
    kbd_inject_scancode(0xE0);
    kbd_inject_scancode(SC_BREAK(0x48));
    POP_KC(LNXRM_KEY_UP, 0, 0);
    K_EXPECT_EQ(kbd_get_byte(), LNXRM_EAGAIN);

    /* left shift is a key of its own; it reports the state it just set */
    kbd_inject_scancode(SC_LSHIFT);
    POP_KC(LNXRM_KEY_LEFTSHIFT, 1, INPUT_MOD_SHIFT);

    /* shift+1: ch '!', keycode KEY_1, the recipe on both events */
    kbd_inject_scancode(0x02);
    K_EXPECT_EQ(kbd_get_byte(), '!');
    POP_ASCII('!', INPUT_MOD_SHIFT);
    POP_KC(LNXRM_KEY_1, 1, INPUT_MOD_SHIFT);

    kbd_inject_scancode(SC_BREAK(0x02)); /* shift is still down on the release */
    POP_KC(LNXRM_KEY_1, 0, INPUT_MOD_SHIFT);
    kbd_inject_scancode(SC_BREAK(SC_LSHIFT)); /* now it is up */
    POP_KC(LNXRM_KEY_LEFTSHIFT, 0, 0);

    /* right ctrl is E0 1D: its own keycode, not left ctrl's */
    kbd_inject_scancode(0xE0);
    kbd_inject_scancode(0x1D);
    POP_KC(LNXRM_KEY_RIGHTCTRL, 1, INPUT_MOD_CTRL);
    kbd_inject_scancode(0xE0);
    kbd_inject_scancode(SC_BREAK(0x1D));
    POP_KC(LNXRM_KEY_RIGHTCTRL, 0, 0);

    /* Pause is E1 1D 45 E1 9D: the 1D/45 inside are not LEFTCTRL and
     * NUMLOCK, so the prefix swallows them -- no event, no latch moved */
    {
        static const u8 pause_seq[6] = {0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5};
        u8 led_before = kbd_led_state();
        for (int i = 0; i < 6; i++) kbd_inject_scancode(pause_seq[i]);
        K_EXPECT_EQ(in_pop(), LNXRM_EAGAIN);
        K_EXPECT_EQ(kbd_led_state(), led_before);
    }

    /* a wire index neither table names is silence */
    kbd_inject_scancode(0x70);
    K_EXPECT_EQ(in_pop(), LNXRM_EAGAIN);

    /* 3 KEY + 11 KEYCODE = 14, nothing else */
    input_event_stats(&s1);
    K_EXPECT_EQ((long)s1.keys, (long)s0.keys + 14);
    K_EXPECT_EQ((long)s1.pushed_total, (long)s0.pushed_total + 14);
    K_EXPECT_EQ((long)s1.dropped, (long)s0.dropped);
    K_EXPECT_EQ((long)s1.pending, 0);
    K_EXPECT_EQ((long)kbd_pending(), 0);

#undef POP_KC
#undef POP_ASCII
#undef POP_EV
    page_unmap(pa);
}

/* The 0xED LED byte -- scroll bit0, num bit1, caps bit2 -- both as the
 * shared pure function and through the real kernel decoder: the three
 * latches toggle on the make code only, and an E0-prefixed 0x45/0x46 is
 * not the lock key.  The physical LED belongs to the ring3 module; this
 * case pins the decision it sends. */
static void test_input_kbd_led_bits(void)
{
    struct lnxrm_kbd_state st;
    st.shift = 0;
    st.caps = 0;
    st.ext = 0;
    st.num = 0;
    st.scroll = 0;

    K_EXPECT_EQ(lnxrm_kbd_led_byte(&st), 0x00);
    st.num = 1;
    K_EXPECT_EQ(lnxrm_kbd_led_byte(&st), 0x02);
    st.caps = 1;
    K_EXPECT_EQ(lnxrm_kbd_led_byte(&st), 0x06);
    st.scroll = 1;
    K_EXPECT_EQ(lnxrm_kbd_led_byte(&st), 0x07);
    st.num = 0;
    st.caps = 0;
    st.scroll = 0;
    K_EXPECT_EQ(lnxrm_kbd_led_byte(&st), 0x00);

    u8 led0 = kbd_led_state(); /* whatever the earlier cases left behind */

    kbd_inject_scancode(SC_NUMLOCK);
    K_EXPECT_EQ(kbd_led_state(), (u8)(led0 ^ 0x02));
    kbd_inject_scancode(SC_BREAK(SC_NUMLOCK)); /* break: no toggle */
    K_EXPECT_EQ(kbd_led_state(), (u8)(led0 ^ 0x02));

    kbd_inject_scancode(SC_SCROLLLOCK);
    K_EXPECT_EQ(kbd_led_state(), (u8)(led0 ^ 0x03));
    kbd_inject_scancode(SC_BREAK(SC_SCROLLLOCK));
    K_EXPECT_EQ(kbd_led_state(), (u8)(led0 ^ 0x03));

    /* E0 shares the base index; extended 45/46 must not move a latch */
    kbd_inject_scancode(0xE0);
    kbd_inject_scancode(SC_NUMLOCK);
    K_EXPECT_EQ(kbd_led_state(), (u8)(led0 ^ 0x03));
    kbd_inject_scancode(0xE0);
    kbd_inject_scancode(SC_SCROLLLOCK);
    K_EXPECT_EQ(kbd_led_state(), (u8)(led0 ^ 0x03));

    /* an even number of toggles: the state ends exactly as it began */
    kbd_inject_scancode(SC_NUMLOCK);
    kbd_inject_scancode(SC_SCROLLLOCK);
    K_EXPECT_EQ(kbd_led_state(), led0);
    K_EXPECT_EQ((long)kbd_pending(), 0); /* locks are state, not keys */

    struct lnxrm_input_event ev;
    while (input_event_pop(&ev) == 0) {} /* leave the queue as found */
    K_EXPECT_EQ(input_event_pending(), 0);
}

/* deferred restore: a release while the OTHER role holds the init
 * gate must not interleave a second command stream on the controller; it
 * marks the role dirty, and the next claim performs the physical restore
 * inside its own gate.  Three fake owners drive the exact syscall bodies.
 * KTEST_LATE runs before /bin/init, so no module can be scheduled into
 * the window this case is trying to observe. */
static void test_input_ps2_deferred_restore(void)
{
    struct task ta, tb, tc;
    memset(&ta, 0, sizeof(ta));
    memset(&tb, 0, sizeof(tb));
    memset(&tc, 0, sizeof(tc));
    ta.pid = 9001;
    tb.pid = 9002;
    tc.pid = 9003;

    K_ASSERT_EQ(ps2_ktest_init_role(), -1); /* no module at KTEST_LATE */

    /* ta: own KBD and close its init gate with irq(on) */
    K_EXPECT_EQ(ps2_ktest_claim(LNXRM_PS2_KBD, &ta), 0);
    K_EXPECT_EQ(ps2_ktest_init_role(), LNXRM_PS2_KBD);
    K_EXPECT_EQ(ps2_ktest_irq(LNXRM_PS2_KBD, 1, &ta), 0);
    K_EXPECT_EQ(ps2_ktest_init_role(), -1);

    /* tb: own MOUSE and leave the gate open (mid reset/probe) */
    K_EXPECT_EQ(ps2_ktest_claim(LNXRM_PS2_MOUSE, &tb), 0);
    K_EXPECT_EQ(ps2_ktest_init_role(), LNXRM_PS2_MOUSE);

    /* ta releases KBD now: its restore cannot run over tb's sequence */
    K_EXPECT_EQ(ps2_ktest_release(LNXRM_PS2_KBD, &ta), 0);
    K_EXPECT_EQ(ps2_ktest_dirty(LNXRM_PS2_KBD), 1);
    K_EXPECT_EQ(ps2_ktest_init_role(), LNXRM_PS2_MOUSE); /* still tb's */

    /* tb ends its window; the debt survives the gate going back to -1 */
    K_EXPECT_EQ(ps2_ktest_irq(LNXRM_PS2_MOUSE, 1, &tb), 0);
    K_EXPECT_EQ(ps2_ktest_init_role(), -1);
    K_EXPECT_EQ(ps2_ktest_dirty(LNXRM_PS2_KBD), 1);

    /* tc's claim pays it, inside the new gate */
    K_EXPECT_EQ(ps2_ktest_claim(LNXRM_PS2_KBD, &tc), 0);
    K_EXPECT_EQ(ps2_ktest_dirty(LNXRM_PS2_KBD), 0);
    K_EXPECT_EQ(ps2_ktest_init_role(), LNXRM_PS2_KBD);

    /* teardown: both roles return to nobody, nothing stays owed */
    K_EXPECT_EQ(ps2_ktest_release(LNXRM_PS2_KBD, &tc), 0);
    K_EXPECT_EQ(ps2_ktest_release(LNXRM_PS2_MOUSE, &tb), 0);
    K_EXPECT_EQ(ps2_ktest_init_role(), -1);
    K_EXPECT_EQ(ps2_ktest_dirty(LNXRM_PS2_KBD), 0);
    K_EXPECT_EQ(ps2_ktest_dirty(LNXRM_PS2_MOUSE), 0);

    /* The releases above really talked to the controller: F6/F4 are
     * acknowledged with 0xFA, and those bytes reach the kernel fallback
     * through drain_pending.  The keyboard's 0xFA decodes to nothing, but
     * a mouse 0xFA carries the packet sync bit, so the fallback decoder
     * can hold a half-built packet this case never fed.  Clear the
     * decoder and both rings: the neighbour cases' "starts empty"
     * invariants are this case's to restore. */
    mouse_reset_state();
    struct lnxrm_mouse_state m;
    while (mouse_pop(&m) == 0) {}
    struct lnxrm_input_event ev;
    while (input_event_pop(&ev) == 0) {}
    K_EXPECT_EQ((long)ms_pending(), 0);
    K_EXPECT_EQ(input_event_pending(), 0);
}

static void test_input_mouse_events(void)
{
    struct lnxrm_input_info s0, s1;
    int native = ms_bytes_per_packet();

    K_ASSERT_EQ((long)ms_pending(), 0); /* the aux ring we borrow: empty */
    u64 pa = page_map();
    u32 q0 = input_event_pending();
    K_EXPECT_EQ(evq_drain(), q0); /* isolation first */
    input_event_stats(&s0);

    struct lnxrm_input_event e;
    u32 last_seq = 0;
    bool seen = false;

#define POP_EVT(tp, aa, bb)                                                    \
    do {                                                                       \
        K_EXPECT_EQ(in_pop(), 1);             \
        uget(&e, EV_VA, sizeof(e));                                            \
        K_EXPECT_EQ(e.type, (tp));                                             \
        K_EXPECT_EQ(e.a, (long)(aa));                                          \
        K_EXPECT_EQ(e.b, (long)(bb));                                          \
        K_EXPECT_EQ(e.flags, 0u); /* mouse events carry no key modifiers */    \
        if (seen) K_EXPECT(e.seq > last_seq);                                  \
        last_seq = e.seq;                                                      \
        seen = true;                                                           \
    } while (0)

    /* press+move through the real packet path: one packet, two events,
     * BTN-then-REL -- the wire says LB held while it moved 3 right and
     * 2 down (dy -2 on the wire, flipped to screen-space at the exit) */
    ms_set_packet_bytes(3);
    ms_feed_byte(0x29);
    ms_feed_byte(0x03);
    ms_feed_byte(0xFE);
    POP_EVT(INPUT_EV_BTN, 1, 0); /* LB went down */
    POP_EVT(INPUT_EV_REL, 3, 2);

    /* a repeated button is not a click; the move is */
    ms_feed_byte(0x09);
    ms_feed_byte(0x01);
    ms_feed_byte(0x00);
    POP_EVT(INPUT_EV_REL, 1, 0);

    /* zero deltas, no wheel, unchanged buttons: a packet of silence */
    ms_feed_byte(0x08);
    ms_feed_byte(0x00);
    ms_feed_byte(0x00);

    /* release: the mask change is the event (flags 0x08: sanity bit
     * only -- no motion, no sign bits, buttons released) */
    ms_feed_byte(0x08);
    ms_feed_byte(0x00);
    ms_feed_byte(0x00);
    POP_EVT(INPUT_EV_BTN, 0, 0);

    /* wheel mode: scroll only -- no REL for a parked pointer */
    ms_set_packet_bytes(4);
    ms_feed_byte(0x08);
    ms_feed_byte(0x00);
    ms_feed_byte(0x00);
    ms_feed_byte(0x01);
    POP_EVT(INPUT_EV_WHEEL, 1, 0);

    /* wheel down: 0x0F is the 4-bit two's-complement -1 */
    ms_feed_byte(0x08);
    ms_feed_byte(0x00);
    ms_feed_byte(0x00);
    ms_feed_byte(0x0F);
    POP_EVT(INPUT_EV_WHEEL, -1, 0);

    /* move and scroll together: REL then WHEEL, buttons untouched */
    ms_feed_byte(0x08);
    ms_feed_byte(0x05);
    ms_feed_byte(0x00);
    ms_feed_byte(0x02);
    POP_EVT(INPUT_EV_REL, 5, 0);
    POP_EVT(INPUT_EV_WHEEL, 2, 0);

    /* counters: 8 events exactly -- 3 REL, 2 BTN, 3 WHEEL, 0 KEY */
    input_event_stats(&s1);
    K_EXPECT_EQ((long)s1.rel, (long)s0.rel + 3);
    K_EXPECT_EQ((long)s1.btn, (long)s0.btn + 2);
    K_EXPECT_EQ((long)s1.wheel, (long)s0.wheel + 3);
    K_EXPECT_EQ((long)s1.keys, (long)s0.keys);
    K_EXPECT_EQ((long)s1.pushed_total, (long)s0.pushed_total + 8);
    K_EXPECT_EQ((long)s1.dropped, (long)s0.dropped);
    K_EXPECT_EQ((long)s1.pending, 0);

    /* the msring served both consumers and is now empty: its 7 packets
     * came back through mouse_get, deltas untouched by the new consumer */
    static const int dx7[7] = {3, 1, 0, 0, 0, 0, 5};
    struct lnxrm_mouse_state m;
    for (int i = 0; i < 7; i++) {
        K_EXPECT_EQ(mouse_pop(&m), 0);
        K_EXPECT_EQ((long)m.dx, dx7[i]);
    }
    K_EXPECT_EQ(mouse_pop(&m), -1);
    K_EXPECT_EQ((long)ms_pending(), 0);

#undef POP_EVT
    ms_set_packet_bytes(native);
    page_unmap(pa);
}

static void test_input_queue_fill_drop_order(void)
{
    struct lnxrm_input_info s0, s1, s2;
    struct lnxrm_kbd_info c0, c1;

    u32 q0 = input_event_pending();
    K_EXPECT_EQ(evq_drain(), q0); /* start from exactly 0 */
    kbd_stats(&c0);
    input_event_stats(&s0);

    /* the fill pattern, injected verbatim past the producers: 63 events
     * = 16 KEY + 16 REL + 16 BTN + 15 WHEEL, each with its own payload */
    static const u32 pattern[4] = {INPUT_EV_KEY, INPUT_EV_REL, INPUT_EV_BTN,
                                   INPUT_EV_WHEEL};
    struct lnxrm_input_event ev[63];
    for (u32 i = 0; i < 63; i++) {
        ev[i].type = pattern[i % 4];
        ev[i].a = (int32_t)i;
        ev[i].b = (int32_t)(1000 + i);
        ev[i].flags = i & INPUT_MOD_MASK;
        ev[i].seq = 0; /* the queue owns seq; inject must ignore ours */
        ev[i].resv = 0;
    }
    input_inject(ev, 0); /* a zero-length inject is a legal no-op */
    K_EXPECT_EQ(input_event_pending(), 0u);
    input_inject(ev, 63);
    K_EXPECT_EQ(input_event_pending(), 63u); /* exactly full */

    input_event_stats(&s1);
    K_EXPECT_EQ((long)s1.pushed_total, (long)s0.pushed_total + 63);
    K_EXPECT_EQ((long)s1.dropped, (long)s0.dropped);
    K_EXPECT_EQ((long)s1.keys, (long)s0.keys + 16);
    K_EXPECT_EQ((long)s1.rel, (long)s0.rel + 16);
    K_EXPECT_EQ((long)s1.btn, (long)s0.btn + 16);
    K_EXPECT_EQ((long)s1.wheel, (long)s0.wheel + 15);

    /* the 64th is honestly dropped: NEW is discarded, the ring keeps the
     * events it owns, and the counters see it all */
    input_inject(ev, 1);
    input_event_stats(&s2);
    K_EXPECT_EQ((long)s2.dropped, (long)s1.dropped + 1);
    K_EXPECT_EQ((long)s2.pending, 63);
    K_EXPECT_EQ((long)s2.pushed_total, (long)s1.pushed_total);

    /* the kbd and mouse rings never hear of any of this */
    kbd_stats(&c1);
    K_EXPECT_EQ((long)c1.pending, 0);
    K_EXPECT_EQ((long)c1.pushed_total, (long)c0.pushed_total);
    K_EXPECT_EQ((long)ms_pending(), 0);

    /* and the FIFO gives the injection back 1:1, seq climbing by exactly
     * one per event (no producer can interpose inside a test case) */
    struct lnxrm_input_event e;
    u32 last = 0;
    for (u32 i = 0; i < 63; i++) {
        K_ASSERT_EQ(input_event_pop(&e), 0);
        K_EXPECT_EQ(e.type, ev[i].type); /* pattern survives the ring */
        K_EXPECT_EQ(e.a, (long)ev[i].a);
        K_EXPECT_EQ(e.b, (long)ev[i].b);
        K_EXPECT_EQ(e.flags, (u32)ev[i].flags);
        K_EXPECT_EQ(e.resv, 0u);
        if (i) K_EXPECT_EQ(e.seq, last + 1);
        last = e.seq;
    }
    K_EXPECT_EQ(input_event_pop(&e), -1);
    K_EXPECT_EQ(input_event_pending(), 0u);

    /* a queue is a queue, not a latch: after the drain it accepts again */
    input_inject(ev, 1);
    K_EXPECT_EQ(input_event_pending(), 1u);
    K_EXPECT_EQ(input_event_pop(&e), 0);
    K_EXPECT_EQ(input_event_pending(), 0u);
}

static void test_input_waitlist_atomicity(void)
{
    struct lnxrm_input_event e = {0};
    struct lnxrm_input_event ev = {0, INPUT_EV_KEY, 0x41, 0, 0, 0};

    /* drain first, like every input case: this case is the first to run
     * (section order) and the mouse suite's producer path fills this
     * queue on its way to the msring (ms_feed_byte -> input_push_mouse).
     * That suite asserts only its own ring empty, so the shared queue
     * starts full -- and with a full queue the inject below would be the
     * event that gets dropped instead of the waiter that gets plucked. */
    u32 n0 = input_event_pending();
    K_EXPECT_EQ(evq_drain(), n0);
    K_EXPECT_EQ(input_event_pending(), 0);

    /* two fake sleepers, never enqueued on any runqueue */
    struct task *t1 = task_alloc_slot();
    struct task *t2 = task_alloc_slot();
    K_ASSERT(t1 != NULL);
    K_ASSERT(t2 != NULL);
    t1->state = T_SLEEPING;
    t2->state = T_SLEEPING;
    t1->wait_next = NULL;
    t2->wait_next = NULL;

    /* empty: no waiters */
    K_EXPECT_EQ(input_waitlist_head_for_test(), NULL);

    /* push-front: t1 then t2 -> head is t2, linked t2->t1 */
    input_waitlist_push_for_test(t1);
    K_EXPECT_EQ(input_waitlist_head_for_test(), t1);
    input_waitlist_push_for_test(t2);
    K_EXPECT_EQ(input_waitlist_head_for_test(), t2);
    K_EXPECT_EQ(t2->wait_next, t1);

    /* take one at a time */
    struct task *t = input_waitlist_take_one_for_test();
    K_EXPECT_EQ(t, t2);
    K_EXPECT_EQ(input_waitlist_head_for_test(), t1);
    t = input_waitlist_take_one_for_test();
    K_EXPECT_EQ(t, t1);
    K_EXPECT_EQ(input_waitlist_head_for_test(), NULL);

    /* an inject plucks one waiter AND leaves the event in the queue */
    input_waitlist_push_for_test(t1);
    K_EXPECT_EQ(input_waitlist_head_for_test(), t1);
    K_EXPECT_EQ(input_event_pending(), 0u);
    input_inject(&ev, 1);
    K_EXPECT_EQ(input_event_pending(), 1u);   /* event stays in the queue */
    K_EXPECT_EQ(input_waitlist_head_for_test(), NULL); /* waiter plucked */
    K_EXPECT_EQ(input_event_pop(&e), 0);      /* drain the injected event */

    task_free_slot(t1);
    task_free_slot(t2);
}

/* The /dev command whitelist: ps2_dev_write()/LNXRM_PS2IO_CMD refuse any
 * byte ps2_cmd_allowed() rejects, so this table is the whole command
 * surface a ring3 owner has.  Pure function -- no controller traffic, so
 * this case cannot disturb the ring/IRQ counts the cases above pin. */
static void test_ps2_cmd_whitelist(void)
{
    ps2_cmd_reset(LNXRM_PS2_KBD);
    ps2_cmd_reset(LNXRM_PS2_MOUSE);

    /* the keyboard module's own sequence */
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0xFF)); /* reset */
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0xF6)); /* set defaults */
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0xF4)); /* enable scanning */
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0xEE)); /* echo */
    /* controller escapes are not a device command the owner may send */
    K_EXPECT(!ps2_cmd_allowed(LNXRM_PS2_KBD, 0xD4)); /* next byte to AUX */
    K_EXPECT(!ps2_cmd_allowed(LNXRM_PS2_KBD, 0x60)); /* write config byte */
    K_EXPECT(!ps2_cmd_allowed(LNXRM_PS2_KBD, 0x20)); /* read config byte */
    K_EXPECT(!ps2_cmd_allowed(LNXRM_PS2_KBD, 0xA7)); /* disable aux port */

    /* 0xF3 takes any typematic byte, 0xED only the three LED bits */
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0xF3));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0xAB));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0xF3));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0x00));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0xED));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0x07));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0xED));
    K_EXPECT(!ps2_cmd_allowed(LNXRM_PS2_KBD, 0x08)); /* bit 3 is not an LED */
    /* a refused parameter disarms: the next byte is read as a command */
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_KBD, 0xEE));

    /* the mouse module's own sequence, plus the two checked parameters */
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 0xFF));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 0xF6));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 0xF4));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 0xF3));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 200)); /* wheel-probe triple */
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 0xF3));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 80));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 0xF2));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 0xF0));
    K_EXPECT(!ps2_cmd_allowed(LNXRM_PS2_MOUSE, 201)); /* not one of the ten */
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 0xE8));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 3));
    K_EXPECT(ps2_cmd_allowed(LNXRM_PS2_MOUSE, 0xE8));
    K_EXPECT(!ps2_cmd_allowed(LNXRM_PS2_MOUSE, 4)); /* resolution stops at 3 */
    K_EXPECT(!ps2_cmd_allowed(LNXRM_PS2_MOUSE, 0xD4)); /* no AUX switch */

    /* a role number outside the two devices has no table at all */
    K_EXPECT(!ps2_cmd_allowed(-1, 0xEE));
    K_EXPECT(!ps2_cmd_allowed(2, 0xEE));

    /* leave no armed parameter behind for the next case */
    ps2_cmd_reset(LNXRM_PS2_KBD);
    ps2_cmd_reset(LNXRM_PS2_MOUSE);
}

KTEST("input", KTEST_LATE, test_input_syscall_surface);
KTEST("input", KTEST_LATE, test_input_keyboard_events);
KTEST("input", KTEST_LATE, test_input_keycodes);
KTEST("input", KTEST_LATE, test_input_kbd_led_bits);
KTEST("input", KTEST_LATE, test_input_ps2_deferred_restore);
KTEST("input", KTEST_LATE, test_input_mouse_events);
KTEST("input", KTEST_LATE, test_input_queue_fill_drop_order);
KTEST("input", KTEST_LATE, test_input_waitlist_atomicity);
KTEST("input", KTEST_LATE, test_ps2_cmd_whitelist);
