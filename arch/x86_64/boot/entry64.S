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

; lnxrm -- 64-bit kernel entry, interrupt stubs, context switch
; Assembled with nasm -f elf64. Linked at VMA 0xffffffff80100000 (LMA 0x100000).

%define PML4_M    0x50000            ; master PML4 (permanent)
%define PDPT_M    0x51000            ; identity subtree PDPT
%define PD_M      0x52000            ; identity 1 GiB, 2 MiB pages
%define PD_M2     0x57000            ; identity 1..2 GiB, 2 MiB pages
%define PDPT_HI   0x53000            ; high-half subtree PDPT (PML4[511])
%define PD_HI     0x54000            ; kernel/heap/dev/vga, 2 MiB pages
%define PD_HI2    0x58000            ; high-half alias of 1..2 GiB
%define PT_VGA    0x55000            ; text framebuffer window
%define PT_DEV    0x56000            ; device MMIO window

BITS 64

section .text.prologue
global _start64
global _start32
extern start_kernel
extern __bss_start
extern __bss_end
extern __boot_stack_top

global pd_hi                          ; C fills heap entries pre-switch
global pt_dev                         ; C fills AHCI ABAR mapping

; ==========================================================================
; 32-bit protected-mode entry for GRUB's `linux` command.
;
; GRUB jumps here with:
;   CS = 32-bit flat code, DS/ES/SS = flat data
;   CR0.PE = 1, CR0.PG = 0, CR4.PAE = 0, EFER.LME = 0
;   ESI    = physical address of boot_params (zero page)
;   ESP    = some GRUB-provided stack
;
; We:
;   1. stash ESI (boot_params) at physical 0x6F00
;   2. build temporary page tables at 0x60000 (same layout as setup.asm)
;   3. enable PAE + long mode
;   4. jump to _start64's physical alias (NOT 0x100000 -- _start64 is
;      linked after _start32 in the same section)
;
; NOTE: this code runs at physical 0x100000 but is linked at the high VMA.
;       All absolute symbol references must be computed at runtime.
; ==========================================================================

BITS 32

_start32:
    cli
    cld

    ; --- stash boot_params (ESI) at physical 0x6F00 ----------------------
    mov  [0x6F00], esi

    ; --- load our temporary GDT ------------------------------------------
    ; We're linked at high VMA (0xffffffff80100000) but running at
    ; physical 0x100000.  Compute the runtime address of gdt32_desc.
    call .get_base
.get_base:
    pop  ebx
    ; ebx = runtime address of .get_base
    ; (.get_base - _start32) is a link-time offset; since the whole
    ; payload is copied verbatim, it equals the runtime offset too.
    sub  ebx, (.get_base - _start32)     ; ebx = runtime addr of _start32
    lea  eax, [ebx + (gdt32_desc - _start32)]
    lgdt [eax]

    ; --- CR4.PAE ---------------------------------------------------------
    mov  eax, cr4
    or   eax, 0x20
    mov  cr4, eax

    ; --- temporary page tables at 0x60000 --------------------------------
    ; pml4[0]   -> pdpt 0x61000
    ; pml4[511] -> pdpt 0x61000
    ; pdpt[0]   -> pd   0x62000 (identity low 1 GiB)
    ; pdpt[510] -> pd   0x63000 (high half, kernel window)
    mov  DWORD [0x60000 + 0*8],   0x61003
    mov  DWORD [0x60000 + 511*8], 0x61003
    mov  DWORD [0x61000 + 0*8],   0x62003
    mov  DWORD [0x61000 + 510*8], 0x63003

    ; identity map low 1 GiB (2 MiB pages)
    mov  edi, 0x62000
    mov  eax, 0x83
    mov  ecx, 512
.id32:
    mov  [edi], eax
    mov  DWORD [edi+4], 0
    add  eax, 0x200000
    add  edi, 8
    loop .id32

    ; high half: kernel first 32 x 2 MiB
    mov  edi, 0x63000
    mov  eax, 0x83
    mov  ecx, 32
.hi32:
    mov  [edi], eax
    mov  DWORD [edi+4], 0
    add  eax, 0x200000
    add  edi, 8
    loop .hi32
    ; zero remaining
    mov  ecx, 480
