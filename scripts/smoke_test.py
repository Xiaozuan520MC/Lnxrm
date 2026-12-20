#!/usr/bin/env python3
# Copyright 2026 Xiaozuan520MC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""lnxrm end-to-end gate: host build-script tests + build + QEMU boot + matrix.

`make smoke` is the ONE test entry point.  It runs, in order:

    host scripts  unit tests for scripts/bzimage.py (check / patch)
    1/6 toolchain required host tools are on PATH
    2/6 build     make all + disk image (skipped with --no-build)
    3/6 artifacts bzImage boot header, vmlinux symbols, ext2 image, user ELFs
    4/6 boot      headless QEMU, ordered markers on the serial console
    5/6 shell     drive /bin/sh over serial: ls, cat, systest
    6/6 forged ext2 boot a copy of the image whose /CYC directory record is
                   forged and require the driver to report it and keep running
    matrix        q35+KVM (when /dev/kvm is usable), the 128/2048 MiB memory
                  tiers, a second disk mounted at /mnt, and a GRUB/ISO boot.
                  Each flavour runs the full boot markers and the same
                  shell/systest steps; the forged-ext2 phase stays on the
                  default flavour because it is about corrupted images, not
                  about the boot shape.

A host facility the machine cannot offer (no usable KVM, no grub-mkrescue)
is SKIPped and listed in the verdict -- never silently dropped.  A plain
`make smoke` therefore covers the build scripts, the default boot and every
boot shape; there is no second target.

Usage:
    scripts/smoke_test.py [--no-build] [--clean] [--timeout SECS] [--jobs N]
                           [--smp N] [--qemu-args "-extra qemu flags"]

--smp N picks the guest CPU count (default 2) and adjusts the ordered boot
markers to match, which is what the separate scripts/smoke_smp1.py existed
for: two markers assume a second CPU (the AP must print its CR0/CR4, and the
kernel must count 2 online), so `--qemu-args "-smp 1"` could never get past
phase 4.  Run `--smp 1` for that half -- same script, same phases, same
systest tag set.

