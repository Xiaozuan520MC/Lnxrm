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

"""Build-time generator for the KASLR relocation table.

The kernel is linked at a fixed virtual base (V0 = 0xffffffff80100000) and
loaded at a fixed physical address (0x100000).  KASLR copies the image to a
random 2 MiB-aligned physical base P and runs it at V0 + (P - 0x100000).
Because the boot page tables already map physical [0, 64 MiB) flat in the
high half, the slid virtual addresses are exactly the aliases of the new
frames; the only thing that has to change is every *absolute* address the
linker baked into the image (data pointers, movabs immediates, absolute
32-bit operands).

This script extracts exactly those sites from the linked ELF (the Makefile
passes --emit-relocs, so every site is still described by a RELA entry):

        -> for each RELA entry whose resolved target lies inside
           [__kernel_start, __bss_end]  (i.e. it names a location in the
           image that is going to move)
        -> write {u32 offset, u32 width} to krelocs.bin

Relocations are classified by their *resolved value*, not by symbol kind:
a linker-script symbol such as __kernel_start is a normal section-relative
symbol, while kernel_entry_phys is ABS and deliberately stays at the old
physical address.  Comparing the value against the image range keeps the
first (it moves) and drops the second (it does not) without special cases.

PC-relative relocations are skipped: both ends move by the same slide, so
the displacement is unchanged.  The one case where that is wrong -- a
PC-relative reference to a non-moving (ABS) symbol -- is reported as an
error instead of being silently mis-relocated.

Table format (little endian, consumed by kernel/main.c):
  +0x00 u32 magic = 0x4C53414B ("KASL")
  +0x04 u32 count
  +0x08 u32 reserved (0)
  +0x0C u32 reserved (0)
  +0x10 count * {u32 offset_from_image_start, u32 width_in_bytes}

The image is patched in place by adding the slide to the field: for width 8
the whole 64-bit word, for width 4 the 32-bit word (which only ever happens
for a target below 4 GiB -- never the kernel image itself).

The table rides inside the image it describes (.krelocs, placed last inside
.image by arch/x86_64/boot/kernel.ld), so it needs no fixed physical address
and survives every boot path that inflates the kernel.  That costs one extra
link: the table is generated from a link that carries an empty placeholder,
then linked in for real.  Because the table sits after every relocation site,
growing it cannot move one, so both links lay the image out identically;
`check` verifies that the final image reproduces the table byte for byte and
fails the build if it does not.

Usage:
  gen_relocs.py <vmlinux.elf> <krelocs.bin>
  gen_relocs.py check <vmlinux.elf> <krelocs.bin>
"""

import struct
import sys

PROG = sys.argv[0].rsplit("/", 1)[-1]

MAGIC = 0x4C53414B          # "KASL"

# ELF constants we care about
SHT_RELA = 4
SHF_ALLOC = 0x2
SHT_NOBITS = 8
SHN_ABS = 0xFFF1

R_X86_64_64 = 1
R_X86_64_PC32 = 2
R_X86_64_PLT32 = 4
R_X86_64_32 = 10
R_X86_64_32S = 11
R_X86_64_PC64 = 24

# type -> field width patched at run time
ABS_TYPES = {
    R_X86_64_64: 8,
    R_X86_64_32: 4,
    R_X86_64_32S: 4,
}
PCREL_TYPES = (R_X86_64_PC32, R_X86_64_PLT32, R_X86_64_PC64)


class Elf:
    """Minimal little-endian ELF64 reader: sections and the symbol table."""

    def __init__(self, path):
        with open(path, "rb") as f:
            self.data = f.read()
        d = self.data
        if d[:4] != b"\x7fELF" or d[4] != 2 or d[5] != 1:
            raise SystemExit("%s: not a little-endian ELF64 file" % path)
        (self.shoff,) = struct.unpack_from("<Q", d, 0x28)
        (self.shentsize,) = struct.unpack_from("<H", d, 0x3A)
        (self.shnum,) = struct.unpack_from("<H", d, 0x3C)
        (self.shstrndx,) = struct.unpack_from("<H", d, 0x3E)
        self.sections = [self._section(i) for i in range(self.shnum)]
        self.symtab = self._symbols()

    def _section(self, i):
        o = self.shoff + i * self.shentsize
        (name, typ, flags, addr, off, size, link, info, align,
         entsize) = struct.unpack_from("<IIQQQQIIQQ", self.data, o)
        return {
            "name": name, "type": typ, "flags": flags, "addr": addr,
            "off": off, "size": size, "link": link, "info": info,
            "entsize": entsize,
        }

    def _str(self, table_off, idx):
        end = self.data.index(b"\0", table_off + idx)
        return self.data[table_off + idx:end].decode("utf-8", "replace")

    def _symbols(self):
        syms = []
        for s in self.sections:
            if s["type"] != 2:  # SHT_SYMTAB
                continue
            strtab = self.sections[s["link"]]["off"]
            n = s["size"] // 24
            for i in range(n):
                o = s["off"] + i * 24
                (name, info, other, shndx, value,
                 size) = struct.unpack_from("<IBBHQQ", self.data, o)
                syms.append({
                    "name": self._str(strtab, name),
                    "shndx": shndx,
                    "value": value,
                    "size": size,
                })
        return syms

    def find_symbol(self, name):
        for s in self.symtab:
            if s["name"] == name:
                return s
        return None


