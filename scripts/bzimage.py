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

"""Build-time helpers for the lnxrm bzImage.

One entry point for the three steps the Makefile runs while it assembles the
boot image; they all describe the same object and run in this order:

  check        assert the decompression memory budget
  patch-setup  fill setup.bin's final long-mode jmp target
  patch        fill the bzImage setup header after concatenation

Usage:
  bzimage.py check <vmlinux.bin> <vmlinux.bin.gz>
  bzimage.py patch-setup <setup.bin> [target]
  bzimage.py patch <bzImage> <payload_off> [efi_handover_addr]

All three live in one file, which makes the order explicit and gives the host
tests (the first phase of `make smoke`) one script to drive.

Boot protocol facts `patch` fills (Documentation/arch/x86/boot.rst):

  offset 0x1F1 (byte) : setup_sects
        Size of the setup code in 512-byte sectors, **minus one**.
        A value of 0 is special and means 4 sectors (2 KiB).

  offset 0x1F4 (dword): syssize
        Size of the protected-mode payload in 16-byte paragraphs.

  offset 0x260 (dword): init_size
        Memory the loader must keep for the kernel.

  offset 0x264 (dword): handover_offset
        Address of the 64-bit EFI handover entry, relative to the 64-bit
        boot-protocol entry at payload offset 0x200.  Linux defines it as
        "relative to the protected-mode kernel", fills
        (efi64_stub_entry - 0x200) and every loader adds 0x200 back
        ("Yes, this is really how we defined it" -- Linux build.c).  So an
        entry at absolute address A is stored as A - (0x100000 + 0x200).
"""

import os
import struct
import sys

PROG = os.path.basename(sys.argv[0]) or "bzimage.py"

# --- check: decompression memory budget -----------------------------------
# arch/decompress_head.S fixes three run-time zones (all identity-mapped):
#   0x100000  inflate output   -- the kernel is decompressed here
#   0x200000  inflate code     -- copied there and executed while the output
#                                above is being written, so the decompressed
#                                kernel must never reach it
#   0x300000  gzip input       -- the compressed kernel is copied here
#   0x400000  grow-down stack  -- rsp starts here and grows down
KERNEL_BASE = 0x100000
INFLATE_CODE = 0x200000
GZIP_BASE = 0x300000
STACK_TOP = 0x400000
STACK_MARGIN = 0x10000  # 64 KiB headroom for stack growth

# --- patch-setup: final long-mode jmp in setup.bin ------------------------
SENTINEL = 0xF00DFACE
DEFAULT_JMP_TARGET = 0x100000


def usage():
    sys.stderr.write(
        "usage: %s check <vmlinux.bin> <vmlinux.bin.gz>\n"
        "       %s patch-setup <setup.bin> [target]\n"
        "       %s patch <bzImage> <payload_off> [efi_handover_addr]\n"
        % (PROG, PROG, PROG))


def check_fail(msg):
    sys.stderr.write("bzimage check: %s\n" % msg)
    return 1


def cmd_check(argv):
    """Assert the decompressed kernel and gzip copy fit their fixed zones.

    This turns a layout fact into a build error instead of a triple fault
    that only shows up on the target machine."""
    if len(argv) != 2:
        sys.stderr.write("usage: %s check <vmlinux.bin> <vmlinux.bin.gz>\n"
                         % PROG)
        return 1

    with open(argv[0], "rb") as f:
        kernel = len(f.read())
    with open(argv[1], "rb") as f:
        gz = len(f.read())

    rc = 0
    limit = INFLATE_CODE - KERNEL_BASE
    if kernel > limit:
        rc |= check_fail("vmlinux.bin is %d bytes, over the %d-byte window "
                         "the decompressor writes at %#x: the output would "
                         "overwrite the inflate code running at %#x"
                         % (kernel, limit, KERNEL_BASE, INFLATE_CODE))

    limit = (STACK_TOP - STACK_MARGIN) - GZIP_BASE
    if gz > limit:
        rc |= check_fail("vmlinux.bin.gz is %d bytes, over the %d-byte window "
                         "[%#x, %#x): the gzip input would collide with the "
                         "decompressor stack at %#x"
                         % (gz, limit, GZIP_BASE, STACK_TOP - STACK_MARGIN,
                            STACK_TOP))
    return rc


def cmd_patch_setup(argv):
    """Patch setup.bin's final `jmp dword 0x18:imm32` target.

    setup.asm's final jump targets the decompression stub's 64-bit body
    (decompress_entry64, baked from build/decompress.elf by the Makefile).
    Idempotent: a target already in place is a no-op."""
    if len(argv) not in (1, 2):
        sys.stderr.write("usage: %s patch-setup <setup.bin> [target]\n" % PROG)
        return 1

    setup_bin = argv[0]
    target = int(argv[1], 0) if len(argv) == 2 else DEFAULT_JMP_TARGET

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


