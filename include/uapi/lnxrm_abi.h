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
    /* ioctl(2) on a descriptor that names no character device. */
    LNXRM_ENODEV = -19,
    LNXRM_ENOTDIR = -20,
    LNXRM_EINVAL = -22,
    LNXRM_EMFILE = -24,
    /* ioctl(2) on a device that has no request door, or a request it does
     * not implement. */
    LNXRM_ENOTTY = -25,
    LNXRM_ENOSPC = -28,
    /* link(2) on an inode already carrying EXT2_LINK_MAX names. */
    LNXRM_EMLINK = -31,
    /* write(2) to a pipe whose read end is gone.  Linux pairs it with
     * SIGPIPE (13) -- this kernel's 13 is SIGSTOP and LNXRM_NR_SIGNALS is
     * 14, so there is no signal number left to deliver: the call answers
     * EPIPE and nothing is raised.  The number matches Linux so a program
     * ported here can compare it literally. */
    LNXRM_EPIPE = -32,
    /* getcwd(36) asked for a buffer too small to hold the answer: Linux
     * says ERANGE for exactly that, and -34 is Linux's number for it. */
    LNXRM_ERANGE = -34,
    LNXRM_ENAMETOOLONG = -36,
    LNXRM_ENOSYS = -38,
    LNXRM_ENOTEMPTY = -39,
    /* stat(2)/open(2) followed more symlinks than a path may contain, or
     * met a link that points at itself. */
    LNXRM_ELOOP = -40
};

#if defined(__cplusplus)
#define LNXRM_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define LNXRM_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

/* Authoritative syscall numbering.  Entries are contiguous 0..LAST with no
 * holes; anything not named here falls into the dispatcher's `default` arm
 * (unknown syscall -> LNXRM_ENOSYS). */
enum lnxrm_syscall_number {
#define LNXRM_SYS(name, nr) SYS_##name = nr,
#include <lnxrm_syscalls.def>
#undef LNXRM_SYS
};

#define LNXRM_SYSCALL_FIRST 0
#define LNXRM_SYSCALL_LAST  72

/* clone(48) flags -- the Linux bit values, so a ported program's constants
 * keep their meaning.  The kernel accepts exactly what it implements (see
 * sys_clone): a shared address space (CLONE_VM), a shared descriptor table
 * (CLONE_FILES), a shared cwd (CLONE_FS), a thread in the caller's group
 * (CLONE_THREAD, which requires VM and SIGHAND as it does on Linux), the
 * child's TLS base (CLONE_SETTLS) and the two tid-reporting forms.  Anything
 * else is EINVAL rather than silently ignored: a caller that asked for
 * namespace separation must not be handed a thread instead. */
#define LNXRM_CLONE_VM            0x00000100u
#define LNXRM_CLONE_FS            0x00000200u
#define LNXRM_CLONE_FILES         0x00000400u
#define LNXRM_CLONE_SIGHAND       0x00000800u
#define LNXRM_CLONE_THREAD        0x00010000u
#define LNXRM_CLONE_SETTLS        0x00080000u
#define LNXRM_CLONE_PARENT_SETTID 0x00100000u
#define LNXRM_CLONE_CHILD_CLEARTID 0x00200000u
#define LNXRM_CLONE_CHILD_SETTID  0x01000000u

/* futex(49) operations.  WAIT/WAKE are what a pthread_mutex needs;
 * REQUEUE/CMP_REQUEUE are what a condition variable's broadcast needs -- move
 * sleepers onto another word instead of waking them into a stampede.  The
 * values are Linux's own so a ported program's constants keep their meaning.
 * FUTEX_PRIVATE_FLAG is accepted and ignored -- every wait is keyed on
 * (mm, address), which already makes two processes' words distinct and two
 * THREADS' words the same.
 *
 * Argument shape is Linux's too, including the historical oddity that
 * REQUEUE's second count rides in the `timeout` slot:
 *   REQUEUE(uaddr, nr_wake, nr_requeue, uaddr2)
 *   CMP_REQUEUE(uaddr, nr_wake, nr_requeue, uaddr2, expected) */
#define LNXRM_FUTEX_WAIT          0u
#define LNXRM_FUTEX_WAKE          1u
#define LNXRM_FUTEX_REQUEUE       3u
#define LNXRM_FUTEX_CMP_REQUEUE   4u
#define LNXRM_FUTEX_PRIVATE_FLAG  128u
#define LNXRM_FUTEX_CMD_MASK      0x7fu

