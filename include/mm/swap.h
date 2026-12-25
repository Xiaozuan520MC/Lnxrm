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

#ifdef __cplusplus
extern "C" {
#endif

struct task;

/* A swap entry is a non-present leaf: bit 8 tags it, bits 12.. hold the slot. */
#define SWP_PTE_BIT    0x100ULL
#define SWP_SLOT_SHIFT 12
#define SWP_MAX_SLOTS  4096 /* 16 MiB at 4 KiB pages */

bool swap_init(void);
bool swap_enabled(void);
u64 swap_total_pages(void);
u64 swap_used_pages(void);

bool swap_pte_is_entry(u64 pte);
u32 swap_pte_slot(u64 pte);
void swap_pte_release(u64 pte);
void swap_slot_free(u32 slot);   /* external: refuses in-flight slots */
void swap_slot_abort(u32 slot);  /* owner: releases any pinned slot */

bool swap_out_page(u64 pa);
bool swap_in_page(struct task *t, u64 va);
void swap_in_all(struct task *t);

#ifdef CONFIG_KTEST
bool swap_test_bind(u32 pages); /* RAM-backed device for the encoding/slot tests */
void swap_test_unbind(void);
u32 swap_test_slot_alloc(void);
void swap_test_slot_mark_valid(u32 slot);
void swap_test_reset(void); /* drop the real backend so the RAM one can bind */
#endif

#ifdef __cplusplus
}
#endif
