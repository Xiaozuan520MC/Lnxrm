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
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include <uapi/lnxrm_abi.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;
typedef uintptr_t uptr;
typedef intptr_t iptr;

#ifndef NULL
#define NULL ((void *)0)
#endif
#define ALIGN_UP(x, a)   (((x) + (a) - 1) & ~((a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((a) - 1))
#define MIN(a, b)        ((a) < (b) ? (a) : (b))
#define MAX(a, b)        ((a) > (b) ? (a) : (b))

#define VGA_VMA   0xffffffff8c000000UL /* PD_HI[96]     */
#define DEV_VMA   0xffffffff90000000UL /* PD_HI[128]    */
#define KHEAP_VMA 0xffffffffa0000000UL /* PD_HI[256...] */

#define PD_SLOT_OF(vma) (((vma) >> 21) & 511)
#ifdef __cplusplus
#define LNXRM_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define LNXRM_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif
LNXRM_STATIC_ASSERT(PD_SLOT_OF(VGA_VMA) == 96, "VGA_VMA must sit in PD_HI[96]");
LNXRM_STATIC_ASSERT(PD_SLOT_OF(DEV_VMA) == 128, "DEV_VMA must sit in PD_HI[128]");
LNXRM_STATIC_ASSERT(PD_SLOT_OF(KHEAP_VMA) == 256, "KHEAP_VMA must sit in PD_HI[256]");
#define PHYS_TO_VIRT(p) ((uptr)(p) + 0xffffffff80000000UL)
#define VIRT_TO_PHYS(v) ((uptr)(v) - 0xffffffff80000000UL)

#define USER_BASE      0x7f8000000000UL
#define USER_STACK_TOP 0x7fffffbff000UL
#define USER_MAX_VMA   0x7ffffffff000UL

#define STACK_GUARD 0x10000UL /* 64 KiB: [MMAP_TOP, stack floor), never mapped */
#define MMAP_TOP (USER_STACK_TOP - 0x80000UL - STACK_GUARD)
#define MMAP_LO  (MMAP_TOP - 0x1000000000UL)          /* 64 GiB below */

#define PAGE_SIZE 4096UL

#define USER_SIGRETURN_VA (USER_MAX_VMA - PAGE_SIZE)

#define NR_TASKS   64
#define NR_FDS     16
#define MAX_CPUS   8
#define CONFIG_SMP 1

#ifdef __cplusplus
}
#endif
