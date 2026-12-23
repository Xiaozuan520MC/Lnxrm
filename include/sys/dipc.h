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

struct dipc_hdr {
    u32 rd, wr;
};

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

extern spinlock_t dipc_lock;


int dipc_create(const char *name, long (*sink)(const u8 *, u32));

int dipc_destroy(const char *name);

struct dipc *dipc_find(const char *name);

u32 dipc_push(const char *name, const u8 *buf, u32 len);

struct dipc *dipc_from_fd(int fd);

struct file *dipc_open_file(const char *name, long *err);

/* ---- syscall bodies (kernel/syscall.c only copies the name) ---- */
long sys_dipc_open(const char *name, u64 flags);
long sys_dipc_recv(int fd, void *ubuf, u64 len, u64 flags);
long sys_dipc_send(int fd, const void *ubuf, u64 len, u64 flags);

#ifdef CONFIG_KTEST
u32 dipc_live_objects(void);
u32 dipc_pending(const char *name);
u64 dipc_dropped(const char *name);
#endif

#ifdef __cplusplus
}
#endif
