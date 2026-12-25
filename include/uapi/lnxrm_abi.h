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

#include <stddef.h>
#include <stdint.h>

enum lnxrm_errno {
    LNXRM_EFAIL = -1,
    LNXRM_ENOENT = -2,
    LNXRM_ESRCH = -3,
    LNXRM_EINTR = -4,
    LNXRM_EIO = -5,
    LNXRM_ENOEXEC = -8,
    LNXRM_EBADF = -9,
    LNXRM_ECHILD = -10,
    LNXRM_EAGAIN = -11,
    LNXRM_ENOMEM = -12,
    LNXRM_EACCES = -13,
    LNXRM_EFAULT = -14,
    LNXRM_EBUSY = -16,
    LNXRM_EEXIST = -17,
    LNXRM_EXDEV = -18,
    LNXRM_ENODEV = -19,
    LNXRM_ENOTDIR = -20,
    LNXRM_EINVAL = -22,
    LNXRM_EMFILE = -24,
    LNXRM_ENOTTY = -25,
    LNXRM_ENOSPC = -28,
    LNXRM_EMLINK = -31,
    LNXRM_EPIPE = -32,
    LNXRM_ERANGE = -34,
    LNXRM_ENAMETOOLONG = -36,
    LNXRM_ENOSYS = -38,
    LNXRM_ENOTEMPTY = -39,
    LNXRM_ELOOP = -40
};

#if defined(__cplusplus)
#define LNXRM_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define LNXRM_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

enum lnxrm_syscall_number {
#define LNXRM_SYS(name, nr) SYS_##name = nr,
#include <lnxrm_syscalls.def>
#undef LNXRM_SYS
};

#define LNXRM_SYSCALL_FIRST 0
#define LNXRM_SYSCALL_LAST  74

#define LNXRM_CLONE_VM            0x00000100u
#define LNXRM_CLONE_FS            0x00000200u
#define LNXRM_CLONE_FILES         0x00000400u
#define LNXRM_CLONE_SIGHAND       0x00000800u
#define LNXRM_CLONE_THREAD        0x00010000u
#define LNXRM_CLONE_SETTLS        0x00080000u
#define LNXRM_CLONE_PARENT_SETTID 0x00100000u
#define LNXRM_CLONE_CHILD_CLEARTID 0x00200000u
#define LNXRM_CLONE_CHILD_SETTID  0x01000000u

#define LNXRM_FUTEX_WAIT          0u
#define LNXRM_FUTEX_WAKE          1u
#define LNXRM_FUTEX_REQUEUE       3u
#define LNXRM_FUTEX_CMP_REQUEUE   4u
#define LNXRM_FUTEX_PRIVATE_FLAG  128u
#define LNXRM_FUTEX_CMD_MASK      0x7fu

#define LNXRM_ARCH_SET_GS 0x1001
#define LNXRM_ARCH_SET_FS 0x1002
#define LNXRM_ARCH_GET_FS 0x1003
#define LNXRM_ARCH_GET_GS 0x1004

#define LNXRM_RB_HALT    0   /* stop the CPU, do not reset or power off */
#define LNXRM_RB_REBOOT  1   /* reset the machine (soft reset) */
#define LNXRM_RB_POWER_OFF 2   /* ask the platform to switch off (ACPI S5) */

#define LNXRM_PROT_NONE  0
#define LNXRM_PROT_READ  1
#define LNXRM_PROT_WRITE 2
#define LNXRM_PROT_EXEC  4

#define LNXRM_MAP_SHARED  0x01
#define LNXRM_MAP_PRIVATE 0x02
#define LNXRM_MAP_FIXED   0x10
#define LNXRM_MAP_FLAGS   (LNXRM_MAP_SHARED | LNXRM_MAP_PRIVATE | LNXRM_MAP_FIXED)