.z32:
    mov  DWORD [edi], 0
    mov  DWORD [edi+4], 0
    add  edi, 8
    loop .z32

    ; VGA text window: PD_HI[96] -> PT 0x64000 -> phys 0xB8000
    mov  DWORD [0x63000 + 96*8], 0x64003
    mov  DWORD [0x64000], 0xB8003

    ; --- CR3 -------------------------------------------------------------
    mov  eax, 0x60000
    mov  cr3, eax

    ; --- EFER.LME + NXE --------------------------------------------------
    ; NXE (bit 11) makes bit 63 of a PTE mean "no execute"; user pages
    ; are mapped with it, so it must be on before any of them exists.
    mov  ecx, 0xC0000080
    rdmsr
    or   eax, 0x900
    wrmsr

    ; --- CR0.PG + CR0.WP --------------------------------------------------
    ; WP (bit 16) makes every ring-0 store honor the page R/W bit: a kernel
    ; write to a read-only page (#PF) can no longer corrupt it.  Every page
    ; mapped so far is P|W, so switching it on here cannot fault.  CD|NW
    ; must go: the BIOS hands over with caching disabled, and the kernel
    ; would otherwise run its whole life with every access uncached.
    mov  eax, cr0
    or   eax, 0x80010000
    and  eax, ~0x60000000
    mov  cr0, eax

    ; --- jump to _start64's physical alias -------------------------------
    ; GDT[3] = 64-bit code (selector 0x18).
    ;
    ; _start64 is linked AFTER _start32 in the same section, so its
    ; physical address is 0x100000 + (_start64 - _start32).  Do NOT jump
    ; to 0x100000 -- that is _start32 itself, and executing 32-bit code
    ; under a 64-bit CS triggers #UD.
    jmp  0x18:(_start64 - _start32 + 0x100000)

; --- temporary GDT for the 32-bit stub -----------------------------------
align 8
gdt32:
    dq 0
    dq 0x00CF9A000000FFFF      ; 0x08 32-bit code
    dq 0x00CF92000000FFFF      ; 0x10 data
    dq 0x00209A0000000000      ; 0x18 64-bit code
gdt32_desc:
    dw gdt32_desc - gdt32 - 1
    dd gdt32 - _start32 + 0x100000

; ==========================================================================
; 64-bit entry (both QEMU -kernel and GRUB land here eventually).
;
; Entered from:
;   - setup.asm (QEMU -kernel) after it built page tables and switched
;     to long mode.  EBX = boot_params from setup.asm (may be 0).
;   - _start32 (GRUB) after it built page tables and switched to long
;     mode.  0x6F00 holds the GRUB boot_params pointer.
; ==========================================================================

BITS 64
_start64:
    mov al, 'K'                     ; debugcon marker
    out 0xE9, al
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax

    ; ---- master page tables ----------------------------------------------
    xor ecx, ecx
.clr_pml4:
    mov DWORD [PML4_M + rcx*8], 0
    mov DWORD [PML4_M + rcx*8 + 4], 0
    inc ecx
    cmp ecx, 512
    jb .clr_pml4

    mov QWORD [PML4_M + 0*8],   PDPT_M | 0x003
    mov QWORD [PML4_M + 511*8], PDPT_HI | 0x003

    xor ecx, ecx
.clr_pdptm:
    mov DWORD [PDPT_M + rcx*8], 0
    mov DWORD [PDPT_M + rcx*8 + 4], 0
    inc ecx
    cmp ecx, 512
    jb .clr_pdptm
    mov DWORD [PDPT_M + 0*8], PD_M | 0x003
    mov DWORD [PDPT_M + 1*8], PD_M2 | 0x003  ; identity 1..2 GiB

    xor ecx, ecx
.clr_pdpthi:
    mov DWORD [PDPT_HI + rcx*8], 0
    mov DWORD [PDPT_HI + rcx*8 + 4], 0
    inc ecx
    cmp ecx, 512
    jb .clr_pdpthi
    mov DWORD [PDPT_HI + 510*8], PD_HI | 0x003
    mov DWORD [PDPT_HI + 511*8], PD_HI2 | 0x003 ; alias of 1..2 GiB

    mov al, 'b'
    out 0xE9, al
    ; identity map low 1 GiB (2 MiB pages).  P1: PG_G -- these translations
    ; never change for the life of the machine, so they survive every CR3
    ; switch (PCID makes that the whole point of a switch).
    mov rdi, PD_M
    mov eax, 0x183
.idloop:
    mov [edi], eax
    mov DWORD [edi+4], 0
    add eax, 0x200000
    add edi, 8
    cmp eax, 0x183 + 512*0x200000
    jb .idloop

    ; identity map 1..2 GiB (PD_M2), continuing straight past PD_M's top
    mov rdi, PD_M2
    mov eax, 0x183 + 512*0x200000      ; phys 1 GiB
.idloop2:
    mov [edi], eax
    mov DWORD [edi+4], 0
    add eax, 0x200000
    add edi, 8
    cmp eax, 0x183 + 1024*0x200000     ; phys 2 GiB
    jb .idloop2

    ; high half: kernel image window 0..32 x 2 MiB
    mov rdi, PD_HI
    mov eax, 0x183
.hiloop:
    mov [edi], eax
    mov DWORD [edi+4], 0
    add eax, 0x200000
    add edi, 8
    cmp eax, 0x183 + 32*0x200000
    jb .hiloop
.zhi:                                   ; zero entries 32..511
    mov DWORD [edi], 0
    mov DWORD [edi+4], 0
    add edi, 8
    cmp edi, PD_HI + 512*8
    jb .zhi

    ; high-half alias of physical 1..2 GiB -> PDPT_HI[511] -> PD_HI2.
    ; Unlike PD_HI there is no kernel image / VGA / device carve-out here,
    ; so every one of the 512 slots is a plain 2 MiB alias of its frame.
    mov rdi, PD_HI2
    mov eax, 0x083 + 512*0x200000      ; phys 1 GiB
.hiloop2:
    mov [edi], eax
    mov DWORD [edi+4], 0
    add eax, 0x200000
    add edi, 8
    cmp eax, 0x083 + 1024*0x200000     ; phys 2 GiB
    jb .hiloop2

    mov al, 'c'
    out 0xE9, al
    ; VGA window 0xffffffffb8000000 -> PD_HI[96] -> PT_VGA[0] = 0xB8000
    mov DWORD [PD_HI + 96*8], PT_VGA | 0x003
    mov rdi, PT_VGA
    xor ecx, ecx
.zvga:
    mov DWORD [rdi + rcx*8], 0
    mov DWORD [rdi + rcx*8 + 4], 0
    inc ecx
    cmp ecx, 512
    jb .zvga
    mov DWORD [PT_VGA], 0xB8003

    ; device MMIO window -> PD_HI[128] -> PT_DEV (C fills in the PTE)
    mov DWORD [PD_HI + 128*8], PT_DEV | 0x003
    mov rdi, PT_DEV
    xor ecx, ecx
.zdev:
    mov DWORD [rdi + rcx*8], 0
    mov DWORD [rdi + rcx*8 + 4], 0
    inc ecx
    cmp ecx, 512
    jb .zdev

.activate:
    mov al, 'd'
    out 0xE9, al
    mov rax, cr4
    or rax, 0x20                        ; PAE only
    mov cr4, rax
    mov al, 'f'
    out 0xE9, al
    mov rax, PML4_M
    mov cr3, rax                   ; switch to master tables
    mov al, 'e'
    out 0xE9, al
    ; ---- clear .bss ----
    movabs rdi, __bss_start
    movabs rcx, __bss_end
    sub rcx, rdi
    shr rcx, 3
    xor eax, eax
    rep stosq

    ; ---- boot stack, jump into C at the HIGH address ----
    mov al, 'M'
    out 0xE9, al
    movabs rsp, __boot_stack_top
    xor ebp, ebp

    ; ---- boot_params: the GRUB path stashed it at 0x6F00 (see _start32);
    ;      main.c reads that sentinel itself, so no argument is passed.
    movabs rax, start_kernel
    call rax
.stop:
    cli
    hlt
    jmp .stop

; --------------------------------------------------------------------------
section .text

; void gdt_reload(const struct gdtr*);
; Reloads CS via a far return, other data segs + flags by hand.
global gdt_reload
gdt_reload:
    push rbx
    mov rbx, rdi
    lgdt [rbx]
    push QWORD 0x08                     ; KCODE
    lea rax, [rel .reload]
    push rax
    retfq
.reload:
    mov ax, 0x10                        ; KDATA
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    pop rbx
    ret

global tss_load
tss_load:                               ; rdi = TSS selector
    mov ax, di
    ltr ax
    ret

; --------------------------------------------------------------------------
; Interrupt stubs. struct intr_frame (ascending addresses):
;   r15..r8, rbp,rdi,rsi,rdx,rcx,rax, intno, err, rip, cs, rflags, ussp, usss
extern isr_common
extern syscall_entry

%macro PUSHALL 0
    push rbx                       ; saved first (highest address)
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
%endmacro

%macro POPALL 0
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    pop rbx
%endmacro

; --------------------------------------------------------------------------
; swapgs discipline.  One rule, applied at every door in this file.
;
; IA32_GS_BASE and IA32_KERNEL_GS_BASE name the kernel's per-CPU block and
; the user's GS between them, and SWAPGS exchanges the pair.  So the CPU
; arrives at an entry point in one of exactly two states:
;
;   from ring 3  -- IA32_GS_BASE still holds the USER's value; the kernel
;                   needs its own, so SWAPGS once.
;   from ring 0  -- IA32_GS_BASE already is the kernel's (ring 3 never ran,
;                   or an earlier door swapped already); SWAPGS once would
;                   hand the kernel the user's base, so do nothing.
;
; The discriminator is the frame's saved CS, which is a faithful record of
; the CPL the CPU was at: IS_PRIVILEGED(cs) is true exactly when GS still
; holds the user's value.  struct intr_frame lays cs out at offset 144 and
; every stub in this file builds that frame identically after PUSHALL --
; r15..rbx are 15 pushes (120 bytes), then intno at +120, err at +128, rip
; at +136, cs at +144 -- so one offset serves all of them, including
; entry_SYSCALL_64's synthesised frame and glue_first's.  Pushed as QWORD,
; so the low dword is the selector; the CPL bits live there.
;
; Both macros must therefore run BEFORE POPALL moves rsp off the frame.
; The leaving one additionally disables interrupts first: between the swap
; and iretq/sysret the user's GS is live while ring-0 code still runs, and
; an interrupt taken there would take its own "came from ring 0" branch and
; run the kernel against the user's base.  Nothing is lost by the cli --
; iretq reloads RFLAGS from the frame and SYSRET from r11, so the user's
; own IF comes back either way.
%define OFF_FRM_CS 144

