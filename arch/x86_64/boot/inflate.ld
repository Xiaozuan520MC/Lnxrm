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

/* Linker script for the inflate implementation (kernel/lib/inflate.c).
 * Linked at physical 0x200000 so the decompression stub can copy this
 * blob here and run it from a location that the in-place decompression
 * (output -> 0x100000) never clobbers.
 */

ENTRY(inflate_main)

INFLATE_BASE = 0x200000;

SECTIONS
{
    . = INFLATE_BASE;

    .text : {
        *(.text .text.*)
    }

    .rodata : {
        *(.rodata .rodata.*)
    }

    .data : {
        *(.data .data.*)
    }

    .bss : {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
    }

    _inflate_end = .;
}
