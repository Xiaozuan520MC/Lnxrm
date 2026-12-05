// SPDX-License-Identifier: Apache-2.0

#pragma once
#include <stdint.h>
#include <stddef.h>

#include <abi/lnxrm_abi.h>
#include <abi/lnxrm_dl.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

/* ---- syscall stubs ---------------------------------------------------- *
 * S3.2: every stub issues `syscall`, not `int 0x80`.  The kernel's
 * entry_SYSCALL_64 takes the number from rax and the arguments from
 * rdi rsi rdx r10 r8 r9 -- the Linux six-register layout -- and `syscall`
 * itself overwrites rcx (it parks RIP there) and r11 (RFLAGS), so both are
 * in every clobber list below.  Nothing else is disturbed, which is what
 * lets a two-argument stub leave rdx holding whatever it likes: handlers
 * only read the registers their own arity names. */

static inline long syscall1(long n, long a)
{
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a) : "rcx", "r11", "memory");
    return r;
}

/* `syscall` clobbers rcx/r11 only; the SysV arg regs rdi/rsi/rdx stay
 * usable for operands. */
static inline long syscall2(long n, long a, long b)
{
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b) : "rcx", "r11", "memory");
    return r;
}

static inline long sys_call3(long n, long a, long b, long c)
{
    long r;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return r;
}

/* Six arguments -- mmap's and dipc's shape.  They land in rdi, rsi, rdx,
 * r10, r8, r9, which is the Linux layout, what the kernel's frame reads
 * (h_mmap, h_dipc_recv/send) and exactly what `syscall` leaves untouched.
 * rdx has a constraint letter; r10, r8 and r9 do not, so those three are
 * pinned with register variables -- the documented idiom for "this operand
 * must be in that register", and the same one the libc syscall() wrappers
 * use.  rcx is a clobber here, not an operand: `syscall` overwrites it. */
static inline long sys_call6(long n, long a, long b, long c, long d, long e, long f)
{
    long r;
    register long arg4 asm("r10") = d;
    register long arg5 asm("r8") = e;
    register long arg6 asm("r9") = f;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(arg4), "r"(arg5), "r"(arg6)
                     : "rcx", "r11", "memory");
    return r;
}

static inline long kread(int fd, void *buf, size_t n)
{ return sys_call3(SYS_read, fd, (long)buf, n); }
static inline long kwrite(int fd, const void *buf, size_t n)
{ return sys_call3(SYS_write, fd, (long)buf, n); }
/* open takes (path, flags) only: this kernel has no permission bits to
 * pass along, so there is deliberately no mode argument. */
static inline long kopen(const char *p, int fl)
{ return syscall2(SYS_open, (long)p, fl); }
static inline long kclose(int fd)
{ return syscall1(SYS_close, fd); }
static inline long klseek(int fd, long off, int whence)
{ return sys_call3(SYS_lseek, fd, off, whence); }
static inline long kfork(void)
{ return syscall1(SYS_fork, 0); }
static inline long kexecve(const char *p, char **argv, char **envp)
{ return sys_call3(SYS_execve, (long)p, (long)argv, (long)envp); }
static inline void kexit(int c)
{
    syscall1(SYS_exit, c);
    for (;;);
}
static inline long kwaitpid(int pid, int *st, int fl)
{ return sys_call3(SYS_wait4, pid, (long)st, fl); }
static inline long kkill(long pid, long sig)
{ return sys_call3(SYS_kill, pid, sig, 0); }
static inline long kgetpid(void)
{ return syscall1(SYS_getpid, 0); }
static inline long kgetppid(void)
{ return syscall1(SYS_getppid, 0); }
/* Returns 0 on a full sleep, LNXRM_EINTR if a signal cut it short (the
 * remainder is then written to `rem` when it is non-NULL). */
