; Copyright 2026 Xiaozuan520MC
;
; Licensed under the Apache License, Version 2.0 (the "License");
; you may not use this file except in compliance with the License.
; You may obtain a copy of the License at
;
;     http://www.apache.org/licenses/LICENSE-2.0
;
; Unless required by applicable law or agreed to in writing, software
; distributed under the License is distributed on an "AS IS" BASIS,
; WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
; See the License for the specific language governing permissions and
; limitations under the License.
; lnxrm -- gzip decompression stub entry
;
; Linked at physical 0x100000 by arch/x86_64/boot/decompress.ld, together with the
; inflate blob (kernel/lib/inflate.c, linked @0x200000, converted to a
; raw binary and embedded via incbin).
;
; Four entries:
;   decompress_entry     -- 32-bit, at 0x100000 (GRUB's code32_start on
;                           BIOS).  Stashes ESI at 0x6F00, builds temporary
;                           page tables, switches to long mode, then jumps
;                           to decompress_entry64.
;   efi64_entry          -- 64-bit, at 0x100200.  The Linux 64-bit boot
;                           protocol entry.  GRUB 2.14 on EFI enters here
;                           (code32_start + 0x200) with %rsi = boot_params
;                           and NO loader GDT of ours, so the data segments
;                           must be reloaded from a GDT this stub installs.
;   efi_handover_entry   -- 64-bit, at 0x100400.  EFI handover protocol
;                           (Linux 2.15), used by GRUB <= 2.12: %rdi = EFI
;                           image handle, %rsi = EFI system table,
;                           %rdx = boot_params.  The header field is stored
;                           as entry - (0x100000 + 0x200), because loaders
;                           re-add the 0x200 of the 64-bit entry (Linux
;                           build.c does the same: "Yes, this is really how
;                           we defined it").
;
;   decompress_entry64   -- 64-bit body entry for the BIOS path (setup.asm
;                           and the 32-bit stub above): reloads the data
;                           segments from the GDT the 32-bit entry loaded,
;                           sets the stack and falls into the body.
;
; bzImage payload layout (loaded at 0x100000 by setup.bin):
;   [0x100000,             _decompress_end)   this stub + embedded inflate
;                                              blob data
;   [_decompress_end,      _decompress_end+compressed_size)  gzip kernel
;
; Safe execution zones (output -> 0x100000 never reaches these):
;   0x200000: inflate code (copied here by this stub, then run from here)
;   0x300000: gzip data  (copied here, then inflated back to 0x100000)
;   0x400000: stack (grows down)
;   0x4D0000: EFI handoff block (see kernel/main.c), inside the 0x100000 +
;             init_size (4 MiB) region the loader reserves and above every
;             other user of this window.
;
; The body:
;   1. Copies its embedded inflate blob to 0x200000
;   2. Copies the gzip data to 0x300000
;   3. Jumps to inflate_main() at 0x200000, which inflates to 0x100000
;      and then jumps to the kernel's 64-bit entry (_start64's physical
;      address, baked into kernel_entry_addr).
;
; Symbols (defined by arch/x86_64/boot/decompress.ld / linker / Makefile):
;   _decompress_end      -- end of stub (= start of gzip data in payload)
;   compressed_size      -- size of gzip data in bytes (baked at build time)
;   inflate_main         -- entry of the inflate blob (0x200000)

%define EFI_HANDOFF 0x4D0000
%define EFI_MAGIC   0x21494645      ; bytes 'E','F','I','!' in memory
%define COM1        0x3F8           ; early debug UART

BITS 32

section .text
global decompress_entry
global decompress_entry64
global efi64_entry
global efi_handover_entry

extern _decompress_end
extern compressed_size
extern inflate_main_addr
extern kernel_entry_addr