def cmd_patch(argv):
    """Fill the bzImage setup header after concatenation.

    <payload_off> is the byte offset where the payload begins; it must equal
    the padded size of setup.bin and be a multiple of 512, >= 2048.
    <efi_handover_addr> is the absolute address of the handover entry (nm:
    efi_handover_entry); omitted for payloads without one."""
    if len(argv) not in (2, 3):
        sys.stderr.write("usage: %s patch <bzImage> <payload_off> "
                         "[efi_handover_addr]\n" % PROG)
        return 1

    path = argv[0]
    payload_off = int(argv[1], 0)
    handover_addr = int(argv[2], 0) if len(argv) == 3 else 0

    with open(path, "rb") as f:
        data = bytearray(f.read())

    # Sanity: the setup header magic must be present at 0x202.
    assert data[0x202:0x206] == b"HdrS", "bad header magic at 0x202"

    # The boot flag must be 0xAA55 at 0x1FE.
    assert data[0x1FE:0x200] == b"\x55\xaa", "bad boot flag at 0x1FE"

    total = len(data)

    # ---- validate payload_off -------------------------------------------
    assert payload_off % 512 == 0, \
        "payload_off (0x%x) must be a multiple of 512" % payload_off
    assert payload_off >= 4 * 512, \
        "setup must be at least 4 sectors (2 KiB), got %d bytes" % payload_off
    assert payload_off < total, \
        "payload_off (0x%x) must be less than file size (0x%x)" % (payload_off, total)

    # ---- setup_sects: sectors - 1 ---------------------------------------
    setup_sects = payload_off // 512          # actual setup sectors (>= 4)
    data[0x1F1] = (setup_sects - 1) & 0xFF

    # ---- syssize: payload size in 16-byte paragraphs --------------------
    payload = total - payload_off
    assert payload > 0, "empty payload"
    syssize = (payload + 15) // 16
    struct.pack_into("<I", data, 0x1F4, syssize)

    # ---- handover_offset (0x264): EFI handover entry ---------------------
    # Only meaningful in the UEFI path: GRUB's EFI loader (<= 2.12) jumps to
    # kernel_base + handover_offset + 0x200; 2.14+ ignores the field and
    # enters the 64-bit boot-protocol entry at +0x200 directly.
    if handover_addr:
        assert handover_addr >= 0x100000 + 0x200, \
            "efi_handover_addr 0x%x is below the 64-bit entry" % handover_addr
        handover = handover_addr - (0x100000 + 0x200)
        struct.pack_into("<I", data, 0x264, handover)

    # setup.bin (loaded at 0x90000) shares the same header bytes as the
    # bzImage prefix; keep its syssize in sync so the standalone copy stays
    # consistent with the final image.  The decompress stub does NOT read
    # this field: it uses the compressed size baked in by the Makefile.
    setup_bin_path = os.path.join(os.path.dirname(path), "setup.bin")
    try:
        with open(setup_bin_path, "r+b") as sf:
            sdata = bytearray(sf.read())
            struct.pack_into("<I", sdata, 0x1F4, syssize)
            if handover_addr:
                struct.pack_into("<I", sdata, 0x264, handover)
            sf.seek(0)
            sf.write(bytes(sdata))
    except OSError:
        pass

    # ---- code32_start (0x214): 32-bit protected-mode entry --------------
    # We leave this alone; setup.asm already sets it to 0x100000.

    # ---- init_size (0x260): memory the loader must keep for the kernel ---
    # setup.asm hardcodes 4 MiB, which is enough for the kernel alone and
    # could be too small: the payload is uncompressed, so the memory the
    # image occupies is the payload, and a loader that trusts this field
    # (GRUB does -- it sizes the window it reserves and may load the kernel
    # from it) would cut the image off mid-way.  Take the larger of setup.asm's
    # floor and the payload rounded up to 2 MiB, plus 2 MiB of headroom above
    # that for the .bss, the boot stack and whatever the kernel allocates
    # before the buddy is up.
    need = max(0x400000, ((payload + 0x1FFFFF) & ~0x1FFFFF) + 0x200000)
    struct.pack_into("<I", data, 0x260, need)

    with open(path, "wb") as f:
        f.write(bytes(data))
    return 0


COMMANDS = {
    "check": cmd_check,
    "patch-setup": cmd_patch_setup,
    "patch": cmd_patch,
}


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if not argv or argv[0] in ("-h", "--help"):
        usage()
        return 0 if argv else 1
    cmd = COMMANDS.get(argv[0])
    if cmd is None:
        sys.stderr.write("%s: unknown command %r\n" % (PROG, argv[0]))
        usage()
        return 1
    return cmd(argv[1:])


if __name__ == "__main__":
    sys.exit(main())