/* arch_prctl(39) codes -- the two TLS bases.  Values are Linux's own
 * (arch/x86/include/uapi/asm/prctl.h) so a ported test can compare them
 * literally, the same convention the errno numbers follow.
 *
 * The two halves are independent mechanisms behind one call:
 *   FS  is the System V thread pointer -- a compiler lowering `__thread`
 *       emits `%fs:offset` -- and nothing in ring 0 dereferences it, so
 *       setting it is a plain write to IA32_FS_BASE.
 *   GS  is the register SWAPGS exchanges with IA32_KERNEL_GS_BASE at every
 *       ring-3 boundary.  While ring 0 runs IA32_GS_BASE is the
 *       kernel's per-CPU block, so an ARCH_SET_GS writes the SHADOW, which
 *       is the cell SWAPGS will hand ring 3 -- see h_arch_prctl(). */
#define LNXRM_ARCH_SET_GS 0x1001
#define LNXRM_ARCH_SET_FS 0x1002
#define LNXRM_ARCH_GET_FS 0x1003
#define LNXRM_ARCH_GET_GS 0x1004

/* shutdown(40) commands.  Values match Linux's RB_* so a ported test can
 * compare them literally, same convention as errno.  The kernel answers
 * ENOSYS for anything it does not recognise, and the success path does not
 * return -- the machine halts, powers off or resets instead. */
#define LNXRM_RB_HALT    0   /* stop the CPU, do not reset or power off */
#define LNXRM_RB_REBOOT  1   /* reset the machine (soft reset) */
#define LNXRM_RB_POWER_OFF 2   /* ask the platform to switch off (ACPI S5) */

/* mmap() protection bits (same values as Linux PROT_*, shared here so the
 * kernel's VMA bookkeeping and the user wrappers cannot drift apart). */
#define LNXRM_PROT_NONE  0
#define LNXRM_PROT_READ  1
#define LNXRM_PROT_WRITE 2
#define LNXRM_PROT_EXEC  4

/* mmap() flags -- same values as Linux MAP_SHARED/MAP_PRIVATE, and the same
 * rule about them: one of the two must be chosen, MAP_SHARED meaning every
 * mapping of that file offset sees ONE frame (writes are the file's) and
 * MAP_PRIVATE meaning each mapping gets its own copy (writes are the
 * process's and are discarded on unmap, POSIX copy-on-write semantics).
 *
 * fd < 0 says "no file": the mapping is anonymous and flags only chooses
 * between the two names, both of which behave exactly as anonymous always
 * has.  flags == 0 is accepted and normalised to MAP_PRIVATE, which is
 * what keeps a caller that only ever wanted anonymous memory down to the
 * two-argument shape it had before file mappings existed. */
#define LNXRM_MAP_SHARED  0x01
#define LNXRM_MAP_PRIVATE 0x02
/* MAP_FIXED says "at this address or not at all": addr becomes a placement
 * demand instead of a hint the kernel is free to ignore, so a mapping that
 * would cover an existing one fails with EBUSY rather than silently picking
 * somewhere else.  A dynamic loader needs it -- the segments of one shared
 * object have to land at their link-time relative offsets from a base it
 * chose, and a mapping at a *different* address would be a different
 * program.  Value matches Linux's MAP_FIXED; the caller still pays the
 * usual page-alignment and window checks, so "fixed" never means
 * "unvalidated", and a range that would cover an existing mapping is
 * refused outright (EINVAL) instead of tearing the old one down the way
 * Linux's MAP_FIXED does -- nothing in this kernel maps over live memory
 * on purpose, and a loader that collides has a bug worth surfacing. */
#define LNXRM_MAP_FIXED   0x10
#define LNXRM_MAP_FLAGS   (LNXRM_MAP_SHARED | LNXRM_MAP_PRIVATE | LNXRM_MAP_FIXED)