static inline long ksleep_ms(long ms, struct lnxrm_timespec *rem)
{ return sys_call3(SYS_nanosleep, ms * 1000000L, 0, (long)rem); }
static inline long kps(struct lnxrm_ps_entry *buf, int max)
{ return sys_call3(SYS_ps, (long)buf, max, 0); }
static inline long kuname(struct lnxrm_utsname *u)
{ return syscall1(SYS_uname, (long)u); }
static inline long ksigaction(int sig, const struct lnxrm_sigaction *act,
                              struct lnxrm_sigaction *old)
{ return sys_call3(SYS_sigaction, sig, (long)act, (long)old); }
static inline long ksigprocmask(int how, const uint64_t *set, uint64_t *old)
{ return sys_call3(SYS_sigprocmask, how, (long)set, (long)old); }
static inline long ksigreturn(void)
{ return syscall1(SYS_sigreturn, 0); }
static inline long kbrk(long addr)
{ return sys_call3(SYS_brk, addr, 0, 0); }

/* 42/43: mmap/munmap.  mmap takes addr=0 (the kernel picks a page-aligned
 * base top-down in [MMAP_LO, MMAP_TOP)), a PROT mask, MAP_PRIVATE and
 * fd = -1: an anonymous range, recorded only -- each page is zeroed and
 * mapped on first touch, metered against the same 64 MiB quota as brk.
 * Returns the base, or a negative errno (EINVAL for a non-zero addr /
 * unaligned munmap, ENOMEM when no gap fits).  munmap's len is rounded up
 * to a page. */
static inline long kmmap(long len, int prot)
{ return sys_call6(SYS_mmap, 0, len, prot, LNXRM_MAP_PRIVATE, -1, 0); }

/* 42 with a file behind it.  `fd` must be a regular file opened for
 * reading (O_RDWR as well if MAP_SHARED is combined with PROT_WRITE) and
 * `offset` must be page-aligned; the mapping starts at the kernel-chosen
 * base like every other mmap, and the file's byte at `offset` is what the
 * first page holds.
 *
 *   MAP_SHARED  one frame per file page for the whole system: a store here
 *               is the file's, visible to every other mapping of that page
 *               and written back on munmap/exit/execve.
 *   MAP_PRIVATE a frame of your own: a store is this process's and is
 *               discarded with the mapping (POSIX copy-on-write).
 *
 * Returns the base, or EBADF (no such fd / not a file), EACCES (shared and
 * writable but the descriptor is read-only), EINVAL (bad flags, unaligned
 * offset, anonymous with a non-zero offset) or ENOMEM (no gap fits). */
static inline long kmmap_file(long len, int prot, int flags, int fd, long offset)
{ return sys_call6(SYS_mmap, 0, len, prot, flags, fd, offset); }

/* 42 with a caller-chosen address.  MAP_FIXED turns addr from a hint into
 * a demand: the kernel places the mapping there or refuses with EINVAL --
 * it never picks somewhere else, and never maps over a range that is
 * already taken.  A loader needs exactly that, because a shared object's
 * segments have to land at their link-time offsets from a base it chose
 * and a mapping at some other address would be a different program.
 * Returns the address, or EINVAL (unaligned, outside [MMAP_LO, MMAP_TOP),
 * or colliding with an existing mapping). */
static inline long kmmap_fixed(long addr, long len, int prot, int flags, int fd,
                               long offset)
{ return sys_call6(SYS_mmap, addr, len, prot, flags, fd, offset); }
static inline long kmunmap(long addr, long len)
{ return sys_call3(SYS_munmap, addr, len, 0); }
/* 44: mprotect -- re-protect [addr, addr+len) (len rounds up to a page).
 * Works on ANY user range, mmap'd or not: pages that are present change
 * now (W and NX), untouched mmap pages change through their VMA so the
 * demand pager maps them with the new prot on first touch.  Granting write
 * to a frame another owner also holds MARKS it copy-on-write instead of
 * copying -- the copy happens on the next write -- so this never allocates
 * a frame.  Returns 0, EINVAL for an unaligned/empty/out-of-range ask, or
 * ENOMEM when some page in the range is neither mapped nor claimed. */
static inline long kmprotect(long addr, long len, int prot)
{ return sys_call3(SYS_mprotect, addr, len, prot); }

