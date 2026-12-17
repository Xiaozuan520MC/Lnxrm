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

/* Reclaim, in one place, for the moment a fault cannot get a frame.
 *
 * There is no swap and no page-cache pressure algorithm here: the only
 * memory this kernel can give back without losing somebody's data is
 *   - heap pages whose chunks are all free (kernel/mm/kheap.c),
 *   - frames parked in a CPU's allocation stash (kernel/mm/pmm.c),
 *   - MAP_SHARED cache entries no PTE and no owner references any more
 *     (kernel/mm/filepage.c; their bytes were written back at unmap time).
 * In that order: the heap and the stash cost nothing to reclaim, and the
 * file pages are the only ones whose loss will be re-read from disk.
 *
 * The caller retries its allocation once after a non-zero answer and only
 * then reaches for the OOM killer -- so a machine that is merely holding
 * reclaimable memory does not lose a process over it. */
#include <mm/mm.h>
#include <mm/filepage.h>

u32 mm_reclaim(void)
{
    u32 n = kheap_trim();
    n += pmm_drain_stash();
    n += filepage_reclaim();
    return n;
}