/* Auxiliary vector keys -- the (type, value) pairs execve parks on the new
 * stack after envp, which is how a program learns things its own ELF header
 * cannot tell it: where the loader put the program headers and what the
 * page size is.  AT_PHDR/AT_PHENT/AT_PHNUM carry its own header table,
 * AT_ENTRY where to jump, plus AT_PAGESZ and AT_BASE, terminated by
 * AT_NULL -- nothing is written to the stack that nothing reads.
 *
 * AT_BASE is the interpreter's load bias, the one number a program cannot
 * work out for itself because the kernel chose where the interpreter landed
 * (elf_place in kernel/sched/elf.c).  It is 0 when there is no interpreter,
 * which is also the honest answer for "the bias is zero", so a consumer
 * never has to test whether the key exists.
 *
 * Values follow Linux's AT_* numbering. */
#define LNXRM_AT_NULL  0  /* terminator: no value follows */
#define LNXRM_AT_PHDR  3  /* virtual address of the program header table */
#define LNXRM_AT_PHENT 4  /* size of one program header entry */
#define LNXRM_AT_PHNUM 5  /* number of program header entries */
#define LNXRM_AT_PAGESZ 6 /* PAGE_SIZE, so a loader need not hardcode it */
#define LNXRM_AT_BASE  7  /* interpreter load bias: 0 when there is none */
#define LNXRM_AT_ENTRY 9  /* entry point of the executable */

/* shm_open(37) flags -- the POSIX/O_CREAT pair, at their POSIX (== Linux)
 * values.  They live here rather than in sys/vfs.h because sys/vfs.h is a
 * kernel header userland cannot include (it drags in the spinlock), and
 * the two flags a shared-memory object understands are part of the ABI
 * every program links against.  kernel/fs/shm.c pins this pair to sys/
 * vfs.h's own O_CREAT/O_EXCL with a static assertion, so the two spellings
 * cannot drift apart.
 *
 * O_RDONLY/O_WRONLY/O_RDWR are accepted by shm_open and IGNORED: an object
 * has one access mode, O_RDWR, shared by every opener -- which is what lets
 * mmap(MAP_SHARED|PROT_WRITE) pass sys_mmap's "is this descriptor open for
 * writing?" gate no matter who created it.  Anything else in `flags` is
 * EINVAL rather than silently dropped. */
#define LNXRM_O_CREAT 0100
#define LNXRM_O_EXCL  0200

/* dipc_recv(54) / dipc_send(55) flags.  LNXRM_DIPC_NONBLOCK is the
 * one bit dipc_recv understands: an empty channel answers -EAGAIN instead
 * of parking the caller.  dipc_open takes no flags at all (anything but 0
 * is EINVAL) and dipc_send takes none either -- a sink has no ordering
 * mode to choose -- so this is the whole flag surface.
 *
 * LNXRM_DIPC_RING_SIZE is here rather than in sys/dipc.h because both
 * sides of the channel compile against it: the kernel that owns the ring
 * and the ring3 driver (.km) that maps the very same page.  It is exactly
 * one frame, which is what lets the whole ring live in one shared page and
 * one file offset -- kernel/ipc/dipc.c pins that equality with a static
 * assertion.  Capacity is one byte less (a full ring is `next(wr) == rd`),
 * spelled LNXRM_DIPC_CAPACITY in sys/dipc.h. */
#define LNXRM_DIPC_NONBLOCK  0x01
#define LNXRM_DIPC_RING_SIZE 4096

/* Compile-time guard: every number in the .def must fit in [FIRST, LAST].
 * `1 / (cond)` is a constant expression, so a stale LNXRM_SYSCALL_LAST
 * (for example after appending a call without bumping the macro) fails
 * the build instead of silently accepting an out-of-range number. */
enum {
#define LNXRM_SYS(name, nr) LNXRM_NR_IN_RANGE_##name = 1 / ((nr) <= LNXRM_SYSCALL_LAST),
#include <lnxrm_syscalls.def>
#undef LNXRM_SYS
};

/* ---- signals (shared by the kernel's signal code and user handlers) ----
 *
 * Numbering is compact: entry i is exactly i, no holes, the same rule
 * lnxrm_syscalls.def follows.  Only 13 signals exist and every number in
 * [1, LNXRM_NR_SIGNALS) has a name, so a number the kernel accepts is
 * always a number somebody can spell -- there is no anonymous band.
 *
 * Append only from here -- renumbering
 * would silently retarget every `kill(pid, N)` in a built binary. */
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

/* One past the last signal.  sig_handlers[]/sig_masks[] are this big
 * (index 0 goes unused: signal numbers start at 1) and _NSIG on the
 * kernel side is the exclusive bound every gate compares against. */
#define LNXRM_NR_SIGNALS 14