#define LNXRM_AT_NULL  0  /* terminator: no value follows */
#define LNXRM_AT_PHDR  3  /* virtual address of the program header table */
#define LNXRM_AT_PHENT 4  /* size of one program header entry */
#define LNXRM_AT_PHNUM 5  /* number of program header entries */
#define LNXRM_AT_PAGESZ 6 /* PAGE_SIZE, so a loader need not hardcode it */
#define LNXRM_AT_BASE  7  /* interpreter load bias: 0 when there is none */
#define LNXRM_AT_ENTRY 9  /* entry point of the executable */

#define LNXRM_O_CREAT 0100
#define LNXRM_O_EXCL  0200

#define LNXRM_DIPC_NONBLOCK  0x01
#define LNXRM_DIPC_RING_SIZE 4096

enum {
#define LNXRM_SYS(name, nr) LNXRM_NR_IN_RANGE_##name = 1 / ((nr) <= LNXRM_SYSCALL_LAST),
#include <lnxrm_syscalls.def>
#undef LNXRM_SYS
};

/* ---- signals (shared by the kernel's signal code and user handlers) */
#define LNXRM_SIGINT  1
#define LNXRM_SIGQUIT 2
#define LNXRM_SIGILL  3
#define LNXRM_SIGABRT 4
#define LNXRM_SIGBUS  5
#define LNXRM_SIGFPE  6
#define LNXRM_SIGKILL 7
#define LNXRM_SIGUSR1 8
#define LNXRM_SIGSEGV 9
#define LNXRM_SIGTERM 10
#define LNXRM_SIGCHLD 11
#define LNXRM_SIGCONT 12
#define LNXRM_SIGSTOP 13

#define LNXRM_NR_SIGNALS 14

#define SIGINT  LNXRM_SIGINT
#define SIGQUIT LNXRM_SIGQUIT
#define SIGILL  LNXRM_SIGILL
#define SIGABRT LNXRM_SIGABRT
#define SIGBUS  LNXRM_SIGBUS
#define SIGFPE  LNXRM_SIGFPE
#define SIGKILL LNXRM_SIGKILL
#define SIGUSR1 LNXRM_SIGUSR1
#define SIGSEGV LNXRM_SIGSEGV
#define SIGTERM LNXRM_SIGTERM
#define SIGCHLD LNXRM_SIGCHLD
#define SIGCONT LNXRM_SIGCONT
#define SIGSTOP LNXRM_SIGSTOP

#define LNXRM_SIG_DFL ((void *)0)
#define LNXRM_SIG_IGN ((void *)1)
#define SIG_DFL LNXRM_SIG_DFL
#define SIG_IGN LNXRM_SIG_IGN

#define LNXRM_SIG_BLOCK   0
#define LNXRM_SIG_UNBLOCK 1
#define LNXRM_SIG_SETMASK 2

struct lnxrm_sigaction {
    void *sa_handler;  /* LNXRM_SIG_DFL / LNXRM_SIG_IGN / handler address */
    uint64_t sa_mask;  /* signals blocked while the handler runs */
    int32_t sa_flags;  /* reserved, must be 0 */
    int32_t sa_reserved;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_sigaction) == 24, "sigaction ABI");

#define LNXRM_SEEK_SET 0
#define LNXRM_SEEK_CUR 1
#define LNXRM_SEEK_END 2

struct lnxrm_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_timespec) == 16, "timespec ABI");

/* ---- stat (45): one file's metadata, without opening it */
struct lnxrm_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_size;
    uint64_t st_blksize;
    uint64_t st_blocks;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_stat) == 56, "stat ABI");

#define LNXRM_AT_FDCWD (-100)
#define LNXRM_AT_SYMLINK_NOFOLLOW 0x100
#define LNXRM_F_OK 0
#define LNXRM_X_OK 1
#define LNXRM_W_OK 2
#define LNXRM_R_OK 4

