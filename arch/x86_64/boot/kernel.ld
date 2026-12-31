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

/* eck-system-kernel link script.
 * One contiguous PROGBITS image so VMA/LMA stay perfectly in step:
 * every byte satisfies VMA = LMA + (KERNEL_VMA - KERNEL_LMA).
 * objcopy -O binary dumps by LMA => payload starts at physical 0x100000. */

ENTRY(_start64)

KERNEL_LMA = 0x100000;
KERNEL_VMA = 0xffffffff80100000;

/* Physical address of the 64-bit entry.  After inflating the kernel back to
 * 0x100000, the decompression stub must jump to _start64 -- 0x100000 itself
 * is _start32, 32-bit code that faults under the long-mode CS.  Baked into
 * build/kernel_entry.S via nm (see Makefile). */
kernel_entry_phys = ABSOLUTE(_start64 - (KERNEL_VMA - KERNEL_LMA));

SECTIONS
{
    . = KERNEL_VMA;

    .image : AT(KERNEL_LMA)
    {
        __kernel_start = .;
        __text_start = .;
        /* --gc-sections must never drop the boot entry: ENTRY(_start64)
         * roots this section, but KEEP makes that explicit -- _start32
         * lives here too and scripts/bzimage.py patch-setup needs BOTH
         * symbols to compute the setup.bin long-mode jump target. */
        KEEP(*entry64.o(.text.prologue))
        /* P2 KPTI: the entry stubs (.text.isr) and first-entry glue
         * (.text.glue) must live inside a page-aligned window that pti_init
         * maps into the user CR3 -- left here explicitly, BEFORE the .text.*
         * glob would swallow them. */
        . = ALIGN(4096);
        __pti_text_start = .;
        KEEP(*entry64.o(.text.isr))
        KEEP(*entry64.o(.text.glue))
        KEEP(*(.text.pti_probe))
        . = ALIGN(4096);
        __pti_text_end = .;
        *(.text .text.*)

        /* W^X (GAP 3.4): vmm.c needs to know where the executable part of
         * the image ends, so that it can take PG_W off these pages and put
         * PG_NX on everything after them.  The boundary is aligned to a
         * page so no page can ever straddle two segments -- a straddler
         * would have to pick one policy and break the other segment. */
        . = ALIGN(4096);
        __text_end = .;

        *(.rodata .rodata.*)
        . = ALIGN(4096);
        __rodata_end = .;

        /* From here on the image is data: writable, non-executable.  It
         * starts with .init_array (run once by start_kernel, never written
         * afterwards -- writable anyway, so a constructor table that ever
         * has to be patched up does not need a new policy). */

        __init_array_start = .;
        KEEP(*(.init_array*))
        KEEP(*(.fini_array*))
        __init_array_end = .;

        *(.data .data.*)

        /* Boot self-test cases (include/sys/ktest.h).  KEEP is mandatory:
         * nothing outside this section references the cases, so
         * --gc-sections would otherwise delete every test in the image and
         * the kernel would "pass" a suite it no longer contains. */
        . = ALIGN(32);
        __ktest_start = .;
        KEEP(*(.ktest))
        __ktest_end = .;

        /* KASLR relocation table (scripts/gen_relocs.py, kernel/main.c).
         * LAST in the image on purpose: the table is generated from a link
         * that carries an empty placeholder, so its size changes between
         * that link and the real one, and anything placed after it would
         * move -- which would make every offset in the table stale.  Being
         * last, only .bss moves, and no relocation site lives there. */
        . = ALIGN(8);
        __krelocs_start = .;
        KEEP(*(.krelocs))
        __krelocs_end = .;

        . = ALIGN(16);
    }

    /* AP trampoline (trampoline.bin -> objcopy'd .trampoline.o).  Written
     * out explicitly rather than left as an orphan: GNU ld and ld.lld place
     * orphans differently and lld rejects an orphan that lands on .bss's
     * load address ("section .trampoline load address range overlaps with
     * .bss").  This reproduces the original GNU ld placement byte for
     * byte: VMA = end of .image, LMA = LOADADDR(.image) + SIZEOF(.image),
     * so VMA = LMA + (KERNEL_VMA - KERNEL_LMA) still holds.  Nothing in
     * the script may glob it back into .image -- smp.c memcpy()s
     * [trampoline_start, trampoline_end) to physical 0x8000, so it is
     * plain read-only-at-runtime payload that travels in the bzImage. */
    .trampoline : AT(LOADADDR(.image) + SIZEOF(.image))
    {
        KEEP(*(.trampoline))
    }

    .bss : AT(LOADADDR(.trampoline) + SIZEOF(.trampoline))
    {
        __bss_start = .;
        *(COMMON)
        *(.bss .bss.*)
        . = ALIGN(16);
        . += 0x4000;                 /* boot stack */
        __boot_stack_top = .;
        __bss_end = .;
    }

    __kernel_end = .;

    /DISCARD/ : {
        *(.eh_frame .eh_frame.*)
        *(.note .note.*)
        *(.comment)
    }
}