; struct cpu_info offsets the entry stubs bake in (asserted in
; smp_percpu.c): entry_stack_top@0, entry_scratch@8, then the P2 KPTI slots.
%define CPU_OFF_ENTRY_STACK_TOP 0
%define CPU_OFF_ENTRY_SCRATCH   8
%define CPU_OFF_PTI_KCR3        16  ; kernel CR3 on ring3 entry, 0 = PTI off
%define CPU_OFF_PTI_UCR3        24  ; user CR3 before iretq/sysret, 0 = off
%define CPU_OFF_CUR_KSTACK_TOP  32  ; current task's kernel stack top

%macro SWAPGS_IN 0
    test DWORD [rsp + OFF_FRM_CS], 3
    jz   %%ring0
    swapgs
%%ring0:
%endmacro

; P2: SWAPGS_OUT is gone -- its job (swapgs + cli + iretq, ring3-only) was
; folded into the PTI-aware IRET_EXIT below, which every ISR uses now.

; --------------------------------------------------------------------------
; P2 KPTI door macros.  The user CR3 maps ONLY the user subtree plus a
; trampoline window (IDT, GDT/TSS, per-cpu data, DF stack, trampoline
; stacks, these stubs), so every ring3->ring0 door must load the kernel
; CR3 before touching anything else, and every exit must load the user CR3
; before iretq/sysret hands control back.
;
; PTI_ENTRY: runs after PUSHALL + SWAPGS_IN, before the first kernel call.
; The frame (22 qwords, intr_frame) is at rsp -- on the trampoline stack
; when PTI is on (TSS.rsp0 pins there), on the task kstack otherwise.
;   rax/rdi/rsi/rcx are user values already saved in the frame: clobberable.
%macro PTI_ENTRY 0
    test DWORD [rsp + OFF_FRM_CS], 3
    jz   %%run                        ; ring 0: CR3 is a kernel one already
    mov  rax, [gs:CPU_OFF_PTI_KCR3]
    test rax, rax
    jz   %%run                        ; PTI off for this task
    mov  cr3, rax                     ; kernel CR3 (NOFLUSH bit when PCID on)
    mov  rdi, [gs:CPU_OFF_CUR_KSTACK_TOP]
    sub  rdi, 176
    lea  rsi, [rsp]
    mov  rcx, 22
    cld
    rep movsq                         ; frame -> task kstack
    sub  rdi, 176                     ; rep movsq advanced rdi: back to frame base
    mov  rsp, rdi