/* Unwrapped names: identical to the kernel's, so both sides agree by
 * construction instead of by hand-maintained duplicates. */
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

/* sa_handler values other than a real code address. */
#define LNXRM_SIG_DFL ((void *)0)
#define LNXRM_SIG_IGN ((void *)1)
#define SIG_DFL LNXRM_SIG_DFL
#define SIG_IGN LNXRM_SIG_IGN

/* sigprocmask `how` */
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

/* lseek */
#define LNXRM_SEEK_SET 0
#define LNXRM_SEEK_CUR 1
#define LNXRM_SEEK_END 2

/* nanosleep's optional remainder output */
struct lnxrm_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_timespec) == 16, "timespec ABI");

/* ---- stat (45): one file's metadata, without opening it ----
 *
 * A deliberate subset of Linux's struct stat in Linux's field order; the
 * static assert fixes the size, so growth means appending fields.
 *
 *  - st_dev: mount slot (>=1), shared by paths on one volume; 0 means the
 *    node has no volume behind it (synthesised /dev nodes).
 *  - st_ino: stable across reboots on one volume (FAT32: containing cluster
 *    + 8.3 record offset); 0 when no directory record backs the node.
 *  - st_mode: LNXRM_S_IF* | permission bits; FAT32 maps the read-only
 *    attribute to 0555/0755, synthesised devices report 0666.
 *  - st_nlink: the inode's link count on ext2 (hard links share one inode,
 *    so 2 there), 1 on FAT32 and on every synthesised node -- 0 would read
 *    as deleted.
 *  - st_uid/st_gid: always 0 (no per-file owner yet).
 *  - st_size: the size RIGHT NOW, never an open-time snapshot.
 *  - st_blksize/st_blocks: 512-byte sectors and the size in them, rounded up.
 */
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

/* access(69)/faccessat(72) and openat(71).  AT_FDCWD names the caller's
 * cwd (Linux's value, so a ported program's constant keeps its meaning);
 * openat accepts only that special descriptor -- a real directory fd has
 * no path to splice, and the kernel answers ENOSYS instead of resolving
 * against a cwd the caller did not name. */
#define LNXRM_AT_FDCWD (-100)
#define LNXRM_AT_SYMLINK_NOFOLLOW 0x100
#define LNXRM_F_OK 0
#define LNXRM_X_OK 1
#define LNXRM_W_OK 2
#define LNXRM_R_OK 4

/* st_mode: the type mask, at Linux's values so a program written against
 * Linux spells them the same way.  The nine permission bits carry no
 * names here: stat() composes st_mode from octal literals (0555, 0755,
 * 0666, 0444, 0644) where it builds one. */
#define LNXRM_S_IFMT  0170000
#define LNXRM_S_IFREG 0100000
#define LNXRM_S_IFDIR 0040000
#define LNXRM_S_IFCHR 0020000
#define LNXRM_S_IFLNK 0120000

/* ---- gettimeofday (46): the wall clock, microsecond resolution ----
 *
 * Same shape as Linux's timeval: seconds since 1970-01-01 UTC plus
 * microseconds in [0, 1000000).  The kernel samples the CMOS RTC once on
 * the first call and advances that reading with the calibrated TSC
 * afterwards, so a second call never costs a port access, never waits for
 * an in-progress RTC update, and can never step backwards. */
struct lnxrm_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_timeval) == 16, "timeval ABI");

/* gettimeofday's second argument (timezone).  Linux reads it for
 * compatibility and always writes zeros -- the kernel does not do DST --
 * and so does this one; passing NULL is the normal case. */
struct lnxrm_timezone {
    int32_t tz_minuteswest;
    int32_t tz_dsttime;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_timezone) == 8, "timezone ABI");

/* uname */
struct lnxrm_utsname {
    char sysname[64];
    char nodename[64];
    char release[64];
    char version[64];
    char machine[64];
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_utsname) == 320, "utsname ABI");

/* framebuffer syscalls: fb_info 23 and the drawing calls 24-27, plus
 * fb_flip 32 (double buffering: publish the back surface).  Every colour
 * field (color/fg/bg) is a true-colour 0x00RRGGBB value -- 24-bit RGB
 * carried in 32 bits, never a palette index. */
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

