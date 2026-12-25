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
#include <stdint.h>
#include <stddef.h>

#include <uapi/lnxrm_abi.h>
#include <uapi/lnxrm_dl.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

/* ---- syscall stubs ---------------------------------------------------- *
 * Every stub issues `syscall`, not `int 0x80`.  The kernel's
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

static inline long sys_call5(long n, long a, long b, long c, long d, long e)
{
    long r;
    register long arg4 asm("r10") = d;
    register long arg5 asm("r8") = e;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(arg4), "r"(arg5)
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
/* swapon(73)/swapoff(74): swap comes up only via swapon, one area at a time. */
static inline long kswapon(const char *path)
{ return syscall2(SYS_swapon, (long)path, 0); }
static inline long kswapoff(void)
{ return syscall1(SYS_swapoff, 0); }
/* futex(49): wait until *uaddr changes from `val` (op WAIT), or wake up to
 * `val` sleepers on it (op WAKE).  Keyed on (mm, uaddr), so threads of one
 * process meet here and two processes never do.  The kernel reads all six
 * arguments (REQUEUE's count lives in the fourth), so the unused ones are
 * passed as zero rather than left as whatever registers held. */
static inline long kfutex(int *uaddr, long op, long val)
{ return sys_call6(SYS_futex, (long)uaddr, op, val, 0, 0, 0); }
/* The six-argument shape: REQUEUE(uaddr, op, nr_wake, nr_requeue, uaddr2)
 * and CMP_REQUEUE(..., expected).  `nr_requeue` rides in the fourth slot
 * (the `timeout` position) exactly as Linux arranges it, and the return is
 * the number of waiters WOKEN. */
static inline long kfutex6(int *uaddr, long op, long val, long val2, int *uaddr2,
                           long val3)
{
    return sys_call6(SYS_futex, (long)uaddr, op, val, val2, (long)uaddr2, val3);
}
/* clone(48): flags, child stack top, parent-set-tid, child-set-tid, tls.
 * `stack` is the child's %rsp on entry (0 keeps the caller's, which is what
 * a plain fork-style clone wants); the child resumes after the syscall with
 * rax = 0. */
static inline long kclone(long flags, void *stack, int *ptid, int *ctid, void *tls)
{
    return sys_call5(SYS_clone, flags, (long)stack, (long)ptid, (long)ctid, (long)tls);
}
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

/* Names with more than one reference.  `target` is the symlink's
 * content, not a path this process resolves. */
static inline long ksymlink(const char *target, const char *path)
{ return syscall2(SYS_symlink, (long)target, (long)path); }
static inline long klink(const char *oldpath, const char *newpath)
{ return syscall2(SYS_link, (long)oldpath, (long)newpath); }
/* readlink: returns the bytes copied, no terminator; EINVAL when `path`
 * is not a symlink. */
static inline long kreadlink(const char *path, char *buf, size_t n)
{ return sys_call3(SYS_readlink, (long)path, (long)buf, n); }

/* stat 31: a file's metadata without opening it -- st_mode tells type and
 * (as far as this filesystem stores them) permissions, st_ino is stable
 * for the file, st_size is the length it has RIGHT NOW (not the one an
 * open had at the time).  Kernel struct, same bytes ring 0 fills. */
static inline long kstat(const char *path, struct lnxrm_stat *st)
{ return syscall2(SYS_stat, (long)path, (long)st); }

/* lstat: stat without following a symlink in the last component. */
static inline long klstat(const char *path, struct lnxrm_stat *st)
{ return syscall2(SYS_lstat, (long)path, (long)st); }

/* gettimeofday 32: seconds since 1970-01-01 UTC plus microseconds.
 * `tz` may be NULL (the normal case) -- the kernel writes zeros there
 * either way, because it keeps no DST rule of its own. */
static inline long kgettimeofday(struct lnxrm_timeval *tv, struct lnxrm_timezone *tz)
{ return syscall2(SYS_gettimeofday, (long)tv, (long)tz); }