; ---- 32-bit entry: GRUB `linux` jumps here (code32_start = 0x100000) ----
; Entered in 32-bit protected mode with ESI = boot_params and paging off.
decompress_entry:
    cli
    cld
    mov [0x6F00], esi            ; boot_params handoff (same as _start32)

    ; Temporary GDT at 0x63000.  It must live OUTSIDE the decompression
    ; output range: _start64 reloads DS after inflate, and a GDT inside the
    ; stub would have been overwritten by the kernel image by then.
    mov dword [0x63000], 0
    mov dword [0x63004], 0
    mov dword [0x63008], 0x0000FFFF
    mov dword [0x6300c], 0x00CF9A00    ; 0x08 32-bit code
    mov dword [0x63010], 0x0000FFFF
    mov dword [0x63014], 0x00CF9200    ; 0x10 data
    mov dword [0x63018], 0
    mov dword [0x6301c], 0x00209A00    ; 0x18 64-bit code
    mov word  [0x63020], 0x1F
    mov dword [0x63022], 0x63000
    lgdt [0x63020]

    ; PML4[0] -> PDPT[0] -> PD[0..2]: identity map 0..6 MiB, 2 MiB pages.
    mov dword [0x60000], 0x61003
    mov dword [0x60004], 0
    mov dword [0x61000], 0x62003
    mov dword [0x61004], 0
    mov dword [0x62000], 0x00000083
    mov dword [0x62004], 0
    mov dword [0x62008], 0x00200083
    mov dword [0x6200c], 0
    mov dword [0x62010], 0x00400083
    mov dword [0x62014], 0

    mov eax, cr4
    or  eax, 0x20                ; CR4.PAE
    mov cr4, eax

    mov eax, 0x60000
    mov cr3, eax

    mov ecx, 0xC0000080
    rdmsr
    or  eax, 0x900               ; EFER.LME | EFER.NXE
    wrmsr

    mov eax, cr0
    or  eax, 0x80010000          ; CR0.PG | CR0.WP
    and eax, ~0x60000000         ; clear CD|NW
    mov cr0, eax

    jmp 0x18:decompress_entry64  ; GDT[3] = 64-bit code

; --------------------------------------------------------------------------
; 0x100200: 64-bit boot protocol entry (Linux boot.rst, "64-bit boot").
; GRUB's EFI loader (2.14+) has already called ExitBootServices and jumps
; here with %rsi = boot_params.  It does NOT install a GDT we know, so the
; prologue below must not reload any segment; efi_common installs our GDT
; first.
; --------------------------------------------------------------------------
times 0x200-($-$$) db 0x90

BITS 64
efi64_entry:
    mov rdx, rsi                 ; boot_params (64-bit boot protocol)
    xor esi, esi                 ; no EFI system table in a register
    xor edi, edi                 ; no image handle
    jmp efi_common

; --------------------------------------------------------------------------
; 0x100400: EFI handover entry (GRUB <= 2.12).  Same state as the 64-bit
; protocol plus the EFI system table, which the kernel needs to find ACPI
; tables (GRUB does not fill boot_params.acpi_rsdp_addr).
; --------------------------------------------------------------------------
times 0x400-($-$$) db 0x90

efi_handover_entry:
    jmp efi_common               ; rdi/rsi/rdx already in handover form

efi_common:
    cli
    cld

    ; Publish the 64-bit handoff for start_kernel().  Under EFI the loader
    ; may park boot_params above 4 GiB (handover) or anywhere below 1 GiB
    ; (64-bit protocol), so a 32-bit sentinel at 0x6F00 cannot carry it.
    ; EFI_MAGIC is written last: a stale block from a previous boot never
    ; passes the check.
    mov qword [EFI_HANDOFF + 0x00], rdx   ; struct boot_params *
    mov qword [EFI_HANDOFF + 0x08], rsi   ; EFI_SYSTEM_TABLE *
    mov qword [EFI_HANDOFF + 0x18], rdi   ; EFI image handle (unused)
    mov rax, EFI_MAGIC
    mov qword [EFI_HANDOFF + 0x10], rax

    ; serial debug marker: 'E' (EFI entry reached)
    mov dx, COM1 + 5
