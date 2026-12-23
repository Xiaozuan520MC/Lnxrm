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

struct file;

u64 pagecache_get(struct file *f, u64 off);

void pagecache_update(struct file *f, const void *buf, size_t n, u64 off);

void pagecache_drop_file(struct file *f);

void pagecache_mark_dirty(u64 pa);
void pagecache_clear_dirty(u64 pa);

u32 pagecache_reclaim(u32 nr);
u32 pagecache_evict(u64 pa);
u64 pagecache_pages(void);

/* ---- reverse-map side (kernel/mm/rmap.c) */
struct address_space;
struct vma;
struct vma *pagecache_i_mmap(struct address_space *as);
void pagecache_i_mmap_add(struct address_space *as, struct vma *v);
void pagecache_i_mmap_del(struct vma *v); /* uses v->as, no-op when NULL */
u32 pagecache_i_mmap_collect(struct address_space *as, struct vma **out, u32 max);

#ifdef __cplusplus
}
#endif