/* Set up by crt0 from the envp vector the kernel placed on the stack. */
extern char **environ;
static inline long kdup2(int a, int b)
{ return sys_call3(SYS_dup2, a, b, 0); }
static inline long kgetdent(int fd, struct lnxrm_dirent *e, size_t len)
{ return sys_call3(SYS_getdent, fd, (long)e, len); }
static inline long kdiskinfo(void *buf, int max)
{ return sys_call3(SYS_diskinfo, (long)buf, max, 0); }
static inline long kmkdir(const char *path)
{ return syscall1(SYS_mkdir, (long)path); }
static inline long kunlink(const char *path)
{ return syscall1(SYS_unlink, (long)path); }
static inline long krmdir(const char *path)
{ return syscall1(SYS_rmdir, (long)path); }
static inline long krename(const char *oldpath, const char *newpath)
{ return sys_call3(SYS_rename, (long)oldpath, (long)newpath, 0); }

/* M3: names with more than one reference.  `target` is the symlink's
 * content, not a path this process resolves. */
static inline long ksymlink(const char *target, const char *path)
{ return syscall2(SYS_symlink, (long)target, (long)path); }
static inline long klink(const char *oldpath, const char *newpath)
{ return syscall2(SYS_link, (long)oldpath, (long)newpath); }
/* readlink: returns the bytes copied, no terminator; EINVAL when `path`
 * is not a symlink. */
static inline long kreadlink(const char *path, char *buf, size_t n)
{ return sys_call3(SYS_readlink, (long)path, (long)buf, n); }

/* stat 45: a file's metadata without opening it -- st_mode tells type and
 * (as far as this filesystem stores them) permissions, st_ino is stable
 * for the file, st_size is the length it has RIGHT NOW (not the one an
 * open had at the time).  Kernel struct, same bytes ring 0 fills. */
static inline long kstat(const char *path, struct lnxrm_stat *st)
{ return syscall2(SYS_stat, (long)path, (long)st); }

/* lstat: stat without following a symlink in the last component. */
static inline long klstat(const char *path, struct lnxrm_stat *st)
{ return syscall2(SYS_lstat, (long)path, (long)st); }

/* gettimeofday 46: seconds since 1970-01-01 UTC plus microseconds.
 * `tz` may be NULL (the normal case) -- the kernel writes zeros there
 * either way, because it keeps no DST rule of its own. */
static inline long kgettimeofday(struct lnxrm_timeval *tv, struct lnxrm_timezone *tz)
{ return syscall2(SYS_gettimeofday, (long)tv, (long)tz); }

/* C27: every cached dirty sector reaches its device before this answers. */
static inline long ksync(void)
{ return syscall1(SYS_sync, 0); }

/* shutdown(57): halt / power off / reset.  cmd is one of LNXRM_RB_* from
 * lnxrm_abi.h.  Gated CAP_SYS_ADMIN; the success path never returns. */
static inline long kshutdown(int cmd)
{ return syscall1(SYS_shutdown, (long)cmd); }

/* mount(58)/umount(59): explicit namespace control, CAP_SYS_ADMIN.
 * mount resolves `dev` (a name from diskinfo/ldisk) and probes ONLY ext2 or
 * FAT32 on that exact device; anything else answers -EINVAL.  "/" is the
 * boot root: neither call can detach it. */
static inline long kmount(const char *dev, const char *dir)
{ return syscall2(SYS_mount, (long)dev, (long)dir); }
static inline long kumount(const char *dir)
{ return syscall1(SYS_umount, (long)dir); }

/* chdir(49): move THIS task's working directory.  A shell's `cd` is a
 * builtin because of exactly this: a forked child would chdir its own
 * copy and take it along on exit, leaving the parent where it was. */
static inline long kchdir(const char *path)
{ return syscall1(SYS_chdir, (long)path); }

/* getcwd(50): the cwd, NUL-terminated, into buf.  0 on success,
 * LNXRM_ERANGE when len is too small to hold it. */
static inline long kgetcwd(char *buf, size_t len)
{ return syscall2(SYS_getcwd, (long)buf, (long)len); }

/* pipe 47: a unidirectional byte stream.  Writes fds[0] (read end) and
 * fds[1] (write end) and answers 0, or a negative errno (EFAULT when
 * `fds` is not a writable user address, EMFILE when fewer than two
 * descriptor slots are free, ENOMEM when the pipe cannot be allocated).
 * read() on the write end and write() on the read end are EBADF.  A read
 * on an empty pipe waits for a writer and answers 0 once every write end
 * is closed; a write whose readers are all gone answers EPIPE (this
 * kernel has no SIGPIPE number to raise alongside it). */