%%run:
%endmacro

; IRET_EXIT: runs at frame-top (rsp = frame base) with kernel GS live and
; the frame on the task kstack.  Replaces SWAPGS_OUT..iretq on every ISR.
; NMI/#DF can still land inside the user-CR3 windows below: neither is
; raised by any normal path in this kernel (accepted risk, see design).
%macro IRET_EXIT 0
    test DWORD [rsp + OFF_FRM_CS], 3
    jz   %%ring0
    cli
    mov  rax, [gs:CPU_OFF_PTI_UCR3]
    test rax, rax
    jz   %%legacy_r3
    mov  rdi, [gs:CPU_OFF_ENTRY_STACK_TOP]
    sub  rdi, 40
    lea  rsi, [rsp + 136]
    mov  rcx, 5
    cld
    rep movsq                         ; rip/cs/rflags/ussp/usss -> trampoline
    POPALL                            ; user GPRs off the task stack
    add  rsp, 16
    mov  rsp, [gs:CPU_OFF_ENTRY_STACK_TOP]
    sub  rsp, 40                      ; trampoline frame rip slot
    push rax                          ; park user rax across the cr3 load
    mov  rax, [gs:CPU_OFF_PTI_UCR3]
    mov  cr3, rax                     ; user CR3 (stub text + stack mapped)
    pop  rax
    swapgs
    iretq
