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

/*
 * Linker script for the gzip decompression stub.
 *
 * Linked at physical 0x100000.  Entered from arch/x86_64/boot/setup.asm after the
 * long-mode switch.  Contains both the stub entry (decompress_head.S)
 * and the inflate implementation (kernel/lib/inflate.c).  After
 * inflating the kernel back to 0x100000, control jumps there and
 * _start32/_start64/start_kernel() run exactly as in the uncompressed
 * build.
 *
 * bzImage payload layout (loaded at 0x100000 by setup.asm):
 *   [0x100000,             0x100000+decompress_size)   decompress stub
 *   [0x100000+decompress_size, ... )                   gzip-compressed kernel
 */

ENTRY(decompress_entry)

DECOMPRESS_BASE = 0x100000;

SECTIONS
{
    . = DECOMPRESS_BASE;

    .text : {
        *(.text .text.*)
    }

    .rodata : {
        *(.rodata .rodata.*)
    }

    .data : {
        *(.data .data.*)
    }

    /* _decompress_end must be 512-byte aligned to match the padding the
     * Makefile applies to decompress.bin, so the gzip data the stub reads
     * at _decompress_end is exactly the vmlinux.bin.gz that cat appended
     * to bzImage right after decompress.bin. */
    _decompress_end = ALIGN(512);
    decompress_size = _decompress_end - DECOMPRESS_BASE;

    .bss : {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
    }

    _inflate_end = .;
}
