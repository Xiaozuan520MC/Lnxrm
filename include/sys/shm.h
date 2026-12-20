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

/* shm_open(37) / shm_unlink(38): named shared-memory objects.
 *
 * The kernel keeps a NAME -> object table and hands every opener the SAME
 * struct file, so kernel/mm/filepage.c's pointer-keyed shared-frame cache finds one
 * entry and all mappings land on one physical frame.  No ownership, byte
 * order or synchronisation lives here -- that is userland's business.
 *
 * The descriptor is an ordinary V_REG vnode behind file->priv (never drv),
 * with a size fixed at creation; read answers zeros and write stores
 * nothing, because the frames ARE the bytes.  That lets mmap, the demand
 * pager and fork's shared-VMA handling be reused untouched.
 *
 * Lifetime: the entry holds one reference that only shm_unlink() drops, so
 * the object survives every close (POSIX "lives until unlinked").
 * close_node frees the entry once unlink happened and the last descriptor
 * and mapping are gone. */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Longest object name, NUL included: 31 usable bytes.  The leading '/' of
 * the POSIX spelling ("/x") is accepted and dropped, so "/x" and "x" name
 * one object; a name that is empty once that is done, or longer than this,
 * is EINVAL / ENAMETOOLONG. */
#define LNXRM_SHM_NAME_MAX 32

/* Largest object a create may ask for (1 GiB), and the most that may exist
 * at once (ENOSPC past that).  Neither is a promise of RAM: an object costs
 * one entry + one struct file until it is touched, and every frame after
 * that is metered against cred_mem_quota() by the demand pager exactly as
 * an anonymous or file-backed page is, so a large `size` cannot be used to
 * sidestep the per-task cap. */
#define LNXRM_SHM_MAX_SIZE    (1ULL << 30)
#define LNXRM_SHM_MAX_OBJECTS 64

/* shm_open(name, flags, size) -> descriptor, or a negative LNXRM error:
 * EINVAL (no name / size 0 / unknown flag bit), ENAMETOOLONG, ENOENT (no
 * such object and no O_CREAT), EEXIST (O_CREAT|O_EXCL and it exists),
 * ENOMEM (size above LNXRM_SHM_MAX_SIZE or no memory), ENOSPC (too many
 * objects), EMFILE (no free descriptor slot).
 *
 * `size` is honoured only when this call CREATES the object; it is rounded
 * up to a page and then fixed forever.  On an existing object it is
 * ignored, which is what lets the second end of a rendezvous pass 0. */
long sys_shm_open(const char *name, int flags, u64 size);
/* shm_unlink(name) -> 0, or ENOENT / EINVAL / ENAMETOOLONG.  The name goes
 * away at once; the object does not, and descriptors and mappings of it
 * keep working until their last reference goes. */
long sys_shm_unlink(const char *name);

#ifdef CONFIG_KTEST
/* How many entries exist right now, including unlinked ones still held open
 * -- the number close_node() will subtract from.  ktest uses it to prove the
 * entry dies with the file's last reference rather than leaking. */
u32 shm_live_objects(void);
#endif

#ifdef __cplusplus
}
#endif