/* every cached dirty sector reaches its device before this answers. */
static inline long ksync(void)
{ return syscall1(SYS_sync, 0); }

/* shutdown(40): halt / power off / reset.  cmd is one of LNXRM_RB_* from
 * lnxrm_abi.h.  Gated CAP_SYS_ADMIN; the success path never returns. */
static inline long kshutdown(int cmd)
{ return syscall1(SYS_shutdown, (long)cmd); }

/* reboot(34): the older no-argument door, kept as an alias of
 * shutdown(LNXRM_RB_REBOOT) so every number in the table has a wrapper.
 * Same CAP_SYS_ADMIN gate; it never returns either. */
static inline long kreboot(void)
{ return syscall1(SYS_reboot, 0); }

/* mount(41)/umount(42): explicit namespace control, CAP_SYS_ADMIN.
 * mount resolves `dev` (a name from diskinfo/ldisk) and probes ONLY ext2 or
 * FAT32 on that exact device; anything else answers -EINVAL.  "/" is the
 * boot root: neither call can detach it. */
static inline long kmount(const char *dev, const char *dir)
{ return syscall2(SYS_mount, (long)dev, (long)dir); }
static inline long kumount(const char *dir)
{ return syscall1(SYS_umount, (long)dir); }

/* shm_open(37)/shm_unlink(38): named shared-memory objects.  `flags` takes
 * the O_* bits, `size` sizes the object on creation; every open of the same
 * name maps the same frames.  unlink drops the name, the object lives until
 * the last descriptor closes. */
static inline long kshm_open(const char *name, int flags, u64 size)
{ return sys_call3(SYS_shm_open, (long)name, flags, (long)size); }
static inline long kshm_unlink(const char *name)
{ return syscall1(SYS_shm_unlink, (long)name); }

/* chdir(35): move THIS task's working directory.  A shell's `cd` is a
 * builtin because of exactly this: a forked child would chdir its own
 * copy and take it along on exit, leaving the parent where it was. */
static inline long kchdir(const char *path)
{ return syscall1(SYS_chdir, (long)path); }

/* getcwd(36): the cwd, NUL-terminated, into buf.  0 on success,
 * LNXRM_ERANGE when len is too small to hold it. */
static inline long kgetcwd(char *buf, size_t len)
{ return syscall2(SYS_getcwd, (long)buf, (long)len); }

/* pipe 33: a unidirectional byte stream.  Writes fds[0] (read end) and
 * fds[1] (write end) and answers 0, or a negative errno (EFAULT when
 * `fds` is not a writable user address, EMFILE when fewer than two
 * descriptor slots are free, ENOMEM when the pipe cannot be allocated).
 * read() on the write end and write() on the read end are EBADF.  A read
 * on an empty pipe waits for a writer and answers 0 once every write end
 * is closed; a write whose readers are all gone answers EPIPE (this
 * kernel has no SIGPIPE number to raise alongside it). */
static inline long kpipe(int fds[2])
{ return syscall1(SYS_pipe, (long)fds); }

/* arch_prctl(39): the TLS door.  `code` is one of the LNXRM_ARCH_* * values from lnxrm_abi.h -- Linux's own numbering -- and `addr` is the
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

/* Drop (or, as root, set) this process's uid.  Root may name any uid;
 * naming a uid other than 0 clears the tier to user and every capability
 * with it irreversible from there, which is what makes the
 * checkpoints below reachable from a test. */
static inline long ksetuid(u32 uid)
{ return syscall1(SYS_setuid, (long)uid); }

/* ---- permission model (50..72) ----
 *
 * The identity read-back, the POSIX set-id transitions, group membership,
 * umask, and the calls that change or interrogate a file's owner/mode.
 * openat is the O_CREAT door that carries a mode; faccessat is access's
 * AT_ form (only AT_FDCWD is honoured). */
