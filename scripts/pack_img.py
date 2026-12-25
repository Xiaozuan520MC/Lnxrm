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
"""Pack build/disk.img: a 64 MiB ext2 root image populated from build artifacts.

Replaces the inline shell recipe in the root Makefile.  It does three things:

  1. Create a 64 MiB blank file and mke2fs it as ext2 (4 KiB blocks, no
     journal, 16384 inodes of 256 B, one group) -- the geometry the ext2
     driver and the smoke test are written against.
  2. Populate it with debugfs: /README.md, /bin/<programs>, /lib/<ld.so +
     libulib.so>, /mod/<*.km>.
  3. Verify every expected path resolves to an inode (debugfs exits 0 even
     when a `write` silently fails, so the exit status alone is not enough).

Usage:
    python3 scripts/pack_img.py <build_dir> <readme> <output.img> \
        --user-elfs <file>... --libs <file>[=<dest>]... --mods <file>...

A --libs entry may carry an explicit destination, e.g.
    --libs build/lib/libm2base.so=build/lib/m2/libm2deep.so
    --libs build/lib/m2/libm2deep.so=/lib/m2/libm2deep.so
Without `=`, the library is written to /lib/<basename>.

The build_dir is only used to locate mke2fs/debugfs by name (they must be on
PATH) and to write the throwaway debugfs command script into.
"""

import os
import re
import sys
import subprocess


def die(msg, code=1):
    sys.stderr.write("pack_img.py: error: %s\n" % msg)
    sys.exit(code)


def run(cmd, **kw):
    """Run a command, printing its combined output on failure."""
    proc = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if proc.returncode != 0:
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        die("command failed: %s" % " ".join(cmd), proc.returncode)
    return proc


def main(argv):
    if len(argv) < 5:
        die("usage: pack_img.py <build_dir> <readme> <output.img> "
            "--user-elfs <file>... --libs <file>... --mods <file>...")

    build_dir, readme, output = argv[1], argv[2], argv[3]

    # Parse the three optional --* lists from the remaining arguments.
    user_elfs, libs, mods = [], [], []
    cur = None
    for tok in argv[4:]:
        if tok == "--user-elfs":
            cur = user_elfs
        elif tok == "--libs":
            cur = libs
        elif tok == "--mods":
            cur = mods
        else:
            if cur is None:
                die("unexpected argument: %s" % tok)
            cur.append(tok)

    if not os.path.isfile(readme):
        die("readme not found: %s" % readme)
    lib_entries = []
    for tok in libs:
        if "=" in tok:
            src, dest = tok.split("=", 1)
        else:
            src, dest = tok, "/lib/" + os.path.basename(tok)
        if not dest.startswith("/"):
            die("library destination is not absolute: %s" % dest)
        lib_entries.append((src, dest))
    for f in user_elfs + [s for s, _ in lib_entries] + mods:
        if not os.path.isfile(f):
            die("source file not found: %s" % f)

    os.makedirs(build_dir, exist_ok=True)

    # ---- 1. blank 64 MiB image ---------------------------------------
    with open(output, "wb") as f:
        f.truncate(64 * 1024 * 1024)

    # ---- 2. mke2fs: plain ext2, geometry pinned ----------------------
    run([
        "mke2fs", "-q", "-t", "ext2", "-F",
        "-b", "4096", "-I", "256", "-N", "16384",
        "-O", "^has_journal", output,
    ])

    # ---- 3. debugfs command script -----------------------------------
    # Swap v1: one 4 KiB page per slot, preallocated so the kernel can walk
    # the block map once at boot and then use raw LBAs.
    # debugfs keeps all-zero files sparse, so fill with a scratch pattern:
    # swap contents are written before they are ever read.
    swap_zero = os.path.join(build_dir, "swap.zero")
    chunk = b"\x5a" * (1024 * 1024)
    with open(swap_zero, "wb") as f:
        for _ in range(8):
            f.write(chunk)

    cmds = []
    cmds.append("write %s /README.md" % readme)    # debugfs' `write` keeps the source file's mode, which depends on the
    # builder's umask.  Pin it so stat's st_mode is the same everywhere.
    cmds.append("sif /README.md mode 0100644")
    cmds.append("mkdir /bin")
    for f in user_elfs:
        cmds.append("write %s /bin/%s" % (f, os.path.basename(f)))
        # debugfs' `write` creates 0644.  A program the permission model
        # must let someone exec needs an x bit, so every packed program is
        # 0755 -- the same mode a build tree's binary carries.
        cmds.append("sif /bin/%s mode 0100755" % os.path.basename(f))
    cmds.append("mkdir /lib")
    lib_dirs = sorted({os.path.dirname(d) for _, d in lib_entries
                       if os.path.dirname(d) != "/lib"},
                      key=lambda p: (p.count("/"), p))
    for d in lib_dirs:
        cmds.append("mkdir %s" % d)
    for src, dest in lib_entries:
        cmds.append("write %s %s" % (src, dest))
        cmds.append("sif %s mode 0100755" % dest)
    cmds.append("mkdir /mod")
    for f in mods:
        cmds.append("write %s /mod/%s" % (f, os.path.basename(f)))
    # The one world-writable place a uid 1000 shell can use.
    cmds.append("mkdir /tmp")
    cmds.append("sif /tmp mode 041777")
    cmds.append("write %s /swap.img" % swap_zero)
    cmds.append("sif /swap.img mode 0100600")

    cmds_path = os.path.join(build_dir, "disk.cmds")
    with open(cmds_path, "w") as f:
        f.write("\n".join(cmds) + "\n")

    run(["debugfs", "-w", "-f", cmds_path, output])

    # ---- 4. verify every expected path has an inode ------------------
    expected = ["/README.md", "/bin", "/lib", "/mod", "/tmp", "/swap.img"]
    expected += ["/bin/%s" % os.path.basename(f) for f in user_elfs]
    expected += [d for _, d in lib_entries]
    expected += [d for d in lib_dirs]
    expected += ["/mod/%s" % os.path.basename(f) for f in mods]

    missing = []
    for p in expected:
        out = subprocess.run(
            ["debugfs", "-R", "stat %s" % p, output],
            capture_output=True, text=True,
        ).stdout
        if not re.search(r"^Inode:", out, re.M):
            missing.append(p)
    if missing:
        die("disk.img is missing:%s (see %s/disk.log)"
            % (" " + " ".join(missing), build_dir))

    # ---- 5. /README.md must be >= 20 bytes, mode has 0400 and 0222 ---
    out = subprocess.run(
        ["debugfs", "-R", "stat /README.md", output],
        capture_output=True, text=True,
    ).stdout
    size = None
    mode = None
    for line in out.splitlines():
        if size is None:
            m = re.search(r"Size:\s*(\d+)", line)
            if m:
                size = int(m.group(1))
        if mode is None:
            m = re.search(r"Mode:\s*(\w+)", line)
            if m:
                mode = m.group(1)
        if size is not None and mode is not None:
            break
    if size is None or size < 20:
        die("/README.md on %s is too small (size=%s), want >= 20 bytes"
            % (output, size))
    # debugfs prints Mode as e.g. "0400|0222" or a single octal; parse both.
    mode_bits = 0
    if mode:
        for part in re.findall(r"\d+", mode):
            mode_bits |= int(part, 8)
    if (mode_bits & 0o400) == 0 or (mode_bits & 0o222) == 0:
        die("/README.md on %s has unusable mode %s, want 0400|0222"
            % (output, mode))

    print("  DISK    %s" % output)


if __name__ == "__main__":
    main(sys.argv)
