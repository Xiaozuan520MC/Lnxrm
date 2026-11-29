; SPDX-License-Identifier: Apache-2.0
; lnxrm -- gzip decompression stub entry
;
; Linked at physical 0x100000 by arch/decompress.ld, together with the
; inflate blob (kernel/lib/inflate.c, linked @0x200000, converted to a
; raw binary and embedded via incbin).
;
; Two entries:
;   decompress_entry     -- 32-bit, at 0x100000 (GRUB's code32_start).
;                           Stashes ESI at 0x6F00, builds temporary page
;                           tables, switches to long mode, then jumps into
;                           the 64-bit body.
;   decompress_entry64   -- 64-bit, used by arch/setup.asm, which has
;                           already switched to long mode and built the
;                           same tables (0x100000..0x400000 addressable).
;
; bzImage payload layout (loaded at 0x100000 by setup.bin):
;   [0x100000,             _decompress_end)   this stub + embedded inflate
;                                              blob data
;   [_decompress_end,      _decompress_end+compressed_size)  gzip kernel
;
; Safe execution zones (output -> 0x100000 never reaches these):
;   0x200000: inflate code (copied here by this stub, then run from here)
;   0x300000: gzip data  (copied here, then inflated back to 0x100000)
;
; The stub:
;   1. Copies its embedded inflate blob to 0x200000
;   2. Copies the gzip data to 0x300000
;   3. Jumps to inflate_main() at 0x200000, which inflates to 0x100000
;      and then jumps to the kernel's 64-bit entry (_start64's physical
;      address, baked into kernel_entry_addr).
;
; Symbols (defined by arch/decompress.ld / linker / Makefile):
;   _decompress_end      -- end of stub (= start of gzip data in payload)
;   compressed_size      -- size of gzip data in bytes (baked at build time)
;   inflate_main         -- entry of the inflate blob (0x200000)

BITS 32

section .text
global decompress_entry
global decompress_entry64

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

section .rodata
align 8
; Embedded inflate binary (built by arch/inflate.ld, linked at 0x200000).
incbin_bin:
    incbin "build/inflate.bin"
incbin_bin_end:

inflate_bin_data:
    dq incbin_bin
inflate_bin_size:
    dq incbin_bin_end - incbin_bin

; ---- minimal COM1 (0x3F8) putchar for early debug ----------------------
COM1 equ 0x3F8

BITS 64
section .text
decompress_entry64:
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