static inline long kgetuid(void) { return syscall1(SYS_getuid, 0); }
static inline long kgeteuid(void) { return syscall1(SYS_geteuid, 0); }
static inline long kgetgid(void) { return syscall1(SYS_getgid, 0); }
static inline long kgetegid(void) { return syscall1(SYS_getegid, 0); }
static inline long ksetgid(u32 gid)
{ return syscall1(SYS_setgid, (long)gid); }
static inline long kseteuid(u32 uid)
{ return syscall1(SYS_seteuid, (long)uid); }
static inline long ksetegid(u32 gid)
{ return syscall1(SYS_setegid, (long)gid); }
static inline long ksetreuid(u32 r, u32 e)
{ return syscall2(SYS_setreuid, (long)r, (long)e); }
static inline long ksetregid(u32 r, u32 e)
{ return syscall2(SYS_setregid, (long)r, (long)e); }
static inline long ksetresuid(u32 r, u32 e, u32 s)
{ return sys_call3(SYS_setresuid, (long)r, (long)e, (long)s); }
static inline long ksetresgid(u32 r, u32 e, u32 s)
{ return sys_call3(SYS_setresgid, (long)r, (long)e, (long)s); }
static inline long kgetgroups(int size, u32 *list)
{ return syscall2(SYS_getgroups, size, (long)list); }
static inline long ksetgroups(int size, const u32 *list)
{ return syscall2(SYS_setgroups, size, (long)list); }
static inline long kumask(u32 mask)
{ return syscall1(SYS_umask, (long)mask); }
static inline long kchmod(const char *path, u32 mode)
{ return syscall2(SYS_chmod, (long)path, (long)mode); }
static inline long kfchmod(int fd, u32 mode)
{ return syscall2(SYS_fchmod, fd, (long)mode); }
static inline long kchown(const char *path, u32 uid, u32 gid)
{ return sys_call3(SYS_chown, (long)path, (long)uid, (long)gid); }
static inline long kfchown(int fd, u32 uid, u32 gid)
{ return sys_call3(SYS_fchown, fd, (long)uid, (long)gid); }
static inline long klchown(const char *path, u32 uid, u32 gid)
{ return sys_call3(SYS_lchown, (long)path, (long)uid, (long)gid); }
static inline long kaccess(const char *path, int mode)
{ return syscall2(SYS_access, (long)path, mode); }
static inline long kfstat(int fd, struct lnxrm_stat *st)
{ return syscall2(SYS_fstat, fd, (long)st); }
static inline long kopenat(int dirfd, const char *path, int flags, int mode)
{ return sys_call6(SYS_openat, dirfd, (long)path, flags, mode, 0, 0); }
static inline long kfaccessat(int dirfd, const char *path, int mode, int flags)
{ return sys_call6(SYS_faccessat, dirfd, (long)path, mode, flags, 0, 0); }

/* ---- ioctl(47) --------------------------------------------------------
 * The dispatcher interprets neither scalar: a device owns its whole command
 * space.  /dev/fb0 is the first device with requests, so the framebuffer
 * helpers below all reach it through this one door. */
static inline long kioctl(int fd, u64 req, u64 arg)
{ return sys_call3(SYS_ioctl, fd, (long)req, (long)arg); }

/* ---- framebuffer (colours are true-colour 0x00RRGGBB) ----------------
 * CAP_FB is checked when /dev/fb0 is opened, so a program opens one
 * descriptor with kfb_open() and draws through it.  `fd` is that
 * descriptor (any descriptor naming the device works). */
static inline long kfb_open(void)
{ return kopen("/dev/fb0", 2); } /* 2 == O_RDWR */
static inline long kfb_info(int fd, struct lnxrm_fb_info *info)
{ return kioctl(fd, LNXRM_FBIO_INFO, (u64)info); }
static inline long kfb_clear(int fd, u32 color)
{ return kioctl(fd, LNXRM_FBIO_CLEAR, (u64)color); }
static inline long kfb_fill(int fd, struct lnxrm_fb_rect *r)
{ return kioctl(fd, LNXRM_FBIO_FILL, (u64)r); }
static inline long kfb_char(int fd, struct lnxrm_fb_char *c)
{ return kioctl(fd, LNXRM_FBIO_CHAR, (u64)c); }
static inline long kfb_puts(int fd, struct lnxrm_fb_str *s)
{ return kioctl(fd, LNXRM_FBIO_PUTS, (u64)s); }
/* publish the back surface: draw a frame with the calls above, then flip
 * once so it lands as one frame (no-op cost-wise when nothing drew) */
