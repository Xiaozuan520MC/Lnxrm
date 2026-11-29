#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0

"""Assert the S3.5 decompression memory budget before bzImage is built.

arch/decompress_head.S fixes three run-time zones (all identity-mapped):

    0x100000  inflate output   -- the kernel is decompressed here
    0x200000  inflate code     -- copied there and executed while the output
                                  above is being written, so the decompressed
                                  kernel must never reach it
    0x300000  gzip input       -- the compressed kernel is copied here
    0x400000  grow-down stack  -- rsp starts here and grows down into the
                                  zone above 0x300000

This script turns those layout facts into a build error instead of a
triple fault that only shows up on the target machine.

Usage: check_decompress.py <vmlinux.bin> <vmlinux.bin.gz>
"""

import sys

KERNEL_BASE = 0x100000
INFLATE_CODE = 0x200000
GZIP_BASE = 0x300000
STACK_TOP = 0x400000
STACK_MARGIN = 0x10000  # 64 KiB headroom for stack growth


def fail(msg):
    sys.stderr.write("check_decompress: %s\n" % msg)
    return 1


def main():
    if len(sys.argv) != 3:
        sys.stderr.write("usage: %s <vmlinux.bin> <vmlinux.bin.gz>\n"
                         % sys.argv[0])
        return 1

    with open(sys.argv[1], "rb") as f:
        kernel = len(f.read())
    with open(sys.argv[2], "rb") as f:
        gz = len(f.read())

    rc = 0
    limit = INFLATE_CODE - KERNEL_BASE
    if kernel > limit:
        rc |= fail("vmlinux.bin is %d bytes, over the %d-byte window the "
                   "decompressor writes at %#x: the output would overwrite "
                   "the inflate code running at %#x"
                   % (kernel, limit, KERNEL_BASE, INFLATE_CODE))

    limit = (STACK_TOP - STACK_MARGIN) - GZIP_BASE
    if gz > limit:
        rc |= fail("vmlinux.bin.gz is %d bytes, over the %d-byte window "
                   "[%#x, %#x): the gzip input would collide with the "
                   "decompressor stack at %#x"
                   % (gz, limit, GZIP_BASE, STACK_TOP - STACK_MARGIN,
                      STACK_TOP))

    return rc


if __name__ == "__main__":
    sys.exit(main())