/* What a mapped pixel actually looks like.  The kernel never assumes a
 * colour format: it describes the stored pixel -- bit position and width per
 * channel, bytes per pixel, row stride -- and ring3 packs 0x00RRGGBB into it
 * itself before writing into the mapped surface.  `kind` selects the packing
 * family: 0 = truecolour with the six channel fields below, 1 = paletted
 * 8bpp whose index is 16 + 36*L(r) + 6*L(g) + L(b), where L() picks the
 * nearest of the 6 cube levels {0,55,95,135,175,215}.  `flags` bit0 says the
 * back surface exists and can be mapped. */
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

/* ioctl(47) request codes for the /dev/fb0 character device.  The device
 * owns its whole command space (the dispatcher interprets neither scalar),
 * so these eight are the drawing surface: a
 * program opens /dev/fb0 once -- CAP_FB is checked there -- and then draws
 * through the descriptor.  Arguments:
 *   INFO  -> struct lnxrm_fb_info *   (kernel fills, draws nothing)
 *   CLEAR -> the 0x00RRGGBB colour itself (no pointer)
 *   FILL  -> struct lnxrm_fb_rect *
 *   CHAR  -> struct lnxrm_fb_char *
 *   PUTS  -> struct lnxrm_fb_str *
 *   FLIP  -> no argument (publishes what was drawn)
 *   LAYOUT-> struct lnxrm_fb_layout * (describes the stored pixel; no owner gate)
 *   PRESENT -> struct lnxrm_fb_rect * (mark that box dirty, then flip: the
 *              mapped-surface door -- the caller wrote the pixels itself) */
#define LNXRM_FBIO_INFO  0xFB00
#define LNXRM_FBIO_CLEAR 0xFB01
#define LNXRM_FBIO_FILL  0xFB02
#define LNXRM_FBIO_CHAR  0xFB03
#define LNXRM_FBIO_PUTS  0xFB04
#define LNXRM_FBIO_FLIP  0xFB05
#define LNXRM_FBIO_LAYOUT  0xFB06
#define LNXRM_FBIO_PRESENT 0xFB07

/* input-stack device requests. Each /dev character device owns its
 * own command space exactly like /dev/fb0, and every multi-field request
 * passes a user pointer in `arg`.
 *
 *   /dev/kbd0    INFO -> struct lnxrm_kbd_info *
 *                read() = one console key byte; write() = inject bytes
 *   /dev/mouse0  INFO -> struct lnxrm_mouse_info *
 *                read() = one struct lnxrm_mouse_state
 *   /dev/input0  INFO -> struct lnxrm_input_info *
 *                WAIT -> struct lnxrm_input_wait * (blocking read)
 *                read() = one struct lnxrm_input_event (non-blocking)
 *   /dev/ps2-kbd, /dev/ps2-mouse
 *                CMD  -> the 0..0xFF command byte itself
 *                IRQ  -> 0 stop the byte channel, 1 start it
 *                read() = one device byte; write() = one device byte
 *                (open() claims the role, close() releases it) */
#define LNXRM_KBDIO_INFO    0x4B00
#define LNXRM_MOUSEIO_INFO  0x4D00
#define LNXRM_INPUTIO_INFO  0x4900
#define LNXRM_INPUTIO_WAIT  0x4901
#define LNXRM_PS2IO_CMD     0x5000
#define LNXRM_PS2IO_IRQ     0x5001

/* kbd_info (36): the keyboard/input-stream counters a keyboard probe
 * wants.  capacity is the ring's usable size (255: full at in_w+1==in_r),
 * pending is what a kbd_get would answer, pushed/dropped are the ring's
 * acceptance bookkeeping, and scans counts every scancode the PS/2
 * handler has seen, make or break -- proof the IRQ1 line is alive. */
struct lnxrm_kbd_info {
    uint32_t pending;       /* keys buffered right now */
    uint32_t capacity;      /* ring capacity in keys */
    uint32_t pushed_total;  /* keys ever accepted into the ring */
    uint32_t dropped;       /* keys lost to a full ring */
    uint32_t ps2_scans;     /* raw scancodes seen on IRQ1 (in+out) */
    uint32_t reserved[3];   /* room to grow without breaking the ABI */
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_kbd_info) == 32, "kbd_info ABI");

