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

/* uart.c: 16550 UART driver (COM1) -- the kernel's primary console.
 *
 * The four lnxrm_uart_* entry points below are the entire ABI -- print.c /
 * isr.c / vfs.c / main.c declare them locally and call them.
 *
 * lnxrm_uart_init() runs once on the BSP before any other CPU exists and
 * `inited` is never written again, so a plain int is enough: no atomic is
 * needed for a flag only the boot CPU touches. */
#include <types.h>
#include <io.h>

#define COM1 0x3F8u

/* 16550 register offsets */
#define U_DATA 0 /* RBR / THR */
#define U_IER  1
#define U_FCR  2
#define U_LCR  3
#define U_MCR  4
#define U_LSR  5

static int inited; /* output before lnxrm_uart_init() is dropped, as before */

void lnxrm_uart_init(void)
{
    outb(COM1 + U_IER, 0x00);  /* no irq while programming */
    outb(COM1 + U_LCR, 0x80);  /* DLAB */
    outb(COM1 + U_DATA, 0x01); /* divisor low: 115200 baud */
    outb(COM1 + U_IER, 0x00);  /* divisor high (DLAB maps IER -> DLM) */
    outb(COM1 + U_LCR, 0x03);  /* 8N1 */
    outb(COM1 + U_FCR, 0xC7);  /* FIFO on */
    outb(COM1 + U_MCR, 0x0B);
    inited = 1;
}

static void send_byte(u8 b)
{
    if (!inited) return;
    while (!(inb(COM1 + U_LSR) & 0x20)) /* LSR.THRE: holding register empty */
        __asm__ volatile("pause");
    outb(COM1 + U_DATA, b);
    /* settle: an ISA-post style dummy read keeps QEMU's chardev backpressure
     * happy during long bursts */
    (void)inb(0x84);
}

void lnxrm_uart_putc(char c)
{
    if (c == '\n') send_byte('\r');
    send_byte((u8)c);
}

static int recv_ready(void)
{
    return inited && (inb(COM1 + U_LSR) & 0x01); /* LSR.DR: data ready */
}

int lnxrm_uart_trygetc(void)
{
    return recv_ready() ? (int)inb(COM1 + U_DATA) : -1;
}

/* enable the RX interrupt so IRQ4 pushes bytes into the input queue */
int lnxrm_uart_irq_enable(void)
{
    if (!inited) return -1;
    outb(COM1 + U_IER, 0x01);
    return 0;
}