#define LNXRM_S_IFMT  0170000
#define LNXRM_S_IFREG 0100000
#define LNXRM_S_IFDIR 0040000
#define LNXRM_S_IFCHR 0020000
#define LNXRM_S_IFLNK 0120000

/* ---- gettimeofday (46): the wall clock, microsecond resolution */
struct lnxrm_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_timeval) == 16, "timeval ABI");

struct lnxrm_timezone {
    int32_t tz_minuteswest;
    int32_t tz_dsttime;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_timezone) == 8, "timezone ABI");

struct lnxrm_utsname {
    char sysname[64];
    char nodename[64];
    char release[64];
    char version[64];
    char machine[64];
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_utsname) == 320, "utsname ABI");

struct lnxrm_fb_info {
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t pitch;
};

struct lnxrm_fb_rect {
    uint32_t x, y, w, h, color;
};

struct lnxrm_fb_char {
    uint32_t x, y, ch, fg, bg;
};

struct lnxrm_fb_str {
    uint32_t x, y, fg, bg;
    const char *str;
};

struct lnxrm_fb_layout {
    uint32_t width, height;  /* pixels */
    uint32_t pitch;          /* bytes per row, >= width * pxsz */
    uint32_t bpp, pxsz;      /* depth, and bytes per STORED pixel */
    uint32_t r_pos, r_size;  /* channel: bit offset in the stored pixel, width */
    uint32_t g_pos, g_size;
    uint32_t b_pos, b_size;
    uint32_t kind;           /* LNXRM_FB_KIND_* */
    uint32_t flags;          /* LNXRM_FB_LAYOUT_* */
};
#define LNXRM_FB_KIND_TRUECOLOR 0
#define LNXRM_FB_KIND_INDEXED   1
#define LNXRM_FB_LAYOUT_MAPPABLE 1u

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_fb_info) == 16, "fb_info ABI");
LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_fb_layout) == 52, "fb_layout ABI");
LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_fb_rect) == 20, "fb_rect ABI");
LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_fb_char) == 20, "fb_char ABI");
LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_fb_str) == 24, "fb_str ABI");

#define LNXRM_FBIO_INFO  0xFB00
#define LNXRM_FBIO_CLEAR 0xFB01
#define LNXRM_FBIO_FILL  0xFB02
#define LNXRM_FBIO_CHAR  0xFB03
#define LNXRM_FBIO_PUTS  0xFB04
#define LNXRM_FBIO_FLIP  0xFB05
#define LNXRM_FBIO_LAYOUT  0xFB06
#define LNXRM_FBIO_PRESENT 0xFB07

#define LNXRM_KBDIO_INFO    0x4B00
#define LNXRM_MOUSEIO_INFO  0x4D00
#define LNXRM_INPUTIO_INFO  0x4900
#define LNXRM_INPUTIO_WAIT  0x4901
#define LNXRM_PS2IO_CMD     0x5000
#define LNXRM_PS2IO_IRQ     0x5001

struct lnxrm_kbd_info {
    uint32_t pending;       /* keys buffered right now */
    uint32_t capacity;      /* ring capacity in keys */
    uint32_t pushed_total;  /* keys ever accepted into the ring */
    uint32_t dropped;       /* keys lost to a full ring */
    uint32_t ps2_scans;     /* raw scancodes seen on IRQ1 (in+out) */
    uint32_t reserved[3];   /* room to grow without breaking the ABI */
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_kbd_info) == 32, "kbd_info ABI");

struct lnxrm_mouse_state {
    int32_t dx;
    int32_t dy;
    uint32_t buttons;
    int32_t wheel;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_mouse_state) == 16, "mouse ABI");

struct lnxrm_mouse_info {
    uint32_t pending;        /* events buffered right now */
    uint32_t capacity;       /* ring capacity in events */
    uint32_t packets_total;  /* events ever accepted into the ring */
    uint32_t moved_total;    /* events with a nonzero delta */
    uint32_t resyncs;        /* packets lost to a corrupt stream */
    uint32_t dropped;        /* events lost to a full ring */
    uint32_t inited;         /* aux reset probe succeeded */
    uint32_t reserved[1];
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_mouse_info) == 32, "mouse_info ABI");

