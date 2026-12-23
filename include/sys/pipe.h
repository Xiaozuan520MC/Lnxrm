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
#include <sys/vfs.h> /* struct file / file_ops, O_RDONLY/O_WRONLY */

struct task;

#define PIPE_SZ 4096

struct pipe_wq {
    struct task *head;
};

struct pipe {
    spinlock_t lock;      /* ring, counters and BOTH wait queues */
    char buf[PIPE_SZ];
    u32 rd;               /* next byte to read  */
    u32 wr;               /* next byte to write */
    u32 used;             /* bytes currently held: wr-rd, never > PIPE_SZ */
    u32 nreaders;         /* open READ-end file descriptions, not fds */
    u32 nwriters;         /* open WRITE-end file descriptions, not fds */
    struct pipe_wq rwait; /* readers parked: ring empty and writers left */
    struct pipe_wq wwait; /* writers parked: ring full and readers left */
};

struct pipe *pipe_new(void);
struct file *pipe_end_new(struct pipe *p, bool writer);

struct pipe *pipe_of(const struct file *f);

long sys_pipe(int *ufds);

/* ---- wait-queue operations */
void pipe_wq_push(struct pipe_wq *q, struct task *t);
bool pipe_wq_unlink(struct pipe_wq *q, struct task *t);
struct task *pipe_wq_detach(struct pipe_wq *q); /* hand over the whole chain */
void pipe_wq_wake(struct task *chain);
