#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0

"""Patch setup.bin's final long-mode jmp target.

With S3.5 (gzip decompression), setup.asm no longer jumps directly to
_start64.  It jumps to the decompression stub's 64-bit body
(decompress_entry64, baked from build/decompress.elf by the Makefile).
The stub inflates the gzip-compressed kernel back to 0x100000 and then
jumps to _start64's physical entry (kernel_entry_phys), so start_kernel()
runs exactly as before.

Usage: patch_setup_jmp.py <setup.bin> [target]

If target is omitted, 0x100000 is used.  Idempotent: if the instruction
already targets <target>, it is a no-op.
"""
import struct
import sys

SENTINEL = 0xF00DFACE
DEFAULT_TARGET = 0x100000


def main():
    if len(sys.argv) not in (2, 3):
        sys.stderr.write("usage: %s <setup.bin> [target]\n" % sys.argv[0])
        return 1

    setup_bin = sys.argv[1]
    target = int(sys.argv[2], 0) if len(sys.argv) == 3 else DEFAULT_TARGET

    with open(setup_bin, "rb") as f:
        data = bytearray(f.read())

    # Find the `jmp dword 0x18:imm32` instruction (EA imm32 1800).
    idx = None
    for i in range(len(data) - 7):
        if data[i] != 0xEA:
            continue
        sel = struct.unpack_from("<H", data, i + 5)[0]
        if sel != 0x0018:
            continue
        imm = struct.unpack_from("<I", data, i + 1)[0]
        # SENTINEL (fresh setup.bin) or a previous stub target: the stub is
        # linked at 0x100000, so any target in [0x100000, 0x200000) is ours.
        if imm == SENTINEL or imm == target or 0x100000 <= imm < 0x200000:
            idx = i
            break

    if idx is None:
        raise SystemExit("could not find `jmp 0x18:{0x%08X}` in %s"
                         % (SENTINEL, setup_bin))

    imm = struct.unpack_from("<I", data, idx + 1)[0]
    if imm == target:
        return 0

    struct.pack_into("<I", data, idx + 1, target)
    with open(setup_bin, "wb") as f:
        f.write(bytes(data))
    return 0


if __name__ == "__main__":
    sys.exit(main())