/* ---- unified input event queue (39-40) */
enum input_event_type {
    INPUT_EV_NONE  = 0, /* zeroed struct: no event */
    INPUT_EV_KEY   = 1, /* a is the decoded character */
    INPUT_EV_REL   = 2, /* a,b: dx,dy, screen-space (x right, y down) */
    INPUT_EV_BTN   = 3, /* a: the button mask, bit0 left bit1 middle
                         * bit2 right -- the PS/2 flags byte's own f&7 */
    INPUT_EV_WHEEL = 4, /* a: signed scroll delta, positive = down */
    INPUT_EV_KEYCODE = 5, /* a: lnxrm_keys.h KEY_*, b: 0/1/2 see above */
};

#define INPUT_MOD_SHIFT  0x1u /* shift was held when the key decoded */
#define INPUT_MOD_CAPS   0x2u /* capslock was on -- why the letter is upper */
#define INPUT_MOD_CTRL   0x4u /* either ctrl is down (KEYCODE only) */
#define INPUT_MOD_ALT    0x8u /* either alt is down (KEYCODE only) */
#define INPUT_MOD_GUI   0x10u /* either meta/super is down (KEYCODE only) */
#define INPUT_MOD_NUM   0x20u /* numlock latched (KEYCODE only) */
#define INPUT_MOD_SCROLL 0x40u /* scrolllock latched (KEYCODE only) */
#define INPUT_MOD_MASK  0x7fu /* everything a producer may ever set */

#define LNXRM_PS2_KBD   0
#define LNXRM_PS2_MOUSE 1

struct lnxrm_input_event {
    uint32_t seq;
    uint32_t type;
    int32_t a;
    int32_t b;
    uint32_t flags;
    uint32_t resv;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_input_event) == 24, "input event ABI");

struct lnxrm_input_wait {
    struct lnxrm_input_event ev;
    uint64_t ms;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_input_wait) == 32, "input_wait ABI");

struct lnxrm_input_info {
    uint32_t capacity;
    uint32_t pending;
    uint32_t pushed_total;
    uint32_t dropped;
    uint32_t keys;
    uint32_t rel;
    uint32_t btn;
    uint32_t wheel;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_input_info) == 32, "input_info ABI");

enum lnxrm_task_state {
    LNXRM_TS_EMBRYO = 1,
    LNXRM_TS_RUNNABLE,
    LNXRM_TS_RUNNING,
    LNXRM_TS_SLEEPING,
    LNXRM_TS_ZOMBIE,
    LNXRM_TS_STOPPED
};

enum lnxrm_cred_kind {
    LNXRM_CRED_USER = 0,
    LNXRM_CRED_ROOT = 1,
    LNXRM_CRED_KXLD = 2
};

struct lnxrm_ps_entry {
    int32_t pid;
    int32_t ppid;
    int32_t cpu;   /* -1 when the task is not running anywhere */
    int32_t state; /* enum lnxrm_task_state */
    char name[24]; /* >= TASK_NAME_LEN, or ps truncates what exec stored */
    int32_t kind; /* enum lnxrm_cred_kind */
    int32_t uid;
    int32_t mem_kib;
    int32_t peak_kib;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_ps_entry) == 56, "ps ABI");

struct lnxrm_dirent {
    uint64_t d_ino; /* filesystem object id; 0 only if the fs has none */
    uint8_t d_type;
    char d_name[56];
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_dirent) == 72, "dirent ABI");
LNXRM_STATIC_ASSERT(offsetof(struct lnxrm_dirent, d_type) == 8, "dirent ABI");
LNXRM_STATIC_ASSERT(offsetof(struct lnxrm_dirent, d_name) == 9, "dirent ABI");
