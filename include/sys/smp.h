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

#pragma once
#include <types.h>

#ifndef IPI_VECTOR_RESCHEDULE
#define IPI_VECTOR_RESCHEDULE 0xF0
#define IPI_VECTOR_STOP       0xF2
#define IPI_VECTOR_TLB        0xF3
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* TLB shootdown IPI handler (kernel/mm/tlb.c), installed by smp_init(). */
void tlb_ipi_handler(void);

#define AP_STARTUP_TIMEOUT_MS 100

/* AP trampoline code (must be at physical address < 1 MiB). */
extern u8 trampoline_start[];
extern u8 trampoline_end[];

struct trampoline_data {
    volatile u64 page_dir;     /* 0x00 */
    volatile u64 stack_top;    /* 0x08 */
    volatile u64 ready;        /* 0x10 */
    volatile u64 ap_id;        /* 0x18 */
    volatile u64 gdt_packed;   /* 0x20 */
    volatile u64 ap_main_va;   /* 0x28 */
    volatile u64 _rsvd0;       /* 0x30 */
    volatile u64 _rsvd1;       /* 0x38 */
};

#define TRAMPOLINE_CODE_PHYS 0x8000UL
#define TRAMPOLINE_DATA_PHYS 0x9000UL

#define AP_GDT_PHYS  0x8800UL
#define AP_GDT_LIMIT 0x27U /* 5 entries × 8 bytes − 1 */

void smp_init(void);

void ap_main(u32 ap_id);

#ifdef __cplusplus
}
#endif