%%legacy_r3:                          ; PTI off: the original path
    POPALL
    add  rsp, 16
    cli
    swapgs
    iretq
%%ring0:
    POPALL
    add  rsp, 16
    iretq
%endmacro

section .text.isr
%macro ISR_NOERR 1
isr%1:
    push QWORD 0                        ; synthetic err slot
    push QWORD %1                       ; vector
    PUSHALL
    SWAPGS_IN                           ; ring 3 -> kernel GS
    PTI_ENTRY                           ; kernel CR3 + frame -> task kstack
    mov rdi, rsp
    cld
    call isr_common
    IRET_EXIT                           ; user CR3 + swapgs + iretq
%endmacro

%macro ISR_ERR 1
isr%1:
    push QWORD %1                       ; CPU pushed err already
    PUSHALL
    SWAPGS_IN                           ; ring 3 -> kernel GS
    PTI_ENTRY                           ; kernel CR3 + frame -> task kstack
    mov rdi, rsp
    cld
    call isr_common
    IRET_EXIT                           ; user CR3 + swapgs + iretq
%endmacro

%assign v 0
%rep 8                                  ; 0..7 no error code
ISR_NOERR v
%assign v v+1
%endrep
ISR_ERR 8
ISR_NOERR 9
%assign v 10
%rep 5                                  ; 10..14 error code
ISR_ERR v
%assign v v+1
%endrep
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR 17
%assign v 18
%rep 14                                 ; 18..31 no error code
ISR_NOERR v
%assign v v+1
%endrep
%assign v 32
%rep 16                                 ; IRQ0..IRQ15 -> vectors 32..47
ISR_NOERR v
%assign v v+1
%endrep

isr128:                                 ; syscall gate (ring 3)
    push QWORD 0
    push QWORD 128
    PUSHALL
    SWAPGS_IN                           ; cs is 0x2B here, so this always swaps
    PTI_ENTRY                           ; kernel CR3 + frame -> task kstack
    mov rdi, rsp
    cld
    call syscall_entry                  ; may block/schedule
    IRET_EXIT                           ; user CR3 + swapgs + iretq

