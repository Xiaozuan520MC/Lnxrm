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
struct file;
struct dev;
struct mm_struct;
struct anon_vma;
struct address_space;

struct vma {
    u64 start, end;   /* page-aligned, [start, end) */
    u32 prot;         /* LNXRM_PROT_* bits (uapi/lnxrm_abi.h) */
    u32 flags;        /* LNXRM_MAP_* bits; 0 is never stored (sys_mmap
                       * normalises it to MAP_PRIVATE before inserting) */
    u64 file_off;     /* byte offset in `file` (or in `dev`'s memory) of `start` */
    struct file *file; /* NULL = anonymous; one reference when non-NULL */
    struct dev *dev;
    struct mm_struct *mm;
    struct anon_vma *anon_vma;
    struct vma *av_next;
    struct address_space *as;
    struct vma *as_next;
    struct vma *next; /* ascending by start */
};

struct anon_vma {
    struct vma *vmas;
    u32 nr;
};

struct vma *vma_find(const struct task *t, u64 va);
bool vma_snapshot(struct task *t, u64 va, struct vma *out);
bool vma_overlaps(const struct task *t, u64 start, u64 end);
int vma_insert(struct task *t, u64 start, u64 end, u32 prot, u32 flags,
               u64 file_off, struct file *file, struct dev *dev);
int vma_erase(struct task *t, u64 start, u64 end);
int vma_protect(struct task *t, u64 start, u64 end, u32 prot);
int vma_dup(const struct task *src, struct task *dst);
void vma_free_all(struct task *t);
void vma_free_list(struct vma *v);

void vma_rmap_add(struct mm_struct *mm, u64 va, u64 pa);

u64 vma_writeback(struct task *t, u64 pml4, u64 lo, u64 hi);

void vma_fork_shared(struct task *t, u64 parent_pml4, u64 child_pml4);

#ifdef __cplusplus
}
#endif