static inline long kfb_flip(int fd)
{ return kioctl(fd, LNXRM_FBIO_FLIP, 0); }

/* ---- mmap + direct write: the blit path -------------------------------
 *
 * The kernel describes the stored pixel once (kfb_layout) and never assumes
 * a colour format; a program maps the back surface and packs 0x00RRGGBB
 * into that description itself.  kfb_pack_px() is that packing for any
 * layout the descriptor can name -- truecolour of any channel order, or the
 * paletted 8bpp cube.
 *
 *   long fd = kfb_open();
 *   struct lnxrm_fb_layout l;
 *   if (kfb_layout(fd, &l) < 0) ...
 *   void *fb = kfb_map(fd, (long)l.pitch * l.height);
 *   kfb_blit(fd, fb, &l, rgb, x, y, w, h, w);  // src rows hold w u32 each
 *   kfb_unmap(fb, (long)l.pitch * l.height);
 *
 * 0x00RRGGBB -> the stored pixel.  Everything comes from the descriptor:
 * channel position/width in `l`, and the cube table for paletted modes. */
static inline u32 kfb_pack_px(const struct lnxrm_fb_layout *l, u32 rgb)
{
    u32 r = (rgb >> 16) & 0xff, g = (rgb >> 8) & 0xff, b = rgb & 0xff;
    if (l->kind == LNXRM_FB_KIND_INDEXED) {
        /* nearest of {0,55,95,135,175,215}, first wins a tie -- the same
         * quantisation fb_rgb_px() uses for the text console's pixels. */
        static const u8 lv[6] = {0, 55, 95, 135, 175, 215};
        u32 rl = 0, gl = 0, bl = 0;
        int rd = 0x7fffffff, gd = 0x7fffffff, bd = 0x7fffffff;
        for (u32 i = 0; i < 6; i++) {
            int d = (int)lv[i] - (int)r; if (d < 0) d = -d;
            if (d < rd) { rd = d; rl = i; }
            d = (int)lv[i] - (int)g; if (d < 0) d = -d;
            if (d < gd) { gd = d; gl = i; }
            d = (int)lv[i] - (int)b; if (d < 0) d = -d;
            if (d < bd) { bd = d; bl = i; }
        }
        return 16u + 36u * rl + 6u * gl + bl;
    }
    u32 px = 0;
    if (l->r_size)
        px |= ((r >> (8 - l->r_size)) & ((1u << l->r_size) - 1)) << l->r_pos;
    if (l->g_size)
        px |= ((g >> (8 - l->g_size)) & ((1u << l->g_size) - 1)) << l->g_pos;
    if (l->b_size)
        px |= ((b >> (8 - l->b_size)) & ((1u << l->b_size) - 1)) << l->b_pos;
    return px;
}

static inline long kfb_layout(int fd, struct lnxrm_fb_layout *l)
{ return kioctl(fd, LNXRM_FBIO_LAYOUT, (u64)l); }
static inline long kfb_present(int fd, struct lnxrm_fb_rect *r)
{ return kioctl(fd, LNXRM_FBIO_PRESENT, (u64)r); }
/* Map the whole back surface (MAP_SHARED, read/write) or NULL.  NULL also
 * means single-buffered mode: there is no back surface to map. */
void *kfb_map(int fd, long bytes);
long kfb_unmap(void *fb, long bytes);
/* Write the `w`x`h` 0x00RRGGBB block at (x,y) into the mapping and present
 * that box.  `src` rows are `src_pitch` u32 apart (0 = tight, w).  Refuses a
 * box outside the mode rather than clipping it.  Returns 0 or a negative
 * errno (EINVAL from either check, or whatever PRESENT answered). */