; --------------------------------------------------------------------------
; SYSCALL entry -- the second door into syscall_entry().
;
; Reached from ring 3 through EFER.SCE -> MSR_LSTAR, not through the IDT, so
; nothing here is CPU-pushed: SYSCALL only leaves RIP in RCX and RFLAGS in
; R11, masks RFLAGS per IA32_FMASK, and loads CS/SS from STAR[47:32].  Every
; other register -- RAX and the six Linux argument registers
; rdi rsi rdx r10 r8 r9 -- arrives untouched, which is the whole reason the
; dispatcher reads its arguments from there.
;
; Two things the CPU does NOT do for us, and what we do instead:
;   * no stack switch.  TSS.rsp0 is what an `int 0x80` gate would load, so
;     this stub loads the same number out of the per-CPU struct (kept in step
;     with the TSS by tss_set_rsp0()) and the frame lands at exactly the
;     address isr128 would have built it at.
;   * no saved RSP.  SYSCALL clobbers nothing but RCX/R11 and every GPR is
;     already claimed by the frame, so the user RSP parks in a per-CPU
;     scratch word across the switch -- Linux parks it in TSS.sp2.
;
; GS is the one thing SYSCALL leaves alone, so this stub owns the swap (see
; the swapgs discipline above).  SWAPGS first, before the very first [gs:...]
; read: the CPU arrives here from ring 3, so IA32_GS_BASE still holds the
; user's value and [gs:CPU_OFF_ENTRY_SCRATCH] below would otherwise be written
; into whatever %gs base ring 3 left behind.  SWAPGS cannot fault at CPL 0, so
; there is no window in which the load above runs against the wrong base.
; The exit swaps back in both of its tails -- the two `swapgs` below, each
; after the last thing that reads kernel memory.
;
; The iretq tail (rip/cs/rflags/ussp/usss) has to be synthesised here
; because SYSCALL pushes none of it; it is what iretq will pop on the way
; out, so the sysretq exit below can take over without the frame changing
; shape.  The result is field-for-field the isr128 frame, so
; syscall_entry() cannot tell the two doors apart.
;
; These two offsets are asserted against struct cpu_info in smp_percpu.c;
; the full set lives next to OFF_FRM_CS above.

; GDT selectors the sysretq exit relies on:
;   e[4]=0x20 UDATA  -> SYSRET SS = 0x20|3 = 0x23
;   e[5]=0x28 UCODE  -> SYSRET CS = 0x28|3 = 0x2B
%define SEL_UCODE32 0x18   ; 32-bit user code slot (not used by sysretq)
%define SEL_UDATA   0x20   ; user data slot        -> SYSRET SS  = 0x23
%define SEL_UCODE   0x28   ; user code slot        -> SYSRET CS  = 0x2B

