#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0

"""No-module systest run: the positive half of the ps2 60..65 contract.

The normal smoke image carries /mod/ps2-*.km, so both PS/2 roles are owned
and systest can only assert the refusals.  This target boots a copy of the
same root with the two .km files removed, then runs /bin/systest and checks
the 24 positive tags (claim/idempotence, 0xEE echo, 0x20 config read, irq
off/on, bad arguments, release, exit auto-release, forked conflict).

Usage: systest_ps2.py <disk.img> [--timeout S]
"""

import argparse
import os
import re
import sys
import types

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import smoke_test as smoke  # noqa: E402


# Exactly the 24 tags t_ps2() emits when the roles are free.
PS2_TAGS = [
    ("claim KBD = 0", br"ps2\.claim\.kbd=0\b"),
    ("claim is idempotent", br"ps2\.claim\.idem=0\b"),
    ("claim bad role = -EINVAL", br"ps2\.claim\.badrole=-22\b"),
    ("read empty OBF = -EAGAIN", br"ps2\.read\.empty=-11\b"),
    ("write 0xEE accepted", br"ps2\.write\.echo\.ret=0\b"),
    ("read back 0xEE (238, positive)", br"ps2\.read\.echo=238\b"),
    ("cmd 0x20 accepted", br"ps2\.cmd\.config\.ret=0\b"),
    ("config byte is in 0..255", br"ps2\.read\.config\.ok=1\b"),
    ("irq(off) accepted", br"ps2\.irq\.off=0\b"),
    ("irq(on) accepted", br"ps2\.irq\.on=0\b"),
    ("write bad value = -EINVAL", br"ps2\.write\.badval=-22\b"),
    ("cmd bad role = -EINVAL", br"ps2\.cmd\.badrole=-22\b"),
    ("read bad role = -EINVAL", br"ps2\.read\.badrole=-22\b"),
    ("irq bad value = -EINVAL", br"ps2\.irq\.badval=-22\b"),
    ("release owner = 0", br"ps2\.release\.owner=0\b"),
    ("release twice = -EACCES", br"ps2\.release\.again=-13\b"),
    ("cmd after release = -EACCES", br"ps2\.cmd\.after\.release=-13\b"),
    ("write after release = -EACCES", br"ps2\.write\.after\.release=-13\b"),
    ("read after release = -EACCES", br"ps2\.read\.after\.release=-13\b"),
    ("irq after release = -EACCES", br"ps2\.irq\.after\.release=-13\b"),
    ("child claim MOUSE = 0", br"ps2\.child\.claim=0\b"),
    ("claim after child exit = 0", br"ps2\.exit\.release=0\b"),
    ("child conflict = -EBUSY", br"ps2\.conflict\.child=-16\b"),
    ("release MOUSE = 0", br"ps2\.release\.mouse=0\b"),
]


def main():
    ap = argparse.ArgumentParser(description="lnxrm no-module ps2 systest")
    ap.add_argument("disk", help="disk image without /mod/*.km")
    ap.add_argument("--timeout", type=float, default=420.0)
    ap.add_argument("--mem", type=int, default=256)
    ap.add_argument("--smp", type=int, default=2)
    asys = ap.parse_args()

    if not os.path.exists(smoke.BZIMAGE) or not os.path.exists(asys.disk):
        print("error: build/bzImage or %s missing" % asys.disk)
        return 2

    # q35 is the only machine with the AHCI disk stack this kernel builds
    # (the old PIIX IDE driver is gone); without it init cannot mount /
    # and the guest never reaches a shell prompt.
    args = types.SimpleNamespace(mem=asys.mem, smp=asys.smp,
                                 qemu_args="-machine q35", timeout=asys.timeout)
    guest = smoke.Guest(args, asys.timeout, disk=asys.disk)
    try:
        if guest.wait(smoke.SHELL_PROMPT, asys.timeout) is None:
            print("FAIL: no shell prompt on the no-module image")
            smoke.dump_tail(guest)
            return 1
        if not guest.send("systest"):
            print("FAIL: stdin closed")
            return 1
        if guest.wait(br"systest\.done=1", asys.timeout) is None:
            print("FAIL: systest.done=1 missing")
            smoke.dump_tail(guest)
            return 1

        region = bytes(guest.buf)
        failed = 0
        for label, pat in PS2_TAGS:
            ok = re.search(pat, region) is not None
            print("  %s  %s" % ("PASS" if ok else "FAIL", label))
            failed += 0 if ok else 1

        print("\n" + "=" * 60)
        if failed:
            print("FAIL  %d/%d ps2 checks failed" % (failed, len(PS2_TAGS)))
        else:
            print("PASS  %d/%d ps2 checks" % (len(PS2_TAGS), len(PS2_TAGS)))
        print("=" * 60)
        return 1 if failed else 0
    finally:
        smoke.os.makedirs(smoke.SMOKE_DIR, exist_ok=True)
        with open(os.path.join(smoke.SMOKE_DIR, "serial-systest-nomod.log"), "wb") as f:
            f.write(bytes(guest.buf))
        guest.stop()


if __name__ == "__main__":
    sys.exit(main())
