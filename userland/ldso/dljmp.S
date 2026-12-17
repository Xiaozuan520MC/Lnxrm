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
;
; dl_setjmp / dl_longjmp -- the unwind pair ld.so uses to turn a failed
; dlopen into a NULL return instead of kexit().
;
; The return address is saved as a VALUE, not left on the stack: the slot
; holding it is transient (the next call at the same stack depth reuses
; it), so a longjmp that restored rsp and executed `ret` would resume at
; whatever later call happened to occupy that slot -- which is exactly
; how a failed dlopen first came back looking like dlopen_body had just
; returned.  rsp is therefore saved as the caller's post-return value
; (rsp + 8) and dl_longjmp jumps to the saved pc directly.

bits 64
default rel

section .text

global dl_setjmp
global dl_longjmp

; int dl_setjmp(struct dl_jmp *j)   rdi = j
dl_setjmp:
    lea rax, [rsp + 8]
    mov [rdi + 0], rax          ; rsp as it will be after this call returns
    mov [rdi + 8], rbp
    mov [rdi + 16], rbx
    mov [rdi + 24], r12
    mov [rdi + 32], r13
    mov [rdi + 40], r14
    mov [rdi + 48], r15
    mov rax, [rsp]
    mov [rdi + 56], rax         ; resume PC, saved by value
    xor eax, eax
    ret

; void dl_longjmp(struct dl_jmp *j) -- never returns; the resumed
; dl_setjmp answers 1 so the caller can tell the two paths apart.
dl_longjmp:
    mov rdx, [rdi + 0]
    mov rsp, rdx
    mov rbp, [rdi + 8]
    mov rbx, [rdi + 16]
    mov r12, [rdi + 24]
    mov r13, [rdi + 32]
    mov r14, [rdi + 40]
    mov r15, [rdi + 48]
    mov eax, 1
    jmp [rdi + 56]
