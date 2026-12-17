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

/* dipc_open() / dipc_recv() / dipc_send(): driver IPC channels.  A
 * channel is a kernel-table name (never a path) bound to ONE struct file
 * plus an order-0 ring frame (dipc_hdr rd/wr, then payload) that only the
 * kernel writes.  One producer, one consumer; full means ring_next(wr) ==
 * rd, and a push into a full ring drops the byte. */
#pragma once
#include <types.h>
#include <sys/spinlock.h>

#ifdef __cplusplus
extern "C" {
#endif

struct file;
struct task;

#define LNXRM_DIPC_NAME_MAX 32  /* canonical name bound: 31 bytes + NUL */
#define LNXRM_DIPC_HDR_SIZE 8   /* sizeof(struct dipc_hdr) */
#define LNXRM_DIPC_PAY_SIZE (LNXRM_DIPC_RING_SIZE - LNXRM_DIPC_HDR_SIZE)
#define LNXRM_DIPC_CAPACITY (LNXRM_DIPC_PAY_SIZE - 1) /* one slot says "full" */
#define LNXRM_DIPC_RECV_MAX 4096 /* one dipc_recv may move at most this */
#define LNXRM_DIPC_SEND_MAX 1024 /* ... and one dipc_send/sink call */
#define LNXRM_DIPC_MAX 8        /* channels the table will hold */

/* The frame's front: both indices are payload offsets in [0, PAY_SIZE).
 * Full is ring_next(wr) == rd, which is why the ring holds one byte less
 * than the payload does. */
struct dipc_hdr {
    u32 rd, wr;
};

/* One channel.  Allocated by dipc_create, freed exactly once by
 * dipc_close_node (behind vfs_close_file's refcount gate, the way
 * shm_ent is), and reached by dipc_find under dipc_lock. */
struct dipc {
    char name[LNXRM_DIPC_NAME_MAX];
    bool linked;                    /* still in the table? cleared before
                                     * the entry's reference is dropped */
    struct file *file;              /* THE file: every opener shares it */
    u8 *ring;                       /* PHYS_TO_VIRT(ring_pa): the frame */
    u64 ring_pa;                    /* frame the ring lives in */
    u64 dropped;                    /* bytes dropped into a full ring */
    long (*sink)(const u8 *buf, u32 len); /* reverse path, set at create */
    struct task *waiters;           /* push-front list via task->wait_next */
    struct dipc *next;
};

/* The table lock.  It guards the name table, every channel's ring indices
 * and every channel's wait list -- one lock, because taking two would mean
 * an ordering nobody has proven.  It is irqsave: dipc_push runs from IRQ1. */
extern spinlock_t dipc_lock;

/* ---- kernel-internal API ---- */

/* Bind `name` to a fresh channel whose sink is `sink` (NULL for a one-way
 * channel).  Answers 0, -EEXIST if the name is taken, -EINVAL for an empty
 * name or one containing '/', -ENAMETOOLONG past 31 bytes, -ENOSPC when
 * LNXRM_DIPC_MAX channels already exist. */
int dipc_create(const char *name, long (*sink)(const u8 *, u32));

/* Take `name` out of the table and drop the ENTRY's reference on its file.
 * Every descriptor that is still open keeps working -- the name is what
 * goes, not the channel -- and close_node frees the rest when the last one
 * closes.  Answers 0 or -ENOENT.  Never called with dipc_lock held. */
int dipc_destroy(const char *name);

/* The channel called `name`, or NULL.  THE CALLER MUST HOLD dipc_lock: the
 * pointer is valid only while it does, since destroy/close_node free the
 * entry the moment the lock lets them in. */
struct dipc *dipc_find(const char *name);

/* The producer's door (IRQ-safe, never parks): append up to `len` bytes to
 * `name`'s ring and wake every waiter outside the lock.  Answers how many
 * bytes were stored; a full ring stores none and counts the rest in
 * dropped.  Answers 0 when no channel of that name exists. */
u32 dipc_push(const char *name, const u8 *buf, u32 len);

/* The channel behind `fd`, or NULL -- NULL covers "no such slot", "an empty
 * slot" and "a descriptor that is not a channel".  Takes no lock: the
 * caller's own fd holds a reference on the file, and close_node (the only
 * thing that frees the entry) cannot run until that reference is gone. */
struct dipc *dipc_from_fd(int fd);

/* The /dev/dipc-* backing door: the channel `name`'s shared file with a new
 * reference for the opener, or NULL with *err set.  This is what lets a
 * device node hand out the same descriptor dipc_open(53) would, so the
 * POSIX read/write/mmap doors and the legacy calls share one ring. */
struct file *dipc_open_file(const char *name, long *err);

/* ---- syscall bodies (kernel/syscall.c only copies the name) ---- */
long sys_dipc_open(const char *name, u64 flags);
long sys_dipc_recv(int fd, void *ubuf, u64 len, u64 flags);
long sys_dipc_send(int fd, const void *ubuf, u64 len, u64 flags);

#ifdef CONFIG_KTEST
/* Live channels, bytes waiting in `name`'s ring, and `name`'s dropped
 * count -- the three numbers the lifecycle and flood cases pin. */
u32 dipc_live_objects(void);
u32 dipc_pending(const char *name);
u64 dipc_dropped(const char *name);
#endif

#ifdef __cplusplus
}
#endif