Exit status is 0 only when every check passed.  The full serial transcript
is kept in build/smoke/serial.log, or build/smoke/serial-smpN.log when the
run is not the -smp 2 default (so the two do not overwrite each other); a
matrix flavour writes build/smoke/serial-<flavour>.log.
"""

import argparse
import io
import os
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
SMOKE_DIR = os.path.join(BUILD, "smoke")
SERIAL_LOG = os.path.join(SMOKE_DIR, "serial.log")

def serial_log_path(smp, flavour="default"):
    """Transcript path for one boot flavour.

    The -smp 2 default keeps serial.log, the name other tooling greps; every
    other CPU count gets its own file so running one flavour does not
    silently overwrite the transcript of the other.  A matrix flavour gets a
    name of its own, so "the 128 MiB boot" and "the ISO boot" leave separate
    evidence behind."""
    if flavour == "default":
        return SERIAL_LOG if smp == 2 else os.path.join(
            SMOKE_DIR, "serial-smp%d.log" % smp)
    stem = "serial-%s" % flavour
    if smp != 2:
        stem += "-smp%d" % smp
    return os.path.join(SMOKE_DIR, stem + ".log")

BZIMAGE = os.path.join(BUILD, "bzImage")
VMLINUX = os.path.join(BUILD, "vmlinux.elf")
DISK = os.path.join(BUILD, "disk.img")
ISO = os.path.join(BUILD, "lnxrm.iso")  # the Makefile's imageiso target

class Flavour:
    """One boot configuration in the matrix.

    `default` is exactly what a plain `make smoke` has always run: q35 + TCG
    + -kernel + one disk + the caller's -m/-smp.  The matrix adds the shapes
    a plain run does not cover: q35+KVM (make run's default when /dev/kvm is
    usable), the memory tiers, a second disk, and a GRUB/ISO boot.  `name`
    names the transcript so no flavour overwrites another's evidence;
    `extra_markers` are serial lines a flavour must also show (the dual-disk
    mount line), and `cpu` exists because a KVM guest has to name the host
    model -- qemu64 is a TCG model."""

    def __init__(self, name, mem, smp, qemu_args, boot="kernel", iso=None,
                 extra_disks=(), extra_markers=(), cpu="qemu64,+smep,+smap"):
        self.name = name
        self.mem = mem
        self.smp = smp
        self.qemu_args = qemu_args
        self.boot = boot
        self.iso = iso
        self.extra_disks = list(extra_disks)
        self.extra_markers = list(extra_markers)
        self.cpu = cpu

def host_has_kvm():
    try:
        return (os.path.exists("/dev/kvm")
                and os.access("/dev/kvm", os.R_OK | os.W_OK))
    except OSError:
        return False

def host_cpu_has(flag):
    """True when /proc/cpuinfo lists `flag` (smep/smap) for this CPU.

    A KVM guest cannot offer a feature the host lacks; -cpu host would then
    leave CR4.SMEP/CR4.SMAP at 0 and the boot markers that pin the hardware
    mitigations would fail for a reason that is the host's, not the kernel's.
    Skipping the flavour is honest; pretending either way is not."""
    try:
        with open("/proc/cpuinfo", encoding="utf-8") as fh:
            for line in fh:
                if line.startswith("flags") and flag in line.split():
                    return True
    except OSError:
        return False
    return False

def kvm_usable():
    """Can QEMU actually initialise KVM right now?

    The /dev/kvm mode bits are not the answer: an environment can let a
    Python ioctl through and still deny QEMU's own (a sandbox that filters
    the child process), and the host can lack smep/smap.  So ask QEMU
    itself, with a q35 machine and -S so it either exits with the KVM error
    or parks and is killed.  Returns (usable, reason)."""
    if not host_has_kvm():
        return False, "/dev/kvm is not readable/writable"
    if not (host_cpu_has("smep") and host_cpu_has("smap")):
        return False, "host CPU lacks smep/smap"
    cmd = ["qemu-system-x86_64", "-enable-kvm", "-cpu", "host",
           "-machine", "q35", "-nodefaults", "-display", "none",
           "-S", "-monitor", "none"]
    try:
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
    except OSError as e:
        return False, str(e)
    try:
        out, _ = p.communicate(timeout=3)
        lines = out.decode("utf-8", "replace").strip().splitlines()
        return False, (lines[-1] if lines else "qemu exited before KVM came up")
    except subprocess.TimeoutExpired:
        # Still running after the grace window: the accelerator came up.
        p.terminate()
        try:
            p.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.communicate(timeout=5)
        return True, ""

USER_LINK_BASE = 0x7F8000400000
README_LINE = b"A tiny unix-like kernel in ASM + C!"

# userland/sh.c prints "root@lnxrm$ "; "# " is accepted too so the boot
# phase and every shell step don't hinge on the prompt's wording.
SHELL_PROMPT = br"(?:# |root@lnxrm\$ )"

BUILD_TIMEOUT = 600

# disk.img is ext2: mke2fs and debugfs are *required* -- the Makefile cannot
# build the image without them -- while e2fsck only feeds a check, so a
# machine without it skips that one check instead of failing phase 1.
REQUIRED_TOOLS = [
    "make", "gcc", "g++", "ld", "objcopy", "nm", "nasm",
    "python3", "dd", "mke2fs", "debugfs", "qemu-system-x86_64",
]
OPTIONAL_TOOLS = ["e2fsck"]

BOOT_MARKERS = [
    # main.c prints "--x86-64"; either spacing is accepted
    # rather than making the whole boot phase -- and with it every shell step
    # -- hinge on spacing in a banner.
    ("kernel banner", br"lnxrm v[0-9][^\s]* -{1,2}\s?x86-64"),
    ("e820 map", br"\[boot\] \d+ usable e820 entries"),
    ("early selftest", br"\[ktest\] stage early: [1-9]\d* cases, [1-9]\d* checks, 0 failed"),
    ("pmm", br"\[pmm\] frames [0-9a-f]+\.\.#[0-9a-f]+"),
    ("vmm", br"\[vmm\] CR3=0x[0-9a-f]+"),
    ("NXE enabled", br"\[vmm\] EFER\.NXE=1"),
    ("CR0.WP + SMEP + SMAP enabled", br"\[cpu\] CR0\.WP=1 CR4\.SMEP=1 CR4\.SMAP=1"),
    ("mm selftest", br"\[ktest\] stage mm: [1-9]\d* cases, [1-9]\d* checks, 0 failed"),
 # the capacity the driver publishes must be the image's real
    # size.  IDENTIFY words 60-61 taken verbatim would publish num_sectors =
    # 0xFFFFFFFF for a device reporting ATA's "use 48-bit" marker (FFFFFFFFh),
    # and this line would read "2097151 MB" on hardware.
    # 64 MiB == 131072 sectors, and 131072 / 2048 == 64 exactly.
    # BOOT_MARKERS are matched in log order against a cursor that only moves
    # forward, so this has to sit before the ext2 mount line: the mount
    # attempt is printed before the mount succeeds.
    ("disk capacity is the real 64 MiB image",
     br"\[vfs\] attempting disk mount on \w+ \(131072 sectors, 64 MiB\)"),
    # the whole disk is ext2, and vfs.c tries it before anything
    # else, so this line -- not a FAT32 one -- is what proves "/" came from
    # the disk.  "has /bin/init" is the second half of the assertion: an
    # image that mounted but carries no init would still say "mounted".
    ("ext2 mounted at /",
     br"\[vfs\] ext2 mounted at / \(whole disk, has /bin/init\)"),
    # The FAT32 driver is still in the kernel and still has to work: with a
    # FAT32 root gone, ktest_seed_fat_volume() forges a 2 MiB volume
    # (kfatseed) and mounts it just before the late stage, and that is the
    # volume the FAT32 cases drive.  The journal lays itself out on
    # every mount -- "clean" once the log exists, "formatted" the first
    # time, "recovering" when a transaction was left committed.  It prints
    # inside fat_mount(), ahead of the mount summary below it.
    ("fat32 seed journal laid out", br"\[fat32\] journal: \d+-sector log at LBA 8 \(\w+\)"),
    ("fat32 seed mounted", br"\[fat32\] mounted kfatseed:"),
 # the late self-test arms a failing block device; the FAT32 layer
    # must say so out loud rather than pass the garbage through.
    ("t-005 injected I/O error reported", br"\[fat32\] I/O error"),
    ("late selftest", br"\[ktest\] stage late: [1-9]\d* cases, [1-9]\d* checks, 0 failed"),
    ("selftest verdict", br"\[ktest\] selftest PASS \([1-9]\d* cases, [1-9]\d* checks\)"),
    # exactly one warning is expected: the deliberate one t_lib.c fires to
    # prove WARN() is counted but not fatal. Overlong paths are refused, so
    # abs_path does not warn and this is the only one.
    ("selftest tally", br"\[selftest\] [1-9]\d*/[1-9]\d* pass \[1 warn\]"),
    ("pid 1 spawned", br"\[task\] spawned pid=1 \(/bin/init\)"),
    # the AP half: each AP must report the same CR0/CR4 as the BSP, or the
    # cpu_protect_init() call in ap_main silently rotted away.
    ("CR0.WP + SMEP + SMAP on APs", br"\[cpu\] AP\d+ CR0\.WP=1 CR4\.SMEP=1 CR4\.SMAP=1"),
    ("2 cpus online", br"\[smp\] 2 CPUs online"),
    ("boot ready", br"\[boot\] ready in \d+ ms"),
    # The shell prompt is deliberately NOT a boot marker.  init is spawned
    # before SMP bring-up (so its /mod scan finds the dipc channels), which
    # means it runs on another CPU while the BSP is still printing the last
    # few lines: on a slow host the prompt legitimately lands *before*
    # "boot ready" and an ordered marker would then never match.  Phase 5
    # waits for it against the live stream instead.
]

# The block cache reports what it measured. These are checked
# against the whole transcript instead of waited on in order: their relative
# order is the order of the `.ktest` section, which is the compiler's business
# (today t_cache.c's cases come out in reverse source order), while the wait
# list above is about "did the boot get this far".
LATE_REPORTS = [
    ("t-007 lru evicts the least recently used", br"\[blk_cache\] T-007 lru:"),
    ("t-007 200-sector file written back once each", br"\[blk_cache\] T-007 200-sector file:"),
    ("t-007 hot set written back once", br"\[blk_cache\] T-007 hot set:"),
    ("t-008 write then read is coherent", br"\[fat32\] T-008 coherent:"),
    ("t-008 FAT region stays out of the cache", br"\[fat32\] T-008 FAT region:"),
 # the journal cases proved write-ahead, replay-after-a-refused-apply
    # and "no log, no trace" with blk_inject_io() standing in for the power
    # cut.  Without this the suite would pass on tally alone.
    ("c13 journal write-ahead + replay verified",
     br"\[fat32\] C13 journal: write-ahead \+ replay verified"),
]

# Two BOOT_MARKERS entries assume a second CPU came up: the AP has to print
# its CR0/CR4, and the kernel has to count 2 online.  They are keyed by
# label so boot_markers() can *swap* them per CPU count instead of dropping
# them -- silently removing them would let a guest that QEMU never gave a
# second CPU pass phase 4 with nothing missing.
AP_MARKER = "CR0.WP + SMEP + SMAP on APs"
CPU_COUNT_MARKER = "2 cpus online"

# A -smp 1 guest has no AP at all, so this must never appear.  Checked as a
# negative rather than as a boot marker, because an ordered marker can only
# demand that something *is* printed.
PHANTOM_AP = re.compile(br"\[cpu\] AP\d+ ")

def boot_markers(smp):
    """BOOT_MARKERS adjusted for a -smp N guest, in the same order.

    -smp 2 (the default) comes back untouched.  Any other count rewrites the
    CPU-count marker to the number the kernel must actually report, and on
    -smp 1 also drops the AP marker since no AP exists to print it.
    """
    if smp == 2:
        return list(BOOT_MARKERS)
    marks = []
    for name, pat in BOOT_MARKERS:
        if name == AP_MARKER:
            if smp != 1:
                marks.append((name, pat))
        elif name == CPU_COUNT_MARKER:
            marks.append(("smp online count is %d" % smp,
                          r"\[smp\] %d CPUs online" % smp))
        else:
            marks.append((name, pat))
    return marks

def abi_define(name):
    """The value the ABI header gives `LNXRM_<name>`, read not repeated.

    A child killed by a signal exits with `-sig`, and the ENOSYS tags below
    spell the last legal syscall number, so those tags all depend on numbers
    this file must not restate: a restated value would quietly falsify them
    after any header change (a renumbered signal, a larger SIGNO max, a new
    syscall number).  Reading the header keeps the next change from doing
    the same."""
    path = os.path.join(ROOT, "include", "uapi", "lnxrm_abi.h")
    with open(path, encoding="utf-8") as fh:
        m = re.search(r"^#define\s+LNXRM_%s\s+(\d+)\s*$" % name, fh.read(), re.M)
    if not m:
        raise SystemExit("smoke: LNXRM_%s not found in %s" % (name, path))
    return int(m.group(1))

SIGTERM = abi_define("SIGTERM")
SIGSEGV = abi_define("SIGSEGV")
SYSCALL_LAST = abi_define("SYSCALL_LAST")

SYSTEST_TAGS = [
    ("uname.ret", br"uname\.ret=0"),
    ("unknown.99 = -ENOSYS", br"unknown\.99=-38"),
    # Pin the kernel's "unknown syscall N" echo before accepting -38: a bare
    # -38 could match across lines once 33 became a legal number (sync),
    # passing falsely.
    # A number that later becomes real (e.g. 39/40, the unified input queue)
    # must not be hard-coded here, so these values follow the table tail:
    # systest's past table is always LAST+1..+3 and this file computes the
    # same tail.
] + [
    ("past.%d = -ENOSYS" % _n,
     br"past\.%d=[\s\S]{0,60}?unknown syscall %d[\s\S]{0,60}?-38"
     % (_n, _n))
    for _n in (SYSCALL_LAST + 1, SYSCALL_LAST + 2, SYSCALL_LAST + 3)
] + [
    # 42/43/44 + 32: mmap records a range (first touch demands the frame),
    # mprotect revokes write on a present page, munmap leaves a hole that
    # must answer ENOMEM instead of silently succeeding, and the owner
    # process lands its flip.
    ("mmap.base in the mmap window", br"mmap\.base=[1-9]\d{9,}"),
    ("mmap page readable after touch", br"mmap\.read=170"),
    ("mmap.prot = 0", br"mmap\.prot=0"),
    ("mmap.reread = 170 after write revoked", br"mmap\.reread=170"),
    ("mmap.zerolen = -EINVAL", br"mmap\.zerolen=-22"),
    ("mmap.unaligned = -EINVAL", br"mmap\.unaligned=-22"),
    ("mmap.unmap = 0", br"mmap\.unmap=0"),
    ("mmap.hole = -ENOMEM", br"mmap\.hole=-12"),
    ("mmap.tail = 0", br"mmap\.tail=0"),
    # 42 的文件半边（t_mmap_file，ring 3 才能做的那部分）：MAP_PRIVATE 读得到
    # 文件、写不回文件；MAP_SHARED 的写在 unmap 时落盘，且写回按文件现有长度
    # 截断（仍 8 字节，而不是被撑成一页 4096）；fork 之后子进程写继承来的共享
    # 映射，父进程必须读到同一个帧里的 'C' —— 那正是 vma_fork_shared() 要保住
    # 的东西：漏掉它，子进程就会拿到私有 COW 副本，父进程读到的仍是 'P'(80)。
    ("mmapf.open = 1", br"mmapf\.open=1"),
    ("mmapf.seed = 8", br"mmapf\.seed=8\b"),
    ("mmapf.badfd = -EBADF", br"mmapf\.badfd=-9"),
    ("mmapf.unaligned offset = -EINVAL", br"mmapf\.unaligned=-22"),
    ("mmapf.SHARED|PRIVATE = -EINVAL", br"mmapf\.both=-22"),
    ("mmapf.shared+writable on O_RDONLY = -EACCES", br"mmapf\.ro=-13"),
    ("mmapf private base in the mmap window", br"mmapf\.priv\.base=[1-9]\d{9,}"),
    ("mmapf private first touch is the file's byte", br"mmapf\.priv\.read=70"),
    ("mmapf private write is the process's own", br"mmapf\.priv\.own=88"),
    ("mmapf shared base in the mmap window", br"mmapf\.shared\.base=[1-9]\d{9,}"),
    ("mmapf shared first touch is the file's byte", br"mmapf\.shared\.read=70"),
    ("mmapf shared store lands in the mapping", br"mmapf\.shared\.own=83"),
    ("mmapf private unmap = 0", br"mmapf\.priv\.unmap=0"),
    ("mmapf shared unmap = 0", br"mmapf\.shared\.unmap=0"),
    ("mmapf write-back kept the file 8 bytes long", br"mmapf\.got=8\b"),
    ("mmapf shared store reached the file, private one did not",
     br"mmapf\.byte=83"),
    ("mmapf fork base in the mmap window", br"mmapf\.fork\.base=[1-9]\d{9,}"),
    ("mmapf fork child reaped", br"mmapf\.fork\.wait=1"),
    ("mmapf parent reads the child's store through the shared frame",
     br"mmapf\.fork\.see=67"),
    ("mmapf fork unmap = 0", br"mmapf\.fork\.unmap=0"),
    ("mmapf fork child status = 0", br"mmapf\.fork\.status=0"),
    ("mmapf close = 0", br"mmapf\.close=0"),
    ("mmapf unlink = 0", br"mmapf\.unlink=0"),
    # 45/46（t_stat_time，ring 3 才能证明的那半）：路径是用户指针、结果落回本进程
    # 栈，错误号与真实程序会撞到的完全一致。判据报"条件"而非原始数值——README.md
    # 是 0644 还是只读取决于盘上那个属性位，而"它是普通文件""size 就是现在这个
    # size"在任何能挂载的文件系统上都成立。
    ("stat(path) = 0", br"stat\.ret=0\b"),
    ("stat says a regular file", br"stat\.reg=1"),
    ("stat mode grants owner read", br"stat\.readable=1"),
    ("stat nlink = 1", br"stat\.nlink=1"),
    ("stat uid = 0 (no per-file owner yet)", br"stat\.uid=0\b"),
    ("stat size > 0", br"stat\.size\.gte=1"),
    ("stat inode number nonzero", br"stat\.ino\.nz=1"),
    ("stat blksize = 512", br"stat\.blksize=512"),
    ("stat blocks round the size up", br"stat\.blocks\.ok=1"),
    ("stat says / is a directory", br"stat\.dir=1"),
    ("stat / has no byte length", br"stat\.dir\.size0=1"),
    ("stat says /dev/console is a char device", br"stat\.chr=1"),
    ("stat /dev/console ino = 1 (matches readdir)", br"stat\.chr\.ino=1"),
    ("stat missing path = -ENOENT", br"stat\.enoent=-2"),
    ("stat NULL buffer = -EFAULT", br"stat\.null=-14"),
    ("stat NULL path = -EFAULT", br"stat\.badpath=-14"),
    ("stat missing path = -ENOENT (first ask)", br"stat\.nocreate=-2"),
    ("asking did not create the file", br"stat\.nocreate2=-2"),
    ("stat test file accepted ten bytes", br"stat\.write=10"),
    ("stat sees the ten bytes just written", br"stat\.size=1"),
    ("stat test file unlinked = 0", br"stat\.unlink=0\b"),
    ("gettimeofday = 0", br"time\.ret=0\b"),
    # epoch 1[78]xxxxxxxx = 2026..2028 一带：一个错解世纪字节的读数到不了这里
    ("gettimeofday reports this machine's date", br"time\.epoch=1[78]\d{8}"),
    ("epoch >= 2020-01-01", br"time\.epoch\.gte=1"),
    ("epoch < 2100-01-01", br"time\.epoch\.lt=1"),
    ("usec in [0, 1000000)", br"time\.usec\.range=1"),
    ("clock never steps backwards", br"time\.mono=1"),
    ("timezone comes back zeroed", br"time\.tz=1"),
    ("timezone alone is a valid ask", br"time\.tvnull=0"),
    ("both NULL = -EINVAL", br"time\.bothnull=-22"),
    ("fb.flip = 0", br"fb\.flip=0"),
    ("open.fd >= 0", br"open\.fd=\d+"),
    ("read.after.seek = 15", br"read\.after\.seek=15"),
    ("read.at.end = tail only", br"read\.at\.end=[1-9]\d*"),
    ("ps.count > 0", br"ps\.count=[1-9]\d*"),
    # /dev/kbd0: the input stream from ring 3.  The harness types only
    # between steps, so systest's snapshot must show an empty ring, the
    # inject->get roundtrip must move exactly 4 synthesized keys, and a
    # demoted user must be refused the open itself (-13) -- the capability
    # gate now sits on /dev/fb0's sibling, not on each read/write.
    ("kbd open returns fd", br"kbd\.open=\d+"),
    ("kbd info returns 0", br"kbd\.info\.ret=0"),
    ("kbd ring empty at systest", br"kbd\.info\.pending0=0"),
    ("kbd capacity > 0", br"kbd\.info\.capacity=[1-9]\d*"),
    ("kbd counters sane", br"kbd\.info\.sane=1"),
    ("kbd.get on empty ring = -EAGAIN", br"kbd\.get\.empty=-11"),
    ("kbd.inject = 4", br"kbd\.inject=4"),
    ("kbd.drain.n = 4", br"kbd\.drain\.n=4"),
    ("kbd roundtrip 'kbd0'", br"kbd\.roundtrip=1"),
    ("kbd.eagain after drain", br"kbd\.eagain\.after=-11"),
    ("kbd ring empty after roundtrip", br"kbd\.info\.pending1=0"),
    ("user kbd open refused", br"user\.kbd\.open=-13"),
    # /dev/mouse0: the aux pointer's read-only surface.  Headless boot,
    # so the ring must still be empty; only the open refusal is a
    # demoted-tier fact (a descriptor is never handed out).
    ("mouse open returns fd", br"mouse\.open=\d+"),
    ("mouse info returns 0", br"mouse\.info\.ret=0"),
    ("mouse ring empty at systest", br"mouse\.info\.pending0=0"),
    ("mouse capacity > 0", br"mouse\.info\.capacity=[1-9]\d*"),
    ("mouse counters sane", br"mouse\.info\.sane=1"),
    ("mouse.get on empty ring = -EAGAIN", br"mouse\.get\.empty=-11"),
    ("mouse ring empty after get", br"mouse\.info\.pending1=0"),
    ("mouse aux reset acked", br"mouse\.info\.inited=1"),
    ("user mouse open refused", br"user\.mouse\.open=-13"),
    # /dev/ps2-kbd and /dev/ps2-mouse: on the normal image both .km
    # modules own the roles, so open (the claim) is EBUSY.  The positive
    # half (0xEE echo, 0x20 config, exit auto-release, forked conflict)
    # runs only on a no-module image; smoke boots the normal image.
    ("ps2 claim kbd = EBUSY", br"ps2\.claim\.kbd=-16\b"),
    ("ps2 claim mouse = EBUSY", br"ps2\.claim\.mouse=-16\b"),
    # /dev/input0: headless boot has no real input producer, so the blocking
    # door is only testable through its timeout/nonblocking paths; a real
    # wakeup needs a key/mouse interrupt or a device write.
    ("input open returns fd", br"input\.open=\d+"),
    ("input.wait.zero = -11", br"input\.wait\.zero=-11"),
    ("input.wait.timeout = 0", br"input\.wait\.timeout=0"),
    ("user input open refused", br"user\.input\.open=-13"),
    ("user ps2 open refused", br"user\.ps2\.open=-13"),
 # cred tiers visible through ps (idle=kxld=2, init=root=1)
    ("ps idle kind = kxld", br"ps\.kind\.idle=2"),
    ("ps init kind = root", br"ps\.kind\.init=1"),
    ("ps init uid = 0", br"ps\.uid\.init=0"),
 # kill gates same-uid probe passes, pid 1 is kxld-protected
    ("kill self probe = 0", br"kill\.self\.0=0"),
    ("kill init term refused", br"kill\.init\.term=-13"),
    ("kill init probe refused", br"kill\.init\.0=-13"),
 # control: the gate must let ordinary same-uid targets through,
    # or "pid 1 refused" just means kill never works at all.
    ("kill child term = 0", br"kill\.child\.term=0"),
    ("kill child reaped", br"kill\.child\.wait=[1-9]\d*"),
    ("kill child status = -SIGTERM", br"kill\.child\.status=-%d" % SIGTERM),
    # denial receipt: which layer said no (kxld rule vs uid/cap gate)
    ("kxld denial receipt", br"\[kxld\] denied kill: pid"),
    ("diskinfo.count > 0", br"diskinfo\.count=[1-9]\d*"),
    # a uid-1000 child is refused the admin/framebuffer gates that root still
    # passes, and ps sees the drop.
    ("setuid drop = 0", br"setuid\.drop=0"),
    ("setuid cannot climb back", br"setuid\.regain=-13"),
    ("setuid is idempotent", br"setuid\.again=0"),
    ("user ps refused", br"user\.ps=-13"),
    ("user diskinfo refused", br"user\.diskinfo=-13"),
    # CAP_FB is checked when /dev/fb0 is opened: the demoted child gives
    # the inherited descriptor back and the fresh open is what is refused.
    ("user fb open refused", br"user\.fb\.open=-13"),
    ("user kill root refused", br"user\.kill\.parent=-13"),
    ("user self probe allowed", br"user\.kill\.self=0"),
    ("user kill -1 refused", br"user\.kill\.all=-13"),
    ("user kill -1 probe refused", br"user\.kill\.all\.probe=-13"),
    ("root kill -1 probe allowed", br"root\.kill\.all\.probe=0"),
    ("user child reaped", br"user\.reap=1"),
    ("user child exit status", br"user\.exit=0"),
    ("ps sees the user tier", br"ps\.kind\.user=0"),
    ("ps sees uid 1000", br"ps\.uid\.user=1000"),
    ("root control: ps", br"root\.ps=1"),
    ("root control: diskinfo", br"root\.diskinfo=1"),
    ("root control: fb_info", br"root\.fb\.info=0"),
    ("root control: fb_clear", br"root\.fb\.clear=0"),
    # denial receipt: which capability said no (never a silent refusal)
    ("cap denial receipt", br"\[cap\] denied"),
    ("wait.code = 3", br"wait\.code=3"),
    ("segv.status = -SIGSEGV", br"segv\.status=-%d" % SIGSEGV),
    ("nx.status = -SIGSEGV", br"nx\.status=-%d" % SIGSEGV),
    ("read into .rodata = -EFAULT", br"read\.ro\.ret=-14"),
 # one surface, one owner. The first drawer claims it, a second
    # privileged process is refused and takes nothing with it, and the
    # screen is free again once the holder has exited -- plus the receipt
    # that says which layer refused (never a silent "it just didn't draw")
    ("owner: first drawer claims it", br"fb\.owner\.grab=0"),
    ("owner: second drawer refused", br"fb\.owner\.denied=-13"),
    ("owner: the refusal took nothing", br"fb\.owner\.held=0"),
    ("owner: free once the holder left", br"fb\.owner\.released=0"),
    ("owner denial receipt names the holder", br"\[fb\] denied fb_fill:"),
    ("fb.info.sane = 1", br"fb\.info\.sane=1"),
    # mmap door: the kernel describes the stored pixel and ring3 packs
    # 0x00RRGGBB itself; the bytes read back from the mapping must equal a
    # recomputation from the same descriptor
    ("blit: layout = 0", br"fb\.blit\.layout=0"),
    ("blit: back surface is mappable", br"fb\.blit\.mappable=1"),
    ("blit: surface mapped", br"fb\.blit\.map=1"),
    ("blit: present = 0", br"fb\.blit\.ret=0"),
    ("blit: stored bytes match the descriptor", br"fb\.blit\.bytes=1"),
    ("blit: out-of-range box = -EINVAL", br"fb\.blit\.oob=-22"),
    ("blit: unmap = 0", br"fb\.blit\.unmap=0"),
 # brk runs the buddy dry, answers ENOMEM, gives every frame back
    # and the kernel is still running processes afterwards
    ("brk stops at ENOMEM", br"brk\.oom=-12"),
    ("brk really ran out", br"brk\.oom\.rounds=[1-9]\d*"),
    ("brk gave every frame back", br"brk\.shrink=1"),
    ("fork works after the OOM trip", br"brk\.after\.fork=[1-9]\d*"),
    ("reaped child after the OOM trip", br"brk\.after\.status=0"),
 # an overlong path answers ENAMETOOLONG instead of being silently
    # truncated to a different path; the relative control proves the
    # normaliser still passes names that do fit
    ("relative path is normalised", br"path\.rel\.mkdir=0"),
    ("relative path reaches the fs", br"path\.rel\.open=\d+"),
    ("relative path cleaned up", br"path\.rel\.rmdir=0"),
    ("overlong open = -ENAMETOOLONG", br"path\.toolong\.open=-36"),
    ("overlong mkdir = -ENAMETOOLONG", br"path\.toolong\.mkdir=-36"),
    ("overlong unlink = -ENAMETOOLONG", br"path\.toolong\.unlink=-36"),
    ("overlong rename = -ENAMETOOLONG", br"path\.toolong\.rename=-36"),
    ("overlong rename (new) = -ENAMETOOLONG", br"path\.toolong\.rename2=-36"),
 # the account ps prints, the quota a plain user hits, and the
    # fact that neither is shared with anybody else
    ("ps reports image+stack, not nothing", br"mem\.kib\.base=[1-9]\d*"),
 # the peak scales with guest RAM, and the
    # matrix boots a 128 MiB tier -- at that size the peak is ~96 MiB, below
    # the old five-digit floor.  "A real drain happened" is what the tag
    # means, so ten MiB is the floor across every flavour.
    ("peak remembers the T-004 drain", br"mem\.peak\.kib=[1-9]\d{4,}"),
    ("8 MiB in = 8192 KiB of account", br"mem\.delta\.kib=8192"),
    ("shrink puts the account back", br"mem\.back=1"),
    ("peak outlives the shrink", br"mem\.peak\.holds=1"),
    ("user brk stops at ENOMEM", br"quota\.oom=-12"),
    ("user handed out 64 MiB", br"quota\.rounds=6\d"),
    ("user process survived", br"quota\.alive=1"),
    ("user may still shrink", br"quota\.shrink=1"),
    ("user stopped at the quota", br"quota\.mem\.kib=6[45]\d{3}"),
    ("user peak is the quota", br"quota\.mem\.peak=6[45]\d{3}"),
    ("parent's account untouched", br"mem\.parent\.unchanged=1"),
    ("child reaped cleanly", br"mem\.status=0"),
    ("recycled slot starts clean", br"mem\.slot\.clean=1"),
 # a child recursed ~110 KiB deep on a stack the kernel mapped
    # only 16 KiB of.  status 0 means it survived: the kernel grew the stack
    # lazily instead of letting the not-present #PF kill it.
    ("deep recursion survived (stack grew)", br"ustack\.status=0"),
 # the durability door reachable from user space: a written file
    # is synced (and the volume still usable), before the long tail above
    ("sync returns zero", br"sync\.ret=0"),
    ("sync write landed", br"sync\.wrote=12"),
    # Hard links and symlinks.  ext2 is the only root volume that supports
    # them, so this group of criteria checks: two names sharing one inode,
    # with the other still readable after one is removed; a symlink's own
    # type and length, stat/open following it, readlink returning the stored
    # bytes; and the three path-resolution edges (a directory link in the
    # middle of a path, dangling, a loop, file/).
    ("m3 dir created", br"m3\.dir\.mkdir=0\b"),
    ("m3 file written", br"m3\.file\.write=12\b"),
    ("m3 hard link created", br"m3\.hard\.create=0\b"),
    ("m3 hard link stat = 0", br"m3\.hard\.stat=0\b"),
    ("m3 hard link nlink = 2", br"m3\.hard\.nlink=2\b"),
    ("m3 hard links share one inode", br"m3\.hard\.same\.ino=1\b"),
    ("m3 hard link onto a name = -EEXIST", br"m3\.hard\.eexist=-17\b"),
    ("m3 hard link to a directory = -EACCES", br"m3\.hard\.dir=-13\b"),
    ("m3 hard link unlink one = 0", br"m3\.hard\.unlink\.one=0\b"),
    ("m3 surviving hard link keeps the inode", br"m3\.hard\.survives=1\b"),
    ("m3 surviving hard link keeps the bytes", br"m3\.hard\.content=1\b"),
    ("m3 symlink created", br"m3\.sym\.create=0\b"),
    ("m3 lstat sees a symlink", br"m3\.sym\.mode=1\b"),
    ("m3 symlink size is the target length", br"m3\.sym\.size=5\b"),
    ("m3 stat follows a symlink", br"m3\.sym\.stat\.follows=1\b"),
    ("m3 readlink length = 5", br"m3\.sym\.readlink=5\b"),
    ("m3 readlink returns the target", br"m3\.sym\.readlink\.data=1\b"),
    ("m3 readlink truncates to the caller's buffer",
     br"m3\.sym\.readlink\.short=3\b"),
    ("m3 open follows a symlink", br"m3\.sym\.open\.follows=1\b"),
    ("m3 readlink on a file = -EINVAL", br"m3\.sym\.readlink\.nonlink=-22\b"),
    ("m3 rename of a symlink = 0", br"m3\.sym\.rename=0\b"),
    ("m3 rename keeps it a symlink", br"m3\.sym\.rename\.same=1\b"),
    ("m3 old symlink name is gone", br"m3\.sym\.rename\.old=-2\b"),
    ("m3 unlink of a symlink = 0", br"m3\.sym\.unlink=0\b"),
    ("m3 unlinking a link keeps its target",
     br"m3\.sym\.unlink\.keeps\.target=1\b"),
    ("m3 dangling link created", br"m3\.sym\.dangling\.create=0\b"),
    ("m3 dangling link open = -ENOENT", br"m3\.sym\.dangling\.open=-2\b"),
    ("m3 dangling link stat = -ENOENT", br"m3\.sym\.dangling\.stat=-2\b"),
    ("m3 dangling link lstat sees the link",
     br"m3\.sym\.dangling\.lstat=1\b"),
    ("m3 loop link one created", br"m3\.sym\.loop\.link1=0\b"),
    ("m3 loop link two created", br"m3\.sym\.loop\.link2=0\b"),
    ("m3 symlink loop = -ELOOP", br"m3\.sym\.loop=-40\b"),
    ("m3 lstat does not follow a loop", br"m3\.sym\.loop\.lstat=1\b"),
    ("m3 directory symlink created", br"m3\.sym\.dir\.link=0\b"),
    ("m3 directory symlink in mid-path", br"m3\.sym\.dir\.create=1\b"),
    ("m3 symlinked directory reaches the file", br"m3\.sym\.dir\.stat=1\b"),
    ("m3 unlink through a directory symlink", br"m3\.sym\.dir\.unlink=0\b"),
    ("m3 trailing-slash probe link created", br"m3\.sym\.trailing\.create=0\b"),
    ("m3 link-to-file with a slash = -ENOTDIR",
     br"m3\.sym\.file\.trailing=-20\b"),
    # 48/49: a joiner sleeps on the CLEARTID word instead of polling it, and
    # REQUEUE moves a sleeper to another word before that word wakes it.
    ("clone join sleeps on CLEARTID", br"clone\.join\.futex=1\b"),
    ("futex.requeue moved a sleeper", br"futex\.requeue=1\b"),
    ("futex wake happened on the requeued word", br"futex\.requeue\.wake=1\b"),
    # 50..72: the permission model.  Root builds a fixture tree, a child
    # drops to uid/gid 1000, and each denied/allowed pair pins one rule.
    # The whoami euid proves the set-user-ID bit was applied by exec.
    ("perm umask turns a 0666 create into 0644", br"perm\.umask\.mode=420\b"),
    ("perm chmod + stat round-trip", br"perm\.stat\.mode=384\b"),
    ("perm fchmod is visible through stat", br"perm\.fchmod\.visible=1\b"),
    ("perm child dropped to uid 1000", br"perm\.child\.euid=1000\b"),
    ("perm child refused a 0600 file", br"perm\.child\.read600=-13\b"),
    ("perm child reads a 0644 file", br"perm\.child\.read644=1\b"),
    ("perm child refused write on 0644", br"perm\.child\.write644=-13\b"),
    ("perm child refused chmod as non-owner", br"perm\.child\.chmod=-13\b"),
    ("perm child refused unlink in 0755 dir", br"perm\.child\.unlink\.ro=-13\b"),
    ("perm child unlinks in a 0777 dir", br"perm\.child\.unlink\.rw=0\b"),
    ("perm sticky bit blocks a foreign entry", br"perm\.child\.sticky\.no=-13\b"),
    ("perm sticky bit lets the owner through", br"perm\.child\.sticky\.own=0\b"),
    ("perm child refused chdir into 0000", br"perm\.child\.chdir=-13\b"),
    ("perm child create honors umask", br"perm\.child\.create\.mode=420\b"),
    ("perm set-user-ID exec changes euid", br"whoami\.euid=1000\b"),
    ("perm set-user-ID exec ran", br"perm\.suid\.exit=0\b"),
    ("perm set-id reaches the thread group", br"perm\.thread\.euid=1000\b"),
    ("perm set-id moves the group gid", br"perm\.thread\.egid=1000\b"),
    ("perm thread test thread ran", br"perm\.thread\.set=1\b"),
    ("perm thread test process reaped", br"perm\.thread\.exit=0\b"),
    # ASLR black box: two execs of the same PIE must not land on the same
    # (image bias, initial RSP, first mmap) triple.
    ("aslr exec: two runs captured", br"aslr\.capture=1\b"),
    ("aslr exec: addresses differ", br"aslr\.diff=[1-3]\b"),
    ("sysfs ino: two stats succeed", br"sysfs\.ino\.ret=1\b"),
    ("sysfs ino: stable across lookups", br"sysfs\.ino\.same=1\b"),
    ("systest.done = 1", br"systest\.done=1"),
]

# Every tag searches the serial transcript, which is bytes: a plain str
# pattern does not fail at definition time, it blows up in re.search in
# the middle of a run (that is how the mmap tags shipped).
_str_tags = [label for label, pat in SYSTEST_TAGS if not isinstance(pat, bytes)]
if _str_tags:
    raise SystemExit("smoke: str pattern in SYSTEST_TAGS: %s" % _str_tags)

class Report:
    def __init__(self):
        self.checks = []
        self.skipped = []

    def add(self, name, ok, detail=""):
        self.checks.append((name, bool(ok), detail))
        mark = "PASS" if ok else "FAIL"
        suffix = ("  <- " + detail) if detail and not ok else ""
        print("  %-4s  %s%s" % (mark, name, suffix), flush=True)
        return bool(ok)

    def skip(self, name, why):
        self.skipped.append((name, why))
        print("  SKIP  %s  (%s)" % (name, why), flush=True)

    @property
    def failed(self):
        return [c for c in self.checks if not c[1]]

class Phase:
    """Prints a header and remembers how many checks were already failing,
    so a phase can report its own verdict with .ok."""

    def __init__(self, report, title):
        self.report = report
        self.title = title
        self.baseline = 0

    def __enter__(self):
        print("\n== %s ==" % self.title, flush=True)
        self.baseline = len(self.report.failed)
        return self

    def __exit__(self, *exc):
        return False

    @property
    def ok(self):
        return len(self.report.failed) == self.baseline

def sh(cmd, timeout=600):
    """Run a command, return (rc, combined output as str)."""
    try:
        p = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=timeout)
    except FileNotFoundError as e:
        return 127, str(e)
    except subprocess.TimeoutExpired:
        return 124, "timed out after %ss: %s" % (timeout, " ".join(cmd))
    return p.returncode, p.stdout.decode("utf-8", "replace")

# --------------------------------------------------------------------------
# phase 1: toolchain
# --------------------------------------------------------------------------
def phase_toolchain(report):
    with Phase(report, "1/6 toolchain") as ph:
        missing = [t for t in REQUIRED_TOOLS if shutil.which(t) is None]
        report.add("required tools on PATH (%d)" % len(REQUIRED_TOOLS),
                   not missing, "missing: " + ", ".join(missing))
        for t in OPTIONAL_TOOLS:
            if shutil.which(t):
                report.add("optional tool %s" % t, True)
            else:
                report.skip("optional tool %s" % t, "not installed")
        return ph.ok

# --------------------------------------------------------------------------
# phase 2: build
# --------------------------------------------------------------------------
def phase_build(report, args):
    with Phase(report, "2/6 build") as ph:
        if args.clean:
            rc, out = sh(["make", "clean"])
            report.add("make clean", rc == 0, out.strip()[-400:])
            if rc != 0:
                return ph.ok

        if args.no_build:
            report.skip("build", "--no-build")
            return ph.ok

        jobs = args.jobs or min(8, (os.cpu_count() or 1) * 2)
        cmd = ["make", "-j%d" % jobs, "all", "build/disk.img"]
        t0 = time.monotonic()
        rc, out = sh(cmd, timeout=BUILD_TIMEOUT)
        dt = time.monotonic() - t0
        if not report.add("%s (%.1fs)" % (" ".join(cmd), dt), rc == 0,
                          tail(out, 40)):
            sys.stdout.write(out)
        return ph.ok

def tail(text, n):
    lines = text.strip().splitlines()
    return "\n".join(lines[-n:])[-600:]

def dump_tail(guest, n=20):
    lines = [l for l in bytes(guest.buf).decode("utf-8", "replace").splitlines()
             if l.strip()]
    if not lines:
        print("  ---- no serial output at all ----", flush=True)
        return
    print("  ---- last serial output ----", flush=True)
    for line in lines[-n:]:
        print("  | " + line, flush=True)
    print("  -----------------------------", flush=True)

# --------------------------------------------------------------------------
# phase 3: static artifact checks
# --------------------------------------------------------------------------
def read_elf(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2:
        raise ValueError("not a 64-bit ELF")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    e_entry = struct.unpack_from("<Q", data, 24)[0]
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    # e_phentsize/e_phnum live at 54/56, NOT at 40/42: bytes 40..47 are
    # e_shoff.  Reading them as <QHH from 32 returns the section-header
    # offset split in half, which yields a zero phnum on a static-only
    # image -- every check passes while
    # the program header table is never walked at all.
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    interp = None
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type = struct.unpack_from("<I", data, off)[0]
        if p_type == 3:  # PT_INTERP
            p_offset = struct.unpack_from("<Q", data, off + 8)[0]
            p_filesz = struct.unpack_from("<Q", data, off + 32)[0]
            end = data.index(b"\0", p_offset, p_offset + p_filesz)
            interp = data[p_offset:end].decode("ascii", "replace")
    return {"type": e_type, "machine": e_machine, "entry": e_entry,
            "interp": interp}

def phase_artifacts(report):
    with Phase(report, "3/6 artifacts") as ph:
        try:
            data = open(BZIMAGE, "rb").read()
        except OSError as e:
            report.add("read build/bzImage", False, str(e))
            return False
        report.add("read build/bzImage (%d bytes)" % len(data), len(data) > 0)

        report.add("boot flag 0x55aa at 0x1fe",
                   data[0x1FE:0x200] == b"\x55\xaa")
        report.add("HdrS magic at 0x202", data[0x202:0x206] == b"HdrS")

        # setup_sects is stored as sectors-minus-one; 0 is the protocol's
        # shorthand for 4 sectors (see scripts/bzimage.py patch).
        sects_field = data[0x1F1]
        setup_sects = 4 if sects_field == 0 else sects_field + 1
        syssize = struct.unpack_from("<I", data, 0x1F4)[0]
        payload_off = setup_sects * 512
        report.add("setup_sects >= 4 (header 0x%02x)" % sects_field,
                   setup_sects >= 4, "got %d" % setup_sects)
        report.add("payload offset 2 KiB aligned", payload_off % 2048 == 0,
                   "0x%x" % payload_off)
        report.add("syssize matches payload size",
                   payload_off < len(data) and
                   syssize * 16 + 15 >= len(data) - payload_off >= syssize * 16 - 15,
                   "syssize=%d payload=%d" % (syssize, len(data) - payload_off))
        setup_bin = os.path.join(BUILD, "setup.bin")
        report.add("payload offset >= setup.bin size",
                   os.path.exists(setup_bin) and
                   payload_off >= os.path.getsize(setup_bin),
                   "setup.bin=%s offset=%d"
                   % (os.path.getsize(setup_bin) if os.path.exists(setup_bin)
                      else "missing", payload_off))

        rc, out = sh(["nm", VMLINUX])
        for sym in ("_start32", "_start64", "start_kernel", "panic"):
            report.add("vmlinux symbol %s" % sym,
                       rc == 0 and re.search(r"\b%s\b" % sym, out) is not None)

        try:
            elf = read_elf(VMLINUX)
            report.add("vmlinux entry in kernel text",
                       0xFFFFFFFF80100000 <= elf["entry"] < 0xFFFFFFFF81000000,
                       "entry=0x%x" % elf["entry"])
        except (OSError, ValueError, struct.error) as e:
            report.add("parse build/vmlinux.elf", False, str(e))

        # --- disk image ---------------------------------------------------
        if not os.path.exists(DISK):
            report.add("build/disk.img exists", False,
                       "run 'make build/disk.img' (make all does not build it)")
        else:
            size = os.path.getsize(DISK)
            report.add("build/disk.img is 64 MiB", size == 64 * 1024 * 1024,
                       "%d bytes" % size)
            # the root volume is ext2, so the fsck is e2fsck's.  -n never
            # repairs: an image a previous boot left inconsistent has to fail
            # here, which is what makes the carry-over case (phase 4 runs on
            # the same file QEMU just wrote) a real assertion rather than a
            # formality.
            if shutil.which("e2fsck"):
                rc, out = sh(["e2fsck", "-n", DISK], timeout=120)
                report.add("e2fsck -n", rc == 0, tail(out, 5))
            else:
                report.skip("e2fsck -n", "e2fsck not installed")
            # debugfs answers "File not found by ext2_lookup" with exit status
            # 0, so the exit code proves nothing: an inode's presence is
            # decided by the "Inode:" line, the same test the Makefile runs
            # when it builds this image.
            rc, out = sh(["debugfs", "-R", "ls /bin", DISK])
            report.add("ext2 /bin listed", rc == 0, tail(out, 5))
            for prog in sorted(p[:-2] for p in os.listdir(os.path.join(ROOT, "userland", "bin"))
                               if p.endswith(".c")):
                rc, out = sh(["debugfs", "-R", "stat /bin/%s" % prog, DISK])
                report.add("/bin/%s on image" % prog,
                           re.search(r"^Inode:\s*\d+", out, re.M) is not None,
                           "no inode for /bin/%s" % prog)
            rc, out = sh(["debugfs", "-R", "stat /README.md", DISK])
            report.add("/README.md on image",
                       re.search(r"^Inode:\s*\d+", out, re.M) is not None,
                       "no inode for /README.md")

        # --- user space ELFs ----------------------------------------------
        usrdir = os.path.join(ROOT, "userland", "bin")
        sources = sorted(f for f in os.listdir(usrdir) if f.endswith(".c"))
        for src in sources:
            name = src[:-2]
            path = os.path.join(BUILD, "user", name)
            if not os.path.exists(path):
                report.add("user ELF %s" % name, False, path + " missing")
                continue
            try:
                e = read_elf(path)
            except (OSError, ValueError, struct.error) as exc:
                report.add("user ELF %s" % name, False, str(exc))
                continue
            # init is the one program kernel_spawn() starts and it is
            # still a static ET_EXEC linked at USER_LINK_BASE, so it names no
            # interpreter and its entry is the link address.  Every other
            # program is execve'd, linked at 0 as ET_DYN, and has to name
            # /lib/ld.so -- the exact string execve looks for in /lib (see
            # STATIC_PROGS/DYN_PROGS in userland/Makefile).  Its entry is a
            # link-at-0 value (small), and the kernel publishes the real
            # runtime address via AT_ENTRY at exec time -- the static file
            # itself only ever carries the link address.
            expect = None if name == "init" else "/lib/ld.so"
            et = {None: 2, "/lib/ld.so": 3}[expect]
            good = (e["type"] == et and e["machine"] == 0x3E
                    and e["interp"] == expect)
            if expect is None:
                good = good and e["entry"] == USER_LINK_BASE
            else:
                good = good and 0 < e["entry"] < 0x100000
            report.add("user ELF %s (type=%d, %s, entry 0x%x)"
                       % (name, et, "static" if expect is None else "interp " + expect,
                          e["entry"]), good)
        report.add("user/*.c covered (%d programs)" % len(sources), bool(sources))
        return ph.ok

# --------------------------------------------------------------------------
# phase 4/5: boot the guest and drive the shell
# --------------------------------------------------------------------------
class Guest:
    """QEMU with -serial stdio: stdout is the guest console, stdin its input.

    `flavour` selects what QEMU boots (kernel image or CD-ROM) and how much
    RAM / how many CPUs / which extra disks it gets; the default keeps the
    historical command line byte for byte."""

    def __init__(self, args, timeout, disk=DISK, flavour=None):
        self.timeout = timeout
        f = flavour or Flavour("default", args.mem, args.smp, args.qemu_args)
        self.flavour = f
        cmd = ["qemu-system-x86_64",
               "-m", str(f.mem), "-smp", str(f.smp),
               # the stock qemu64 model has neither SMEP (CR4 bit 20) nor
               # SMAP (bit 21) -- both would be reserved bits => #GP; the
               # kernel CPUID-gates on them, so offer both here or the
               # mitigations never actually turn on.  A KVM flavour uses
               # -cpu host instead (qemu64 is a TCG model).
               "-cpu", f.cpu,
               "-display", "none", "-no-reboot"]
        if f.boot == "iso":
 # GRUB owns the boot; QEMU boots the CD and the kernel
            # arrives through /boot/bzImage on it, not through -kernel.
            cmd += ["-cdrom", f.iso, "-boot", "order=d"]
        else:
            cmd += ["-kernel", BZIMAGE]
        cmd += ["-drive", "file=%s,format=raw,if=ide,index=0,media=disk" % disk]
        for i, extra in enumerate(f.extra_disks, start=1):
            cmd += ["-drive", "file=%s,format=raw,if=ide,index=%d,media=disk"
                    % (extra, i)]
        cmd += ["-serial", "stdio"] + shlex.split(f.qemu_args)
        self.cmd = cmd
        self.proc = subprocess.Popen(cmd, cwd=ROOT, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT, bufsize=0)
        self.buf = bytearray()
        self.cursor = 0
        self.eof = False
        self.thread = threading.Thread(target=self._pump, daemon=True)
        self.thread.start()

    def _pump(self):
        fd = self.proc.stdout.fileno()
        while True:
            try:
                chunk = os.read(fd, 4096)
            except OSError:
                break
            if not chunk:
                break
            self.buf.extend(chunk)
        self.eof = True

    def send(self, line):
        """Write one command line, char by char.

        The guest drains the 16550 from an IRQ, and the kernel runs each
        syscall with IF=0, so bytes sent while it is busy can be dropped.
        run_shell_steps() therefore waits for the shell prompt before calling
        this; the delay here gives the per-byte kread loop room as well."""
        payload = line.encode() + b"\n"
        for b in payload:
            try:
                self.proc.stdin.write(bytes([b]))
                self.proc.stdin.flush()
            except OSError:
                return False
            time.sleep(0.005)
        time.sleep(0.1)
        return True

    def seen(self, pattern):
        """Has pattern appeared anywhere in the transcript?  Milestones that
        user space prints (the shell prompt) can land either side of the last
        boot marker, so the cursor says nothing about whether they happened --
        only that they were not waited for."""
        rx = re.compile(pattern.encode() if isinstance(pattern, str) else pattern)
        return rx.search(bytes(self.buf)) is not None

    def wait(self, pattern, timeout=None):
        """Find pattern in output newer than self.cursor; advance past it."""
        rx = re.compile(pattern.encode() if isinstance(pattern, str) else pattern)
        deadline = time.monotonic() + (timeout or self.timeout)
        while True:
            m = rx.search(bytes(self.buf), self.cursor)
            if m:
                self.cursor = m.end()
                return m
            if self.proc.poll() is not None:
                return None
            if time.monotonic() >= deadline:
                return None
            time.sleep(0.02)

    def region(self, start):
        return bytes(self.buf[start:])

    def stop(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        self.thread.join(timeout=5)

def phase_boot_and_shell(report, args, flavour=None):
    f = flavour or Flavour("default", args.mem, args.smp, args.qemu_args)
    label = "" if f.name == "default" else " [%s]" % f.name
    if not (os.path.exists(BZIMAGE) and os.path.exists(DISK)):
        with Phase(report, "4/6 boot%s" % label):
            report.add("bootable artifacts present", False,
                       "build/bzImage or build/disk.img is missing")
        report.skip("shell steps", "nothing to boot")
        return False
    if f.boot == "iso" and not os.path.exists(f.iso):
        with Phase(report, "4/6 boot%s" % label):
            report.add("ISO image present", False, f.iso + " was not built")
        report.skip("shell steps", "nothing to boot")
        return False

    os.makedirs(SMOKE_DIR, exist_ok=True)
    try:
        guest = Guest(args, args.timeout, flavour=f)
    except OSError as e:
        with Phase(report, "4/6 boot%s" % label):
            report.add("start qemu-system-x86_64", False, str(e))
        return False

    try:
        booted = True
        with Phase(report, "4/6 boot%s" % label) as boot_phase:
            for name, pat in boot_markers(f.smp):
                m = guest.wait(pat, args.timeout)
                if not report.add("serial: %s" % name, m is not None):
                    booted = False
                    dump_tail(guest)
                    break

            whole = bytes(guest.buf)
            for name, pat in LATE_REPORTS:
                report.add("serial: %s" % name,
                           re.search(pat, whole) is not None,
                           "line never printed")
 # a flavour's own contract, e.g. the second disk must have
            # been placed at /mnt rather than merely enumerated.
            for name, pat in f.extra_markers:
                report.add("serial: %s" % name,
                           re.search(pat, whole) is not None,
                           "line never printed")
            report.add("no [PANIC] in console", b"[PANIC]" not in whole)
            report.add("no failed self-test assertion",
                       b"[ktest] FAIL" not in whole
                       and b"[selftest] FAIL" not in whole
                       and b"[selftest] FAILED" not in whole)
            tally = re.search(br"\[selftest\] (\d+)/(\d+) pass", whole)
            report.add("selftest tally counts every check",
                       tally is not None and tally.group(1) == tally.group(2))
            report.add("no 'command not found' so far",
                       b"command not found" not in whole)
 # an all-ones capacity means IDENTIFY was read without
            # validating it, or the ATA "use 48-bit" marker was taken as a
            # size.  Either way every bounds check downstream is lying.
            report.add("no all-ones disk capacity",
                       b"4294967295 sectors" not in whole)
            # -smp 1 has no AP_MARKER to wait for (boot_markers() removed
            # it), so the absence is the assertion: a kernel that "brought
            # up" an AP QEMU never gave us would otherwise slip through
            # with the rest of the list happily green.
            if f.smp == 1:
                report.add("no AP on a -smp 1 guest",
                           PHANTOM_AP.search(whole) is None,
                           "kernel printed an AP line on a 1-CPU guest")

        with Phase(report, "5/6 shell%s" % label) as shell_phase:
            if not booted:
                report.skip("shell steps", "guest did not boot")
            else:
                run_shell_steps(report, guest, args)
        return boot_phase.ok and shell_phase.ok
    finally:
        log = serial_log_path(f.smp, f.name)
        with open(log, "wb") as fh:
            fh.write(bytes(guest.buf))
        guest.stop()
        print("\n  serial transcript: %s (%d bytes)"
              % (os.path.relpath(log, ROOT), os.path.getsize(log)),
              flush=True)

def run_shell_steps(report, guest, args):
    # The prompt can be printed before the boot markers above were matched
    # (init runs on another CPU while the BSP finishes start_kernel()), so it
    # may already sit behind the cursor -- and the shell prints it once, so
    # waiting for a second one would hang.  Either way the shell must be in
    # its read loop before the first command: bytes sent earlier are dropped
    # by the 16550 path.
    if not guest.seen(SHELL_PROMPT) and guest.wait(SHELL_PROMPT, args.timeout) is None:
        report.add("shell: prompt appears", False,
                   "no shell prompt within %ss" % args.timeout)
        return
    report.add("shell: prompt appears", True)

    def step(cmd, expect, label, timeout=None):
        start = guest.cursor
        if not guest.send(cmd):
            report.add("shell: send '%s'" % cmd, False, "stdin closed")
            return None
        m = guest.wait(expect, timeout or args.timeout)
        report.add("shell: %s" % label, m is not None,
                   "no %r within %ss" % (expect, timeout or args.timeout))
        if m is not None:
            # The prompt is the only proof the shell is back in its read
            # loop: the kernel runs every syscall with IF=0, and the serial
            # IRQ that carries the next command is deferred for the whole
            # duration.  Sending earlier lets "kill 1" arrive as
            # "ill 1" on a loaded guest, leaving a step to time out.
            guest.wait(SHELL_PROMPT, timeout or args.timeout)
        return guest.region(start)

    def quiet(cmd):
        """Send a command whose success prints nothing (rm, ln) and only
        require the prompt back."""
        if not guest.send(cmd):
            report.add("shell: send '%s'" % cmd, False, "stdin closed")
            return
        m = guest.wait(SHELL_PROMPT, args.timeout)
        report.add("shell: %s" % cmd, m is not None,
                   "prompt did not return")

    # ext2 stores names byte for byte, so the root file must come back
    # with the case it was written with -- a FAT32 root could only ask for
    # 8.3's lower-cased "readme.md".
    step("ls", br"README\.md", "ls shows /README.md")
    step("ls /bin", br"(?i)systest", "ls /bin shows /bin/systest")
    # The .km manifest: init reads this same record out of the ELF, so
    # printing it proves the metadata really travelled inside the binary and
    # that the reader init uses sees the module's declarations.
    step("modinfo /mod/ps2-keyboard.km",
         br"kmod\.requires=/dev/ps2-kbd,/dev/dipc-kbd",
         "modinfo reads the .km manifest")
    step("modinfo /mod/ps2-keyboard.km", br"kmod\.flags=1",
         "modinfo reports the managed flag")
    step("systest relro", br"relro\.PASS", "RELRO/BIND_NOW enforced")
    region = step("systest s4test", br"s4\.pass", "s4test versioned symbols")
    if region is not None:
        report.add("s4test default version", b"s4.ver.default=2" in region,
                   "unversioned reference did not bind VERS_2")
        report.add("s4test old version", b"s4.ver.old=1" in region,
                   "explicit reference did not bind VERS_1")
        report.add("s4test TLS templates",
                   b"s4.tls.main=9" in region and
                   b"s4.tls.lib=5" in region and
                   b"s4.tls.zero=0" in region,
                   "PT_TLS template values missing")
        report.add("s4test TLS fork isolation",
                   b"s4.tls.child.ok=1" in region and
                   b"s4.tls.parent.main=11" in region and
                   b"s4.tls.parent.lib=6" in region,
                   "child or parent TLS view wrong")
    # P3: dlopen/dlclose against /lib/libdl1.so, which is never a link-time
    # dependency of any program -- the module, its libs4 dependency and its
    # constructors/destructors can only come from the loader.
    region = step("systest dltest", br"dltest\.pass", "dltest dlopen/dlclose")
    if region is not None:
        report.add("dltest constructor/destructor",
                   region.count(b"dl1.ctor") >= 4 and
                   region.count(b"dl1.dtor") >= 3,
                   "init/fini did not run for every load/unload")
        report.add("dltest dependency + TLS + fork",
                   b"dltest.s4=1" in region and
                   b"dltest.tls.set=1" in region and
                   b"dltest.fork=1" in region and
                   b"dltest.fork.parent=1" in region,
                   "dependency/TLS/fork evidence missing")
        report.add("dltest reference counting",
                   b"dltest.same=1" in region and
                   b"dltest.close=1" in region and
                   b"dltest.unloaded=1" in region and
                   b"dltest.alive=1" in region,
                   "dlclose did not follow references")
        report.add("dltest visibility + errors",
                   b"dltest.local.hidden=1" in region and
                   b"dltest.global.visible=1" in region and
                   b"dltest.global.gone=1" in region and
                   b"dltest.error=1" in region and
                   b"dltest.errmsg=1" in region and
                   b"dltest.recover=1" in region,
                   "scope or error handling wrong")
        report.add("dltest M2 startup + RPATH/RUNPATH",
                   b"dltest.m2.startup=1" in region and
                   b"dltest.m2.rpath=1" in region and
                   b"dltest.m2.runpath=1" in region,
                   "startup init or DT_RPATH/DT_RUNPATH wrong")
        report.add("dltest M2 interposition + array order",
                   b"dltest.m2.interpose=1" in region and
                   b"dltest.m2.initorder=1" in region and
                   region.find(b"m2.alt.c1") >= 0 and
                   region.find(b"m2.alt.c2") > region.find(b"m2.alt.c1") and
                   region.find(b"m2.alt.d2") >= 0 and
                   region.find(b"m2.alt.d1") > region.find(b"m2.alt.d2"),
                   "interposition or INIT/FINI_ARRAY order wrong")
    step("cat /README.md", re.escape(README_LINE), "cat /README.md")
    # Builtin procfs/sysfs: the kernel's own view must be readable from ring
    # 3, report live numbers, and accept the one writable sysctl.
    step("ls /proc", br"meminfo", "ls /proc shows the builtin files")
    step("cat /proc/meminfo", br"MemTotal:[ ]+[0-9]+ kB", "cat /proc/meminfo")
    step("cat /proc/stat", br"ctxt [0-9]+", "cat /proc/stat")
    step("cat /proc/uptime", br"[0-9]+\.[0-9][0-9] [0-9]+\.[0-9][0-9]",
         "cat /proc/uptime")
    step("cat /proc/1/status", br"Name:\tinit", "cat /proc/1/status")
    step("cat /proc/1/stat", br"1 \(init\) S ", "cat /proc/1/stat")
    step("cat /proc/1/cmdline", br"/bin/init", "cat /proc/1/cmdline")
    step("cat /sys/block/sda/size", br"131072", "cat /sys/block/sda/size")
    step("cat /sys/kernel/osrelease", br"0\.1\.0-lnxrm",
         "cat /sys/kernel/osrelease")
    step("cat /proc/sys/kernel/hostname", br"lnxrm",
         "cat /proc/sys/kernel/hostname")
    quiet("echo smokehost > /proc/sys/kernel/hostname")
    step("cat /proc/sys/kernel/hostname", br"smokehost",
         "hostname sysctl accepts a write")
    quiet("echo lnxrm > /proc/sys/kernel/hostname")
    # /bin/ln from the shell.  The cleanup runs first because every
    # matrix flavour boots the same disk image -- the second flavour would
    # otherwise find the names the first one left and ln would answer EEXIST.
    # Short names on purpose: the 16550 can still lose a byte inside a
    # command, and a typo in a long path is a silent wrong name (the prompt
    # returns either way), so the markers stay small.
    quiet("rm /M3SL")
    quiet("rm /M3HL")
    # ln itself says nothing on success, so it goes through quiet(): step()
    # would wait for the prompt twice when the expected pattern IS the prompt.
    quiet("ln -s /README.md /M3SL")
    step("ls", br"M3SL@", "ls marks the symlink with @")
    step("cat /M3SL", re.escape(README_LINE), "cat follows the symlink")
    quiet("ln /README.md /M3HL")
    step("ls", br"M3HL\b", "ls shows the hard link")
    step("cat /M3HL", re.escape(README_LINE), "cat reads the hard link")
    quiet("rm /M3SL")
    quiet("rm /M3HL")
 # interactive face: a refused kill must SAY so, and an absent
    # pid must say that too (the old build printed nothing on success
    # *or* refusal -- impossible to tell apart).
    step("kill 1", br"kill: permission denied", "shell kill 1 refused")
    step("kill 9999", br"kill: no such process", "shell kill 9999 = ESRCH")

    if guest.send("systest"):
        region_start = guest.cursor
        m = guest.wait(br"systest\.done=1", args.timeout)
        report.add("shell: systest completed", m is not None,
                   "systest.done=1 missing")
        region = guest.region(region_start)
        for label, pat in SYSTEST_TAGS:
            report.add("systest %s" % label,
                       re.search(pat, region) is not None, "pattern not found")
        report.add("systest ran clean", b"command not found" not in region and
                   b"[PANIC]" not in region)
    else:
        report.add("shell: send 'systest'", False, "stdin closed")

    # pthread stress: mutex contention, cond signal/broadcast (broadcast is
    # the futex REQUEUE path) and create/join churn.  These are behaviour
    # tags, not mere output: a lost wakeup or a broken requeue turns one of
    # them to 0 instead of hanging the step.
    region = step("systest ptest", br"ptest\.done=1", "ptest pthread stress")
    if region is not None:
        report.add("ptest mutex exact under contention",
                   b"ptest.mutex=1" in region, "counted increments lost")
        report.add("ptest cond signal wakes exactly one",
                   b"ptest.cond.signal=1" in region, "signal woke 0 or 2+")
        report.add("ptest cond broadcast (requeue) wakes all",
                   b"ptest.cond.broadcast=1" in region, "broadcast left sleepers")
        report.add("ptest create/join churn", b"ptest.churn=6" in region,
                   "a create/join wave failed or a worker did not finish")
        # Two threads munmap the same address space in lockstep: every round
        # forces a cross-CPU shootdown, and the pattern read-back plus the
        # ps size check catch both a stale translation and a leaked mapping.
        report.add("ptest concurrent munmap (shared mm, TLB shootdown)",
                   b"ptest.munmap=1" in region,
                   "concurrent munmap failed, corrupted a page or leaked")

    # Sleepable FS mutex slow path: four writers churn one directory while a
    # reader scans it, so ext2's metadata mutex parks and hands off.
    region = step("fsstress", br"fsstress\.done=1",
                  "fsstress (sleepable FS mutex)")
    if region is not None:
        report.add("fsstress completed every round",
                   b"fsstress.rounds=120" in region, "a writer stopped early")
        report.add("fsstress data verified", b"fsstress.err=0" in region,
                   "a write/read/unlink round failed")

    # user drop: su starts a uid 1000 shell.  / stays root-owned, /tmp is the
    # world-writable place.
    if guest.send("su"):
        m = guest.wait(br"user@lnxrm\$ ")
        report.add("su starts an unprivileged shell", m is not None,
                   "no user@ prompt")
        if m is not None:
            guest.send("whoami")
            report.add("su shell runs as uid 1000",
                       guest.wait(br"whoami\.euid=1000") is not None,
                       "euid is not 1000")
            guest.wait(br"user@lnxrm\$ ")
            guest.send("touch /nope")
            report.add("user cannot create in /",
                       guest.wait(br"touch: cannot create '/nope'") is not None,
                       "create in / was allowed")
            guest.wait(br"user@lnxrm\$ ")
            guest.send("cd /tmp")
            guest.wait(br"user@lnxrm\$ ")
            guest.send("fsstress")
            report.add("fsstress works as an unprivileged user",
                       guest.wait(br"fsstress\.done=1") is not None,
                       "the user run did not finish")
            guest.wait(br"user@lnxrm\$ ")
            guest.send("exit")
            report.add("su shell exits back to root",
                       guest.wait(br"root@lnxrm\$ ") is not None,
                       "no root prompt after exit")
    else:
        report.add("shell: send 'su'", False, "stdin closed")

    tail_bytes = bytes(guest.buf)[-4096:]
    report.add("console still alive at shutdown", b"[PANIC]" not in tail_bytes)

# --------------------------------------------------------------------------
# phase 6: a forged directory record must be reported, never followed
# --------------------------------------------------------------------------
def ext2_geom(path):
    """The numbers needed to find an inode or a data block in the raw image:
    block size, block count, inode size and each group's inode table.

    Read straight from the two structures ext2_mount() reads -- the
    superblock at byte 1024 and the group descriptor table in the block
    after it -- so a forge written here and the driver cannot disagree
    about where anything lives."""
    with open(path, "rb") as f:
        head = f.read(8192)
    sb = head[1024:2048]
    blocks = struct.unpack_from("<I", sb, 4)[0]
    first = struct.unpack_from("<I", sb, 20)[0]
    bs = 1024 << struct.unpack_from("<I", sb, 24)[0]
    bpg = struct.unpack_from("<I", sb, 32)[0]
    ipg = struct.unpack_from("<I", sb, 40)[0]
    inosz = struct.unpack_from("<H", sb, 88)[0] or 128
    ngroups = (blocks + bpg - 1) // bpg if bpg else 1
    with open(path, "rb") as f:
        f.seek((first + 1) * bs)
        gd = f.read(32 * ngroups)
    return {"bs": bs, "blocks": blocks, "inosz": inosz, "ipg": ipg,
            "itable": [struct.unpack_from("<I", gd, g * 32 + 8)[0]
                       for g in range(ngroups)]}

def ext2_inode_off(geom, ino):
    """Byte offset of inode `ino` (1-based, the way debugfs prints it)."""
    g, idx = divmod(ino - 1, geom["ipg"])
    if g >= len(geom["itable"]):
        return None
    return geom["itable"][g] * geom["bs"] + idx * geom["inosz"]

def forge_bad_rec_len(path, geom, cyc, victim):
    """Make /CYC's first directory record claim 4 bytes.

    A scan that trusted it would compare names against bytes inside the
    record -- and, near the end of the block, against bytes past the
    buffer -- so the lookup has to stop and say so rather than follow it."""
    off = ext2_inode_off(geom, cyc)
    if off is None:
        return "cannot locate the /CYC inode"
    with open(path, "rb") as f:
        f.seek(off + 40)                 # i_block[0]: the directory's block
        dirblk = struct.unpack("<I", f.read(4))[0]
    if not dirblk or dirblk >= geom["blocks"]:
        return "/CYC has no usable data block (%d)" % dirblk
    with open(path, "r+b") as f:
        f.seek(dirblk * geom["bs"] + 4)  # rec_len of the record at offset 0
        f.write(struct.pack("<H", 4))
    return None

def forge_block_past_end(path, geom, cyc, victim):
    """Point /CYC/zzz.tst's first data block past the end of the volume.

    The name still resolves and the inode still reads, so the only thing
    that can refuse the read is the block layer's bounds check -- the
    answer a corrupted i_block has to get instead of a device I/O error."""
    off = ext2_inode_off(geom, victim)
    if off is None:
        return "cannot locate the /CYC/zzz.tst inode"
    with open(path, "r+b") as f:
        f.seek(off + 40)                 # i_block[0]
        f.write(struct.pack("<I", geom["blocks"] + 7))
    return None

def build_forged_image(forge):
    """Copy the rootfs, add /CYC with a file, prove the copy is clean, and
    only then hand it to `forge`.

    debugfs builds the directory (it writes the on-disk shape mtools used
    to), and the e2fsck pass *before* the forge is what makes the run mean
    anything: whatever the driver reports afterwards is our corruption and
    nothing else.  debugfs exits 0 even when a command in the script
    failed, so the two inodes are confirmed by asking for them -- the same
    test the Makefile runs over disk.img.

    forge(path, geom, dir_ino, file_ino) returns None on success or a
    one-line reason.  Returns (image path, detail) or (None, reason)."""
    img = os.path.join(SMOKE_DIR, "forged.img")
    # The transcript directory is created by the boot phase; this phase can
    # also run on its own (--no-build after a `make clean`), so create it
    # here instead of dying with a bare FileNotFoundError.
    os.makedirs(SMOKE_DIR, exist_ok=True)
    shutil.copyfile(DISK, img)

    tmp = os.path.join(SMOKE_DIR, "zzz.bin")
    with open(tmp, "wb") as f:
        f.write(b"FORGED DIRECTORY DATA\n" * 400)
    cmds = os.path.join(SMOKE_DIR, "forged.cmds")
    with open(cmds, "w") as f:
        f.write("mkdir /CYC\nwrite %s /CYC/zzz.tst\n" % tmp)
    rc, out = sh(["debugfs", "-w", "-f", cmds, img])
    if rc != 0:
        return None, "debugfs could not build /CYC: " + tail(out, 5)

    inos = {}
    for where in ("/CYC", "/CYC/zzz.tst"):
        rc, out = sh(["debugfs", "-R", "stat %s" % where, img])
        m = re.search(r"^Inode:\s*(\d+)", out, re.M)
        if not m:
            return None, "%s not on the forged image" % where
        inos[where] = int(m.group(1))

    if shutil.which("e2fsck"):
        rc, out = sh(["e2fsck", "-n", img], timeout=120)
        if rc != 0:
            return None, "copy is not clean before the forge: " + tail(out, 5)

    why = forge(img, ext2_geom(img), inos["/CYC"], inos["/CYC/zzz.tst"])
    if why:
        return None, why
    return img, None

FORGED_CASES = [
    # The two shapes a corrupted directory has to survive: a record the scan
    # must not trust, and an inode naming a block the volume does not have.
    # Both are reported by the driver itself -- the shell prompt coming back
    # afterwards is the second half of each assertion.
    ("bad-rec-len", forge_bad_rec_len,
     br"\[ext2\] directory inode \d+: rec_len \d+ invalid at offset \d+, lookup stopped"),
    ("block-past-end", forge_block_past_end,
     br"\[ext2\] block \d+ beyond the volume \(\d+ blocks\), read refused"),
]

def phase_forged_ext2(report, args, flavour=None):
    f = flavour or Flavour("default", args.mem, args.smp, args.qemu_args)
    label = "" if f.name == "default" else " [%s]" % f.name
    with Phase(report, "6/6 forged ext2%s" % label) as ph:
        if not (os.path.exists(BZIMAGE) and os.path.exists(DISK)):
            report.skip("forged ext2 cases", "nothing to boot")
            return ph.ok
        # The transcripts written below live next to the forged images; the
        # directory has to exist even when the boot phase never ran.
        os.makedirs(SMOKE_DIR, exist_ok=True)

        for label_, forge, warn in FORGED_CASES:
            img, info = build_forged_image(forge)
            if img is None:
                report.add("forged image (%s)" % label_, False, info)
                continue
            guest = Guest(args, args.timeout, disk=img, flavour=f)
            try:
                if guest.wait(SHELL_PROMPT, args.timeout) is None:
                    report.add("forged ext2 boot (%s)" % label_, False,
                               "no shell prompt")
                    dump_tail(guest)
                    continue
                guest.send("cat /CYC/zzz.tst")
                report.add("forged ext2 reported (%s)" % label_,
                           guest.wait(warn, args.timeout) is not None,
                           "driver stayed silent about the forged record")
                report.add("shell returns (%s)" % label_,
                           guest.wait(SHELL_PROMPT, args.timeout) is not None,
                           "guest hung walking the forged directory")
            finally:
                # same non-default suffix as the main transcript: an smp1
                # run must not overwrite the smp2 evidence
                stem = "serial-forged-%s" % label_.split()[0]
                if f.name != "default":
                    stem += "-%s" % f.name
                if f.smp != 2:
                    stem += "-smp%d" % f.smp
                with open(os.path.join(SMOKE_DIR, stem + ".log"), "wb") as fh:
                    fh.write(bytes(guest.buf))
                guest.stop()
        return ph.ok

# --------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser(description="lnxrm smoke test")
    ap.add_argument("--no-build", action="store_true",
                    help="reuse the artifacts already in build/")
    ap.add_argument("--clean", action="store_true",
                    help="make clean before building")
    ap.add_argument("--timeout", type=float, default=420.0,
                    help="seconds allowed per wait (default 420: TCG boots "
                         "measured near 240s end-to-end -- the ENOSPC case "
                         "alone fills the 62 MiB volume through the journal, "
                         "~2 minutes of PIO -- so leave host-noise headroom)")
    ap.add_argument("--jobs", type=int, default=None,
                    help="make -jN (default: 2x cores)")
    ap.add_argument("--qemu-args", default="",
                    help="extra QEMU arguments as one quoted string")
    ap.add_argument("--smp", type=int, default=2, metavar="N",
                    help="guest CPU count (default 2).  1 switches the boot "
                         "markers to the single-CPU pair -- this is the old "
                         "scripts/smoke_smp1.py folded in here")
    ap.add_argument("--repeat", type=int, default=1, metavar="N",
                    help="OBS-1 jitter gate: run the boot+shell and forged-ext2 "
                         "phases N times (default 1 = unchanged).  "
                         "toolchain/build/artifacts stay single-shot; every "
                         "failing round keeps its serial transcript as "
                         "build/smoke/serial-fail-<round>.log instead of "
                         "letting the next round overwrite the evidence")
    ap.add_argument("--mem", type=int, default=256, metavar="MIB",
                    help="guest RAM in MiB (default 256).  Raise above the "
                         "kernel's managed window (>=1024) to exercise a "
                         "physical window that spans >1 GiB")
    ap.add_argument("--flavours", default="",
                    help="comma-separated boot shapes to run (default: all): "
                         "default, kvm, mem128, mem2048, dual-disk, iso.  "
                         "For a fast loop use '--flavours default' -- the "
                         "matrix shapes are boot-contract extras, not a "
                         "second copy of the conformance checks")
    args = ap.parse_args()
    if args.smp < 1:
        ap.error("--smp must be >= 1")
    if args.mem < 16:
        ap.error("--mem must be >= 16")
    if args.repeat < 1:
        ap.error("--repeat must be >= 1")
    # Empty means "every shape" (the gate's default).  A named subset keeps
    # the fast loop honest: it runs the same phases, just fewer boot shapes.
    wanted = {s.strip() for s in args.flavours.split(",") if s.strip()}
    known = {"default", "kvm", "mem128", "mem2048", "dual-disk", "iso"}
    unknown = wanted - known
    if unknown:
        ap.error("unknown --flavours: %s (known: %s)"
                 % (", ".join(sorted(unknown)), ", ".join(sorted(known))))
    def wants(name):
        return not wanted or name in wanted

    print("lnxrm smoke test  (root: %s, -smp %d, -m %d, -repeat %d)"
          % (ROOT, args.smp, args.mem, args.repeat))
    report = Report()

    # The build scripts are host logic; broken, they produce an image that
    # builds but triple-faults, so their unit tests gate everything below.
    if not phase_host_tests(report):
        return finish(report)

    if not phase_toolchain(report):
        return finish(report)
    if not phase_build(report, args):
        return finish(report)
    if not phase_artifacts(report):
        return finish(report)

    default = Flavour("default", args.mem, args.smp, args.qemu_args)
    iso_ok = phase_iso(report) if wants("iso") else False

    # the three phases above are build work once. The two that
    # actually boot the guest are what jitter shows up in (the one observed
    # incident was a device FLUSH CACHE error in a single boot), so they are
    # the unit that repeats.  A failing round keeps its transcript (the next
    # round overwrites serial.log) and the loop keeps going on purpose: a
    # later green round next to a red one is exactly the intermittency this
    # gate has to tell apart from a hard break.
    if wants("default"):
        for rnd in range(1, args.repeat + 1):
            if args.repeat > 1:
                print("\n" + "=" * 60 +
                      "\nround %d/%d (OBS-1 repeat gate)" % (rnd, args.repeat) +
                      "\n" + "=" * 60, flush=True)
            before = len(report.failed)
            booted = phase_boot_and_shell(report, args, default)
            if not booted:
                if len(report.failed) > before:
                    save_failed_serial(args, rnd)
                continue  # no point forging ext2 records on a guest that won't boot
            if not phase_forged_ext2(report, args, default):
                if len(report.failed) > before:
                    save_failed_serial(args, rnd)

    # the matrix runs once, after the repeat gate. A failing flavour
    # keeps its own transcript (serial-<flavour>.log); it does not stop the
    # rest, so one red boot shape names itself instead of hiding the others.
    extras = [f for f in matrix_flavours(report, args, iso_ok) if wants(f.name)]
    for f in extras:
        print("\n" + "=" * 60 +
              "\nmatrix flavour %s (-m %d, -smp %d, boot=%s)"
              % (f.name, f.mem, f.smp, f.boot) +
              "\n" + "=" * 60, flush=True)
        before = len(report.failed)
        if not phase_boot_and_shell(report, args, f):
            if len(report.failed) > before:
                save_failed_serial(args, 1, f.name)
    return finish(report)

# --------------------------------------------------------------------------
# the boot-shape matrix
# --------------------------------------------------------------------------
def phase_iso(report):
    """Build build/lnxrm.iso for the ISO flavour.  This is the one artifact
    the default gate never needed, so it is built here rather than guessed
    at: a stale ISO would boot an old kernel and pass for the wrong reason.

    KTEST is passed explicitly from this process's environment: the smoke
    gate booted the KTEST=1 kernel, and a bare `make imageiso` would default
    to KTEST=0, rebuild bzImage and ship an ISO whose guest never prints the
    [ktest] markers phase 4 requires.  Returns True when the image is
    current."""
    with Phase(report, "3b/6 ISO image") as ph:
        if shutil.which("grub-mkrescue") is None:
            report.skip("build/lnxrm.iso",
                        "grub-mkrescue not installed (grub-pc-bin/xorriso)")
            return False
        ktest = os.environ.get("KTEST", "0")
        rc, out = sh(["make", "KTEST=%s" % ktest, "imageiso"],
                     timeout=BUILD_TIMEOUT)
        report.add("make imageiso (KTEST=%s)" % ktest, rc == 0, tail(out, 10))
        if rc != 0:
            return False
        return ph.ok

def matrix_flavours(report, args, iso_ok):
    """The extra boot shapes the gate runs, in a deterministic
    order.  Each one inherits the caller's qemu args (so -machine q35 stays
    in force) and gets its own transcript name."""
    out = []

    kvm_ok, kvm_why = kvm_usable()
    if kvm_ok:
        # make run's default when KVM is usable.  -cpu host is what a KVM
        # guest must name; qemu64 is a TCG model and KVM rejects it.
        out.append(Flavour("kvm", args.mem, args.smp,
                           args.qemu_args + " -enable-kvm", cpu="host"))
    else:
        report.skip("matrix flavour kvm", kvm_why)

    for mib in (128, 2048):
        if mib == args.mem:
            continue
        # The low tier proves the kernel is not quietly assuming the default
        # 256 MiB; 2048 reaches the top of the PMM's managed window
        # (PMM_WINDOW_TOP, 2 GiB), which is where the E820/window arithmetic
        # has to clamp instead of walking off the map.
        out.append(Flavour("mem%d" % mib, mib, args.smp, args.qemu_args))

    # P0 scalability gate: the same functional suite on four CPUs.  TCG only
    # proves correctness here; throughput numbers come from a KVM run.
    if args.smp != 4:
        out.append(Flavour("smp4", args.mem, 4, args.qemu_args))

    disk2 = os.path.join(SMOKE_DIR, "disk2.img")
    try:
        os.makedirs(SMOKE_DIR, exist_ok=True)
        shutil.copyfile(DISK, disk2)
    except OSError as e:
        report.skip("matrix flavour dual-disk", "cannot copy disk.img: %s" % e)
    else:
        # A second volume with /bin/init must take /mnt, not displace "/":
        # that is the placement rule, and the one thing a second disk adds
        # to the boot contract.
        out.append(Flavour("dual-disk", args.mem, args.smp, args.qemu_args,
                           extra_disks=[disk2],
                           extra_markers=[
                               ("second disk mounted at /mnt",
                                br"\[vfs\] ext2 mounted at /mnt \(whole disk"),
                           ]))

    if iso_ok and os.path.exists(ISO):
        out.append(Flavour("iso", args.mem, args.smp, args.qemu_args,
                           boot="iso", iso=ISO))
    return out

def save_failed_serial(args, rnd, flavour="default"):
    """Copy this round's serial transcript aside before the next
    round overwrites it.  Returns the kept path (or None if the round died
    before a transcript existed)."""
    src = serial_log_path(args.smp, flavour)
    if not os.path.exists(src):
        return None
    stem = "serial-fail-%d" % rnd
    if flavour != "default":
        stem += "-%s" % flavour
    if args.smp != 2:
        stem += "-smp%d" % args.smp
    dst = os.path.join(SMOKE_DIR, stem + ".log")
    shutil.copyfile(src, dst)
    print("\n  round %d failed -- serial transcript kept: %s"
          % (rnd, os.path.relpath(dst, ROOT)), flush=True)
    return dst

def finish(report):
    failed = report.failed
    total = len(report.checks)
    print("\n" + "=" * 60)
    if failed:
        print("FAIL  %d/%d checks failed" % (len(failed), total))
        for name, _, detail in failed:
            print("  - %s%s" % (name, ("  <- " + detail) if detail else ""))
    else:
        print("PASS  %d/%d checks" % (total, total))
    if report.skipped:
        print("skipped: " + ", ".join(n for n, _ in report.skipped))
    print("=" * 60)
    return 1 if failed else 0

# --------------------------------------------------------------------------
# host unit tests (the first phase of `make smoke`): the build scripts that
# decide whether a bzImage is bootable are pure host logic, so they are
# tested here too.  Getting them wrong produces an image that builds, ships
# and triple-faults on the first real boot:
#   bzimage.py check  asserts the decompression memory budget
#   bzimage.py patch  fills setup_sects / syssize / init_size / handover
# --------------------------------------------------------------------------
SCRIPTS = os.path.join(ROOT, "scripts")

def run_script(name, *args):
    return subprocess.run(
        [sys.executable, os.path.join(SCRIPTS, name)] + [str(a) for a in args],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

class CheckDecompress(unittest.TestCase):
    def test_budget_accepts_an_image_that_fits(self):
        with tempfile.TemporaryDirectory() as td:
            kernel = os.path.join(td, "vmlinux.bin")
            gz = os.path.join(td, "vmlinux.bin.gz")
            # Exactly at both limits: 0x100000 bytes of output, 0xF0000 of
            # gzip input (STACK_TOP - STACK_MARGIN - GZIP_BASE).
            with open(kernel, "wb") as f:
                f.write(b"\0" * 0x100000)
            with open(gz, "wb") as f:
                f.write(b"\0" * 0xF0000)
            p = run_script("bzimage.py", "check", kernel, gz)
            self.assertEqual(p.returncode, 0, p.stderr)

    def test_budget_rejects_output_that_reaches_the_inflate_code(self):
        with tempfile.TemporaryDirectory() as td:
            kernel = os.path.join(td, "vmlinux.bin")
            gz = os.path.join(td, "vmlinux.bin.gz")
            with open(kernel, "wb") as f:
                f.write(b"\0" * (0x100000 + 1))
            with open(gz, "wb") as f:
                f.write(b"\0" * 16)
            p = run_script("bzimage.py", "check", kernel, gz)
            self.assertNotEqual(p.returncode, 0)
            self.assertIn("over the", p.stderr)

    def test_budget_rejects_gzip_input_that_reaches_the_stack(self):
        with tempfile.TemporaryDirectory() as td:
            kernel = os.path.join(td, "vmlinux.bin")
            gz = os.path.join(td, "vmlinux.bin.gz")
            with open(kernel, "wb") as f:
                f.write(b"\0" * 16)
            with open(gz, "wb") as f:
                f.write(b"\0" * (0xF0000 + 1))
            p = run_script("bzimage.py", "check", kernel, gz)
            self.assertNotEqual(p.returncode, 0)
            self.assertIn("over the", p.stderr)

class PatchBzImage(unittest.TestCase):
    SETUP = 2048      # 4 sectors: the minimum this script accepts
    PAYLOAD = 10000

    def make_image(self, td):
        path = os.path.join(td, "bzImage")
        data = bytearray(self.SETUP + self.PAYLOAD)
        data[0x1FE:0x200] = b"\x55\xaa"
        data[0x202:0x206] = b"HdrS"
        with open(path, "wb") as f:
            f.write(data)
        return path

    def test_header_fields_are_filled(self):
        with tempfile.TemporaryDirectory() as td:
            path = self.make_image(td)
            handover = 0x100000 + 0x200 + 0x1234
            p = run_script("bzimage.py", "patch", path, self.SETUP, hex(handover))
            self.assertEqual(p.returncode, 0, p.stderr)
            with open(path, "rb") as f:
                data = bytearray(f.read())
            self.assertEqual(data[0x1F1], self.SETUP // 512 - 1)
            self.assertEqual(struct.unpack_from("<I", data, 0x1F4)[0],
                             (self.PAYLOAD + 15) // 16)
            self.assertEqual(struct.unpack_from("<I", data, 0x264)[0], 0x1234)
            # max(4 MiB, round_up(payload, 2 MiB) + 2 MiB): a 10 000-byte
            # payload rounds to 2 MiB (+2 MiB headroom), below the 4 MiB floor.
            self.assertEqual(struct.unpack_from("<I", data, 0x260)[0], 0x400000)

    def test_a_payload_below_two_kib_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            path = self.make_image(td)
            p = run_script("bzimage.py", "patch", path, 512)
            self.assertNotEqual(p.returncode, 0)

    def test_a_missing_header_magic_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            path = self.make_image(td)
            with open(path, "rb") as f:
                data = bytearray(f.read())
            data[0x202:0x206] = b"XXXX"
            with open(path, "wb") as f:
                f.write(data)
            p = run_script("bzimage.py", "patch", path, self.SETUP)
            self.assertNotEqual(p.returncode, 0)
            self.assertIn("HdrS", p.stderr)

def phase_host_tests(report):
    """The bzimage.py unit tests, as the first phase of the one gate.

    unittest owns the detail lines; the smoke report gets one check so the
    final tally stays comparable, and a failure prints the captured runner
    output instead of swallowing it."""
    with Phase(report, "host build scripts") as ph:
        loader = unittest.TestLoader()
        suite = unittest.TestSuite()
        suite.addTests(loader.loadTestsFromTestCase(CheckDecompress))
        suite.addTests(loader.loadTestsFromTestCase(PatchBzImage))
        stream = io.StringIO()
        result = unittest.TextTestRunner(stream=stream, verbosity=2).run(suite)
        ok = result.wasSuccessful()
        report.add("host build-script unit tests (%d)" % result.testsRun, ok)
        if not ok:
            sys.stdout.write(stream.getvalue())
    return ph.ok

if __name__ == "__main__":
    sys.exit(main())
