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

; user program entry (userland/lib/crt0.S).
; The kernel lays the stack out as the SysV AMD64 process ABI requires:
;   [rsp]      argc
;   [rsp+8]    argv[0 .. argc-1], NULL
;              envp[0 .. envc-1], NULL
;              AT_NULL auxv pair
BITS 64
global _start
global environ
extern main

section .text
_start:
    xor ebp, ebp
    mov rdi, [rsp]              ; argc
    lea rsi, [rsp + 8]          ; argv
    mov rcx, rdi
    lea rdx, [rsi + rcx * 8 + 8] ; envp == &argv[argc + 1]
    mov [rel environ], rdx      ; publish for the program
    call main
    mov rdi, rax                ; exit code
    mov eax, 12                 ; SYS_exit
    syscall                     ; nr in rax, arg in rdi (rcx/r11 die with it)
.hang:
    jmp .hang

section .bss
align 8
environ: resq 1