def build_table(elf_path):
    """Return (table bytes, absolute site count, skipped PC-relative count)."""
    elf = Elf(elf_path)

    start = elf.find_symbol("__kernel_start")
    bss = elf.find_symbol("__bss_start")
    end = elf.find_symbol("__bss_end")
    if not start or not bss or not end:
        raise SystemExit("%s: __kernel_start/__bss_start/__bss_end not in the "
                         "symbol table" % elf_path)
    v0, vb, ve = start["value"], bss["value"], end["value"]
    if vb <= v0 or ve <= vb:
        raise SystemExit("%s: bad image layout (%#x..%#x..%#x)" %
                         (elf_path, v0, vb, ve))

    entries = []
    skipped_pcrel = 0
    bad = []

    for sec in elf.sections:
        if sec["type"] != SHT_RELA or not sec["info"]:
            continue
        # sh_info is the section the relocations apply to; only allocated
        # (loaded) sections can contain a site we have to patch, and a
        # NOBITS section has no bytes at all.
        target = elf.sections[sec["info"]]
        if not (target["flags"] & SHF_ALLOC) or target["type"] == SHT_NOBITS:
            continue

        for j in range(sec["size"] // 24):
            o = sec["off"] + j * 24
            r_off, r_info, r_addend = struct.unpack_from("<QQq", elf.data, o)
            r_type = r_info & 0xFFFFFFFF
            sym = elf.symtab[r_info >> 32]
            resolved = sym["value"] + r_addend

            if r_type in PCREL_TYPES:
                # Fine as long as the target moves with the image.  A
                # PC-relative reference to an ABS symbol outside it would
                # need adjusting and is not something this table can
                # express, so it must not be quietly ignored.
                if sym["shndx"] == SHN_ABS and not (v0 <= resolved <= ve):
                    bad.append("%s against %s (offset %#x)" %
                               (r_type, sym["name"] or "<section>", r_off))
                else:
                    skipped_pcrel += 1
                continue

            width = ABS_TYPES.get(r_type)
            if width is None:
                continue
            if not (v0 <= r_off and r_off + width <= vb):
                continue  # not part of the copied image
            # Inclusive upper bound: __bss_end/__kernel_end/__boot_stack_top
            # legitimately name the first byte *past* the image and move with
            # it, while a non-moving symbol (kernel_entry_phys) stays below v0.
            if not (v0 <= resolved <= ve):
                continue  # does not name a moving location
            entries.append((r_off - v0, width))

    if bad:
        sys.stderr.write("%s: %d PC-relative relocation(s) to non-moving "
                         "symbols:\n  %s\n" %
                         (PROG, len(bad), "\n  ".join(bad[:10])))
        raise SystemExit(1)

    entries.sort()
    blob = struct.pack("<IIII", MAGIC, len(entries), 0, 0)
    blob += b"".join(struct.pack("<II", off, w) for off, w in entries)
    return blob, len(entries), skipped_pcrel


def main(argv):
    mode = "emit"
    if len(argv) == 3 and argv[0] == "check":
        mode, argv = "check", argv[1:]
    if len(argv) != 2 or argv[0] == "check":
        sys.stderr.write("usage: %s <vmlinux.elf> <krelocs.bin>\n"
                         "       %s check <vmlinux.elf> <krelocs.bin>\n"
                         % (PROG, PROG))
        return 1
    elf_path, out_path = argv

    blob, count, skipped_pcrel = build_table(elf_path)

    if mode == "check":
        # The table is embedded in the image it describes, so the layout the
        # sites were computed from (the placeholder link) must be the layout
        # of this link byte for byte.  Anything else means the image shifted
        # and every offset in the table is stale.
        with open(out_path, "rb") as f:
            have = f.read()
        if have != blob:
            sys.stderr.write("%s: %s does not match %s (%d vs %d bytes) -- "
                             "the two links of the image did not produce the "
                             "same layout\n" %
                             (PROG, out_path, elf_path, len(have), len(blob)))
            return 1
        print("  %-8s %s matches (%d sites)" % ("RELOCS", out_path, count))
        return 0

    with open(out_path, "wb") as f:
        f.write(blob)

    print("  %-8s %d absolute sites (%d PC-relative skipped), %d bytes" %
          ("RELOCS", count, skipped_pcrel, len(blob)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
