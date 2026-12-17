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

/* relro -- prove the loader's RELRO seal through the kernel's page tables:
 * a write into a GOT slot must kill the child with SIGSEGV, while a write
 * into ordinary .data must succeed.  Both probes run in a child so the
 * expected fault cannot take down whatever launched this program.
 *
 * The GOT slot is obtained with GOTPCREL because that is the address the
 * linker's PT_GNU_RELRO covers; taking the address of xputs() itself would
 * yield the PLT stub, which lives in .text. */
#include "ulib.h"

static volatile unsigned char writable_byte = 1;

static unsigned char *got_slot(void)
{
    void *p;
    __asm__ volatile("mov xputs@GOTPCREL(%%rip), %0" : "=r"(p));
    return (unsigned char *)p;
}

/* 0 = the child wrote and exited cleanly, -SIGSEGV = the write faulted,
 * anything else = fork/wait failed.  `volatile` must survive the cast:
 * casting it away lets the compiler drop the store (and the object) as
 * unobservable, which would make the control probe meaningless. */
static long probe(volatile unsigned char *p)
{
    long pid = kfork();
    if (pid == 0) {
        *p = 0x5a;
        kexit(0);
    }
    if (pid < 0) return pid;
    int st = 0;
    if (kwaitpid((int)pid, &st, 0) < 0) return -1;
    return st;
}

int run_relro(void)
{
    long got = probe((volatile unsigned char *)got_slot());
    long data = probe(&writable_byte);
    xputs("relro.got=");
    xprinti(got);
    xputs("\nrelro.data=");
    xprinti(data);
    xputs("\n");
    if (got == -SIGSEGV && data == 0) {
        xputs("relro.PASS\n");
        return 0;
    }
    xputs("relro.FAIL\n");
    return 1;
}