static inline long kpipe(int fds[2])
{ return syscall1(SYS_pipe, (long)fds); }

/* dipc_open(53): attach to a driver channel that the KERNEL created --
 * there is no dipc_create call, because which drivers exist is a kernel
 * decision, not a process's, and eight channels is the whole table.
 * `flags` must be 0 (a channel has no mode or creation flag to choose).
 *
 * Returns the descriptor, or -EACCES (this row carries CAP_SYS_ADMIN, and
 * root holds it by construction), -ENOENT (no such channel), -EINVAL (empty
 * name, interior '/', a non-zero flag), -ENAMETOOLONG (32 bytes or more) or
 * -EMFILE.  The descriptor is an ordinary one: kmmap_file() maps the
 * channel's ring page, fork() hands it along, close() releases it -- and
 * read()/write() on it are EBADF, because the bytes live in the ring, not
 * behind a cursor. */
static inline long kdipc_open(const char *name, long flags)
{ return syscall2(SYS_dipc_open, (long)name, flags); }

/* dipc_recv(54): take up to `len` bytes (1..LNXRM_DIPC_RECV_MAX) out of the
 * channel and into buf.  Returns the count (>= 1), -EAGAIN when the ring is
 * empty and LNXRM_DIPC_NONBLOCK was passed, -EINTR when an actionable signal
 * cut the wait short, or -EINVAL (len 0 or too large, an unknown flag),
 * -EFAULT (buf not writable), -EBADF (not a channel).  Blocking on an empty
 * channel is the default -- the driver's main loop lives here. */
static inline long kdipc_recv(int fd, void *buf, size_t len, long flags)
{ return sys_call6(SYS_dipc_recv, fd, (long)buf, (long)len, flags, 0, 0); }

/* dipc_send(55): the driver's answer -- `len` bytes (1..1024) handed to the
 * sink this channel was created with, which is kernel code.  Returns what
 * the sink returned, or -EINVAL (len 0 or too large, a flag, or a channel
 * with no sink), -EFAULT, -EBADF.  Flags must be 0. */
static inline long kdipc_send(int fd, const void *buf, size_t len, long flags)
{ return sys_call6(SYS_dipc_send, fd, (long)buf, (long)len, flags, 0, 0); }

/* PS/2 bus broker (60..65, S4.3): the ring3 keyboard/mouse drivers own
 * their device's reset/probe/protocol; these calls are the only way they
 * touch the i8042.  `role` is LNXRM_PS2_KBD or LNXRM_PS2_MOUSE.
 *
 * claim masks that role's IRQ (so init replies are not eaten) and may
 * answer -EAGAIN while the other role is still initializing -- retry a
 * few times with ksleep_ms().  read answers one reply byte, -EAGAIN when
 * the port is empty (poll), or -EACCES when this task does not own the
 * role.  write sends one byte to 0x60 (mouse gets the 0xD4 prefix);
 * cmd writes 0x64.  irq(role, 1) ends init and unmasks the IRQ; release
 * restores the kernel fallback and is also implied by process exit. */
static inline long kps2_claim(int role)
{ return syscall1(SYS_ps2_claim, role); }
static inline long kps2_release(int role)
{ return syscall1(SYS_ps2_release, role); }
static inline long kps2_cmd(int role, int val)
{ return syscall2(SYS_ps2_cmd, role, val); }
static inline long kps2_write(int role, int val)
{ return syscall2(SYS_ps2_write, role, val); }
static inline long kps2_read(int role)
{ return syscall1(SYS_ps2_read, role); }
static inline long kps2_irq(int role, int on)
{ return syscall2(SYS_ps2_irq, role, on); }

/* arch_prctl(56): the TLS door (S3.4).  `code` is one of the LNXRM_ARCH_* * values from lnxrm_abi.h -- Linux's own numbering -- and `addr` is the
 * segment base to install (SET_*) or a user buffer that receives the
 * current one (GET_*), which is exactly Linux arch_prctl's shape.
 *
 * The base lands on FS for SET_FS, because that is where the System V thread
 * pointer lives and where a compiler lowering `__thread` will read it; GS is
 * the register swapgs owns at every kernel boundary, so it takes a different
 * route into the kernel (see h_arch_prctl).  Returns 0, -EACCES (addr at or
 * above USER_MAX_VMA -- the kernel's half of the address space) or -EINVAL
 * (an unknown code); GET_* answers -EFAULT for a buffer the kernel cannot
 * write. */