.waitE:
    in   al, dx
    test al, 0x20
    jz   .waitE
    mov dx, COM1
    mov al, 'E'
    out  dx, al

    ; Install our own GDT.  The firmware/GRUB GDT may not define selector
    ; 0x10 the way _start64 expects, and we cannot rely on its lifetime.
    ; The 64-bit GDTR operand is 10 bytes, so the base's high dword at
    ; 0x63026 must be zeroed as well.
    mov qword [0x63000], 0
    mov rax, 0x00CF9A000000FFFF
    mov [0x63008], rax                       ; 0x08 32-bit code
    mov rax, 0x00CF92000000FFFF
    mov [0x63010], rax                       ; 0x10 data
    mov rax, 0x00209A0000000000
    mov [0x63018], rax                       ; 0x18 64-bit code
    mov word  [0x63020], 0x1F
    mov dword [0x63022], 0x63000
    mov dword [0x63026], 0
    lgdt [0x63020]

    ; Identity map 0..6 MiB with 2 MiB pages, exactly like the 32-bit entry.
    ; The loader's page tables are already identity-mapped on OVMF, but
    ; switching to ours keeps the decompression window independent of the
    ; firmware's mappings (and of what ExitBootServices left behind).
    mov dword [0x60000], 0x61003
    mov dword [0x60004], 0
    mov dword [0x61000], 0x62003
    mov dword [0x61004], 0
    mov dword [0x62000], 0x00000083
    mov dword [0x62004], 0
    mov dword [0x62008], 0x00200083
    mov dword [0x6200c], 0
    mov dword [0x62010], 0x00400083
    mov dword [0x62014], 0

    mov rax, cr0
    mov rdx, 0x80010000          ; CR0.PG | CR0.WP
    or  rax, rdx                 ; (register: imm32 would sign-extend and set
                                 ;  bits 32..63 of this 64-bit CR0 image)
    mov rdx, 0xFFFFFFFF9FFFFFFF
    and rax, rdx                 ; clear CD|NW
    mov cr0, rax

    mov rax, 0x60000
    mov cr3, rax

    ; reload the data segments from OUR GDT before anything dereferences a
    ; flat selector (the kernel's _start64 loads 0x10 again)
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax

    mov rsp, 0x400000
    sub rsp, 8
    jmp decompress_body

; ---- 64-bit entry for the BIOS path (setup.asm / 32-bit stub) ----------
; Entered with the GDT from decompress_entry already loaded.
decompress_entry64:
    ; A BIOS boot must not inherit a stale EFI handoff block from a previous
    ; (warm) boot: start_kernel checks its magic before anything writes it.
    mov dword [EFI_HANDOFF + 0x10], 0

    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    cli
    cld

    ; Temporary stack at 4 MiB.  The SysV AMD64 ABI requires rsp % 16 == 8
    ; at function entry (call has just pushed the return address), so leave
    ; the stack 8 bytes below a 16-byte boundary before jmp'ing into C.
    mov rsp, 0x400000
    sub rsp, 8

decompress_body:
    ; serial debug marker: 'D'
    mov dx, COM1 + 5             ; LSR
.waitD:
    in   al, dx
    test al, 0x20                ; THRE ready?
    jz   .waitD
    mov dx, COM1                 ; THR
    mov al, 'D'
    out  dx, al

    ; ---- 1. Copy inflate blob to 0x200000 -----------------------------
    mov rsi, [inflate_bin_data]   ; source: address of embedded inflate blob
    mov rdx, [inflate_bin_size]   ; rdx = inflate blob size
    mov rdi, 0x200000           ; destination
    mov rcx, rdx
    shr rcx, 3
    rep movsq
    mov rcx, rdx
    and rcx, 7
    rep movsb

    ; serial debug marker: '1'
    mov dx, COM1 + 5
.wait1:
    in   al, dx
    test al, 0x20
    jz   .wait1
    mov dx, COM1
    mov al, '1'
    out  dx, al

    ; ---- 2. Copy gzip data to 0x300000 --------------------------------
    ; rsi = gzip data source = _decompress_end (start of gzip data)
    mov rsi, _decompress_end

    ; rdx = compressed size (baked at build time)
    mov rdx, [compressed_size]

    mov rdi, 0x300000           ; destination
    mov rcx, rdx
    shr rcx, 3
    rep movsq
    mov rcx, rdx
    and rcx, 7
    rep movsb

    ; serial debug marker: '2'
    mov dx, COM1 + 5
.wait2:
    in   al, dx
    test al, 0x20
    jz   .wait2
    mov dx, COM1
    mov al, '2'
    out  dx, al

    ; ---- 3. Jump to inflate_main at 0x200000 -------------------------
    ; System V AMD64 ABI:
    ;   rdi = 0x300000  (compressed gzip data)
    ;   rsi = 0x100000  (output destination)
    ;   rdx = compressed size
    ;   rcx = kernel 64-bit entry (_start64's physical address, NOT 0x100000:
    ;         that is _start32, 32-bit code that faults under a 64-bit CS)
    mov rdi, 0x300000
    mov rsi, 0x100000

    ; serial debug marker: 'I'
    mov dx, COM1 + 5
.waitI:
    in   al, dx
    test al, 0x20
    jz   .waitI
    mov dx, COM1
    mov al, 'I'
    out  dx, al

    ; Load the size LAST: the serial debug above writes dx (low 16 bits of
    ; rdx) for the COM1 port, which would otherwise corrupt src_len.
    mov rdx, [compressed_size]
    mov rcx, [kernel_entry_addr]

    mov rax, [inflate_main_addr]
    jmp rax

section .rodata
align 8
; Embedded inflate binary (built by arch/x86_64/boot/inflate.ld, linked at 0x200000).
incbin_bin:
    incbin "build/inflate.bin"
incbin_bin_end:

inflate_bin_data:
    dq incbin_bin
inflate_bin_size:
    dq incbin_bin_end - incbin_bin