/* mouse_get (37): one decoded PS/2 packet.  Deltas are screen-space
 * (positive x = right, positive y = down): the stream's 9-bit signed
 * values, with y negated at the exit -- PS/2 wires positive y as *up*
 * (overflow packets push 0, never garbage).  Buttons are bit0 left,
 * bit1 middle, bit2 right.  Wheel is the IntelliMouse 4-byte mode's
 * scroll delta (-8..7, positive = scroll down), 0 in 3-byte mode. */
struct lnxrm_mouse_state {
    int32_t dx;
    int32_t dy;
    uint32_t buttons;
    int32_t wheel;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_mouse_state) == 16, "mouse ABI");

/* mouse_info (38): the aux-port counters a pointer probe wants.  Mirrors
 * lnxrm_kbd_info: pending is what a mouse_get would answer, capacity the
 * ring's usable size, and the rest is monotonic bookkeeping -- `inited`
 * says ps2_mouse_init() saw a real reset/ack probe (headless QEMU and
 * mouse-less machines answer 0). */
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

/* ---- unified input event queue (39-40) ----
 * One stream a compositor can read instead of per-device calls: the
 * keyboard decode path (real IRQ1 scancodes only -- kbd_inject 35 types
 * on the console the old way and deliberately never enters this queue),
 * the relative mouse deltas, button transitions and the wheel.  24 bytes,
 * no pointers, copied whole across every syscall.
 *
 * Per field:
 *  - seq: the queue's event counter, first event 1, strictly increasing
 *    for every accepted event (a REL+BTN batch hands out consecutive
 *    numbers in emission order).
 *  - type: INPUT_EV_*, never 0 -- a zeroed struct always means "no
 *    event", which a caller that memsets its receiver can trust.
 *  - a/b: the payload (KEY: the decoded character; KEYCODE: a is the
 *    lnxrm_keys.h keycode and b is 0 release / 1 press / 2 repeat; REL:
 *    screen-space dx,dy; BTN: the button mask after the change; WHEEL:
 *    signed scroll).
 *  - flags: INPUT_MOD_* -- for KEY the SHIFT|CAPS recipe behind the
 *    character; for KEYCODE the full modifier/lock state (shift, caps,
 *    ctrl, alt, gui, num, scroll) at the moment of the event.  KEY's
 *    character is already transformed; these are the recipe, for programs
 *    that act on the transformation itself (a text editor's cursor
 *    word-motions, a shell's history).  0 for the other types.
 *  - resv: zero forever, room to grow without breaking the ABI. */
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

/* ps2_claim(60..65) roles: one ring3 driver owns each i8042 device port.
 * The controller itself is shared; the kernel broker serializes command
 * sequences during initialization. */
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

/* input0's blocking door (ioctl LNXRM_INPUTIO_WAIT).  The event buffer
 * leads so input_event_wait() can fill it in place; ms follows it and is
 * 0 = poll, (uint64_t)-1 = wait for an event or a signal forever. */
struct lnxrm_input_wait {
    struct lnxrm_input_event ev;
    uint64_t ms;
};

LNXRM_STATIC_ASSERT(sizeof(struct lnxrm_input_wait) == 32, "input_wait ABI");

/* input_info (40): the unified queue's counters, the same shape and the
 * same honesty as kbd_info (36) and mouse_info (38): capacity/pending
 * describe the 63 slots, pushed_total/dropped the acceptance bookkeeping,
 * and keys/rel/btn/wheel count every accepted event per type -- keys
 * covers both INPUT_EV_KEY and INPUT_EV_KEYCODE, so their sum is exactly
 * pushed_total. */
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

/* ps: one fixed-size record per task, written into the caller's buffer.
 * Numbering mirrors enum task_state; the slot 0 (unused) never crosses ps
 * -- sys_ps skips it -- so it is not named here. */
enum lnxrm_task_state {
    LNXRM_TS_EMBRYO = 1,
    LNXRM_TS_RUNNABLE,
    LNXRM_TS_RUNNING,
    LNXRM_TS_SLEEPING,
    LNXRM_TS_ZOMBIE,
    LNXRM_TS_STOPPED
};

/* Task privilege tier, ordered by power: user < root < kxld.
 * The kernel's enum cred_kind aliases these values one for one. */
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
    /* what the task's user space costs right now, and the largest
     * it has ever been -- both in KiB of 4 KiB pages the kernel mapped
     * for that task.  `mem_kib` answers "who owns the RAM"; the pair
     * answers "who ballooned and shrank again".  0/0 means the task owns
     * no user pages (idle, or a slot waiting to be reused). */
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