global entry_SYSCALL_64
entry_SYSCALL_64:
    swapgs                          ; ring 3's base -> KERNEL_GS_BASE, kernel's
                                    ; base -> GS_BASE; BEFORE any [gs:] below
    mov [gs:CPU_OFF_ENTRY_SCRATCH], rsp ; user RSP, before the stack switch
    mov rsp, [gs:CPU_OFF_ENTRY_STACK_TOP] ; == TSS.rsp0; FMASK already cleared IF
    ; iretq/sysretq tail, pushed highest-address first so it lands in the order
    ; struct intr_frame declares: rip, cs, rflags, ussp, usss.
    push QWORD SEL_UDATA | 3            ; usss = UDATA | 3  (= 0x23)
    push QWORD [gs:CPU_OFF_ENTRY_SCRATCH] ; ussp = the user RSP stashed above
    push r11                            ; rflags (SYSCALL parked them in r11)
    push QWORD SEL_UCODE | 3            ; cs    = UCODE | 3  (= 0x2B)
    push rcx                            ; rip   (SYSCALL parked it in rcx)
    push QWORD 0                        ; err   -- nothing pushed an error code
    push QWORD 128                      ; intno -- same gate number isr128 uses
    PUSHALL                             ; rcx/r11 still hold the user's values
    PTI_ENTRY                           ; kernel CR3 + frame -> task kstack
    mov rdi, rsp
    cld                                 ; DF is not ours to inherit
    call syscall_entry                  ; may block/schedule
    ; ---- sysretq exit path (guard before POPALL: RAX is scratch) ----
    ; f->rip is at [rsp+136] right after PUSHALL.  SYSRET faults (#GP) on a
    ; non-canonical RIP, so screen it here.  sar 47 sign-extends bit 47:
    ;   0  -> user canonical (rax == 0)
    ;  -1  -> kernel canonical (rax == -1)
    ; other -> non-canonical -> fall back to iretq
    ; ---- both tails below SWAPGS back to ring 3's base, as the LAST
    ; thing they do, so every frame read and the final rsp load still run
    ; against the kernel's base.  The swap is unconditional here: this door
    ; is only reachable from ring 3 (cs is synthesised as SEL_UCODE|3 above,
    ; never read from a CPU-pushed frame), so unlike the ISR stubs there is
    ; no ring-0 branch to discriminate.  `cli` closes the gap in front of it:
    ; an interrupt arriving while ring 3's base is live would take its own
    ; "came from ring 0" branch and run the kernel against the user's GS.
    mov rax, [rsp+136]           ; rax = f->rip
    sar rax, 47
    cmp rax, -1
    je near sysret_ok            ; kernel canonical
    test rax, rax
    je near sysret_ok            ; user canonical too
    ; non-canonical: bail out through the full iretq door (PTI-aware)
    IRET_EXIT
sysret_ok:
    mov rdi, [gs:CPU_OFF_ENTRY_STACK_TOP]
    mov rax, [gs:CPU_OFF_PTI_UCR3]
    test rax, rax
    jz near sysret_legacy
    ; ---- PTI: replay the frame on the trampoline stack, then sysret ----
    lea rsi, [rsp]
    mov rcx, 22
    sub rdi, 176
    cld
    rep movsq                    ; whole frame -> trampoline stack
    sub rdi, 176                 ; rep movsq advanced rdi: back to frame base
    mov rsp, rdi
    POPALL                       ; user GPRs (rax = syscall retval)
    add rsp, 16                  ; rsp = ESTOP-40 (rip slot)
    mov rcx, [rsp]               ; rcx = f->rip   (SYSRET: RCX <- RIP)
    mov r11, [rsp+16]            ; r11 = f->rflags (SYSRET: R11 <- RFLAGS)
    cli                          ; user IF returns in r11 (SYSRET loads it)
    mov rax, [gs:CPU_OFF_PTI_UCR3]
    mov cr3, rax                 ; user CR3 before sysret (stub text mapped)
    mov rax, [rsp-32]            ; user rax from the trampoline copy (@ESTOP-72)
    mov rsp, [rsp+24]            ; rsp = f->ussp  (@ESTOP-16)
    swapgs                       ; last ring-0 act: back to ring 3's GS
    o64 sysret                   ; == sysretq, encodes 48 0f 07.  Written this
                                 ; way because nasm parses a bare `sysretq` as
                                 ; a label and emits nothing (label-orphan),
                                 ; and a bare `sysret` would be 0f 07 = return
                                 ; to *compatibility* mode -- i.e. wrong CS.L.
sysret_legacy:
    POPALL
    add rsp, 16                  ; rsp -> f->rip
    mov rcx, [rsp]               ; rcx = f->rip   (SYSRET: RCX <- RIP)
    mov r11, [rsp+16]            ; r11 = f->rflags (SYSRET: R11 <- RFLAGS)
    cli                          ; user IF returns in r11 (SYSRET loads it)
    mov rsp, [rsp+24]            ; rsp = f->ussp  (SYSRET does not restore RSP);
                                 ; kernel base still live, interrupts already
                                 ; off, so nothing can be taken on the way in
    swapgs                       ; last ring-0 act: back to ring 3's GS
    o64 sysret

; IPI vectors 0xF0..0xF3 — must push the real vector number, not 19.
; (if the IDT aliased 49..255 onto isr19, a reschedule IPI would be
; delivered as #XM and panic the idle CPU.)
global isr240
isr240:                                 ; 0xF0 reschedule
    push QWORD 0
    push QWORD 240
    PUSHALL
    SWAPGS_IN                           ; an IPI lands on ring 3 code too
    PTI_ENTRY
    mov rdi, rsp
    cld
    call isr_common
    IRET_EXIT
global isr241
isr241:                                 ; 0xF1 spare
    push QWORD 0
    push QWORD 241
    PUSHALL
    SWAPGS_IN
    PTI_ENTRY
    mov rdi, rsp
    cld
    call isr_common
    IRET_EXIT
global isr242
isr242:                                 ; 0xF2 stop
    push QWORD 0
    push QWORD 242
    PUSHALL
    SWAPGS_IN
    PTI_ENTRY
    mov rdi, rsp
    cld
    call isr_common
    IRET_EXIT
global isr243
isr243:                                 ; 0xF3 TLB shootdown
    push QWORD 0
    push QWORD 243
    PUSHALL
    SWAPGS_IN
    PTI_ENTRY
    mov rdi, rsp
    cld
    call isr_common
    IRET_EXIT

global isr_stub_table
isr_stub_table:                         ; vectors 0..48 (48 == syscall gate)
%assign v 0
%rep 48
    dq isr%+v
%assign v v+1
%endrep
    dq isr128

; --------------------------------------------------------------------------
section .text

; void swtch(struct cpu_ctx **old, struct cpu_ctx *new);
; struct cpu_ctx = { r15,r14,r13,r12,rbp,rbx,rip }
global swtch
swtch:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    mov [rdi], rsp
    mov rsp, [rsi]          ; new stack comes from *(next->ctx)
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret

; ---- P2: glue_first / glue_first_kernel live in .text.glue, which the
; linker script places inside the PTI trampoline text window: a brand-new
; task's first iretq runs the user-CR3 tail here.
section .text.glue

; First-entry glue for a brand-new task: its creator pushed the address of
; its interrupt frame onto its fresh kernel stack right below cpu_ctx.
global glue_first
extern switch_finish
glue_first:
    ; swtch()'s ret left rsp pointing at this task's interrupt frame.  This is
    ; the one door a brand-new task takes.  switch_to() has already installed
    ; ITS user_gs in IA32_KERNEL_GS_BASE on the way in; IA32_GS_BASE still
    ; holds the per-CPU block (this CPU never left ring 0).  The saved cs in
    ; the frame is 0x2B (ring 3), so SWAPGS_IN would wrongly treat GS as
    ; already holding a user value -- it doesn't, this frame never ran in
    ; ring 3.  One unconditional swapgs hands IA32_KERNEL_GS_BASE (this task's
    ; user GS) to ring 3; there is no return swapgs because we never come
    ; back through this door.
    ;
    ; switch_finish() completes the switch from the outgoing task's point of
    ; view: only now, with this task's stack live, may a reaper free that
    ; other stack.  It MUST run before swapgs -- it reads the per-CPU block
    ; through GS.  rsp points at the interrupt frame here, so the call needs
    ; a scratch register to restore it (rbx is free: POPALL reloads it from
    ; the frame), and 16-byte alignment is what the C ABI expects.
    mov rbx, rsp
    and rsp, -16
    call switch_finish
    mov rsp, rbx
    mov rax, [gs:CPU_OFF_PTI_UCR3]
    test rax, rax
    jz .legacy
    ; ---- PTI: replay the iretq tail on the trampoline stack ----
    cli
    mov rdi, [gs:CPU_OFF_ENTRY_STACK_TOP]
    sub rdi, 40
    lea rsi, [rsp+136]
    mov rcx, 5
    cld
    rep movsq                    ; rip/cs/rflags/ussp/usss -> trampoline
    POPALL                       ; user GPRs off the task stack (kernel CR3)
    add rsp, 16
    mov rsp, [gs:CPU_OFF_ENTRY_STACK_TOP]
    sub rsp, 40
    push rax                     ; park rax across the cr3 load
    mov rax, [gs:CPU_OFF_PTI_UCR3]
    mov cr3, rax                 ; user CR3
    pop rax
    swapgs
    iretq
.legacy:                         ; PTI off: the original path
    swapgs
    POPALL
    add rsp, 16
    iretq

; First-entry glue for a KERNEL thread (kernel/sched/kthread.c).  Same
; incoming half as glue_first -- switch_finish() must run on this stack
; before the outgoing task's stack may be reused -- but the task has no
; ring-3 half at all: no interrupt frame, no iretq, and no swapgs, because
; the CPU never left ring 0 for it and IA32_GS_BASE is already the per-CPU
; block.  kthread_entry() runs the thread's function and exits; it never
; returns, so the hlt is only a guard against a future edit breaking that.
global glue_first_kernel
extern kthread_entry
glue_first_kernel:
    mov rbx, rsp
    and rsp, -16
    call switch_finish
    mov rsp, rbx
    call kthread_entry
    hlt


; void load_cr3(uint64_t)
section .text
global load_cr3
load_cr3:
    mov cr3, rdi
    ret