static inline long karch_prctl(int code, u64 addr)
{ return syscall2(SYS_arch_prctl, code, (long)addr); }

/* keyboard 34-36: get drains one buffered key (EAGAIN when empty),
 * inject types bytes on the console's behalf -- both CAP_SYS_ADMIN;
 * info is the open counter reader (32-byte struct, see lnxrm_abi.h) */
static inline long kkbd_get(void)
{ return syscall1(SYS_kbd_get, 0); }
static inline long kkbd_inject(const char *s, u32 len)
{ return syscall2(SYS_kbd_inject, (long)s, (long)len); }
static inline long kkbd_info(struct lnxrm_kbd_info *k)
{ return syscall1(SYS_kbd_info, (long)k); }

static inline long kmouse_get(struct lnxrm_mouse_state *m)
{ return syscall1(SYS_mouse_get, (long)m); }

static inline long kmouse_info(struct lnxrm_mouse_info *m)
{ return syscall1(SYS_mouse_info, (long)m); }

/* unified input event queue 39-40: one stream over both input producers
 * (keyboard makes with their modifier flags, relative motion, button
 * changes, wheel) -- the compositor's read surface.  pop answers 1 and
 * fills the 24-byte event, EAGAIN when empty, EACCES without
 * CAP_SYS_ADMIN (raw keys ride inside); info is the open reader. */
static inline long kinput_pop(struct lnxrm_input_event *e)
{ return syscall1(SYS_input_pop, (long)e); }
static inline long kinput_info(struct lnxrm_input_info *i)
{ return syscall1(SYS_input_info, (long)i); }
/* unified input event queue 41: blocking pop.  Returns 1 (event copied),
 * LNXRM_EAGAIN (ms==0, empty queue), LNXRM_EINTR (signal), 0 (timeout),
 * -EACCES (no CAP_SYS_ADMIN), -EFAULT (bad pointer).  ms is milliseconds;
 * (u64)-1 waits for an event or a signal only. */
static inline long kinput_wait(struct lnxrm_input_event *e, u64 ms)
{ return syscall2(SYS_input_wait, (long)e, (long)ms); }

/* Drop (or, as root, set) this process's uid.  Root may name any uid;
 * naming a uid other than 0 clears the tier to user and every capability
 * with it -- irreversible from there, which is what makes the T-031
 * checkpoints below reachable from a test. */
static inline long ksetuid(u32 uid)
{ return syscall1(SYS_setuid, (long)uid); }

/* framebuffer (colours are true-colour 0x00RRGGBB, see framebuffer.h) */
static inline long kfb_info(struct lnxrm_fb_info *info)
{ return syscall1(SYS_fb_info, (long)info); }
static inline long kfb_clear(u32 color)
{ return syscall1(SYS_fb_clear, (long)color); }
static inline long kfb_fill(struct lnxrm_fb_rect *r)
{ return syscall1(SYS_fb_fill, (long)r); }
static inline long kfb_char(struct lnxrm_fb_char *c)
{ return syscall1(SYS_fb_char, (long)c); }
static inline long kfb_puts(struct lnxrm_fb_str *s)
{ return syscall1(SYS_fb_puts, (long)s); }
/* publish the back surface: draw a frame with the calls above, then flip
 * once so it lands as one frame (no-op cost-wise when nothing drew) */
static inline long kfb_flip(void) { return syscall1(SYS_fb_flip, 0); }

/* ---- mini libc ---- */
size_t xstrlen(const char *);
void xputs(const char *);
void xprinti(long v);
void xphex(u64 v);

/* ---- dlopen (P3) ------------------------------------------------------- *
 * Implemented by ld.so; these wrappers dispatch through the vtable the
 * loader fills at startup.  RTLD_* values live in abi/lnxrm_dl.h. */
void *dlopen(const char *path, int flags);
void *dlsym(void *handle, const char *name);
int dlclose(void *handle);
const char *dlerror(void);

/* formatted-ish print: supports %s %d %u %x %% via varargs */
void xprintf(const char *fmt, ...);

static inline void putc_(char c)
{ kwrite(1, &c, 1); }