long kfb_blit(int fd, void *fb, const struct lnxrm_fb_layout *l, const u32 *src,
              u32 x, u32 y, u32 w, u32 h, u32 src_pitch);

/* ---- driver metadata (.km) ---------------------------------------------
 *
 * A module describes itself with one fixed-layout record in its own
 * section, so the record travels with the binary and cannot drift from it
 * (no side file to forget).  init finds it by scanning the file for
 * LNXRM_KMOD_MAGIC -- section order is the linker's business, so it may sit
 * anywhere in the image, and no ELF parsing is needed.
 *
 * The fields are hints for the service manager: what to call this module,
 * which device nodes must exist before it is started, extra argv words, and
 * ordering.  They are NOT an authority: the kernel still decides whether an
 * open succeeds (claim, role gate, command whitelist). */
#define LNXRM_KMOD_MAGIC "LKMOD001"
#define LNXRM_KMOD_VERSION 1

/* flags */
#define LNXRM_KMOD_MANAGED 0x0001u /* init restarts this process if it dies */

struct lnxrm_kmod_meta {
    char magic[sizeof(LNXRM_KMOD_MAGIC)]; /* the 8 bytes plus their NUL */
    u16 version;
    u16 size;          /* sizeof this record: a mismatch means "untrusted" */
    char name[24];     /* module identity; defaults to the file name */
    char requires[96]; /* comma-separated /dev paths that must exist */
    char args[64];     /* whitespace-separated extra argv words */
    int16_t priority;  /* lower starts first; equal keeps directory order */
    u16 flags;         /* LNXRM_KMOD_MANAGED */
};

/* One module's declaration.  Invoke once at file scope; the length checks
 * are compile-time so a too-long string is a build error, not a silently
 * truncated requirement. */
#define LNXRM_KMOD_META(nm, req, av, prio, fl)                                 \
    _Static_assert(sizeof(nm) <= sizeof(((struct lnxrm_kmod_meta *)0)->name),   \
                   "kmod name too long");                                      \
    _Static_assert(sizeof(req) <= sizeof(((struct lnxrm_kmod_meta *)0)->requires), \
                   "kmod requires too long");                                  \
    _Static_assert(sizeof(av) <= sizeof(((struct lnxrm_kmod_meta *)0)->args),   \
                   "kmod args too long");                                      \
    static const struct lnxrm_kmod_meta lnxrm_kmod_meta_                       \
        __attribute__((used, section(".kmod_meta"))) = {                       \
            .magic = LNXRM_KMOD_MAGIC,                                         \
            .version = LNXRM_KMOD_VERSION,                                     \
            .size = (u16)sizeof(struct lnxrm_kmod_meta),                       \
            .name = nm,                                                        \
            .requires = req,                                                   \
            .args = av,                                                        \
            .priority = (int16_t)(prio),                                       \
            .flags = (u16)(fl),                                                \
    }

/* Read the record of an open .km file.  1: valid record copied to `out`;
 * 0: no record (a module that predates the manifest -- still spawnable);
 * -1: a record exists but cannot be trusted (version/size/termination). */
int kmod_meta_read(int fd, struct lnxrm_kmod_meta *out);

/* ---- mini libc ---- */
size_t xstrlen(const char *);
void xputs(const char *);
void xprinti(long v);
void xphex(u64 v);

/* ---- dlopen (P3) ------------------------------------------------------- *
 * Implemented by ld.so; these wrappers dispatch through the vtable the
 * loader fills at startup.  RTLD_* values live in uapi/lnxrm_dl.h. */
void *dlopen(const char *path, int flags);
void *dlsym(void *handle, const char *name);
int dlclose(void *handle);
const char *dlerror(void);

/* formatted-ish print: supports %s %d %u %x %% via varargs */
void xprintf(const char *fmt, ...);

static inline void putc_(char c)
{ kwrite(1, &c, 1); }
