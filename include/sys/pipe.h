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

/* pipe(33): a unidirectional byte stream between two descriptors.
 *
 * One struct pipe owns the bytes; both ends reach it through file->drv and
 * are separate struct files, so dup2/fork share a FILE (refcnt) and the
 * pipe counts file DESCRIPTIONS -- the last reader/writer going is what
 * produces EOF and EPIPE.
 *
 * Waiters park on rwait/wwait through task->wait_next, both guarded by the
 * pipe's own lock: the link happens in the same critical section that saw
 * the condition false, or the wake is lost.  A task parks in exactly one
 * place, so the two lists never share a node.
 *
 * Wake rules: detach under the pipe lock and wake OUTSIDE it (a run queue
 * lock is never nested inside a queue lock), and wake EVERY waiter of the
 * affected direction -- waking one can leave data sitting with sleepers.
 *
 * ktest paths never park: the LAPIC timer starts only after the late stage,
 * so a blocking case would hang the boot. */
#pragma once
#include <types.h>
#include <sys/spinlock.h>
#include <sys/vfs.h> /* struct file / file_ops, O_RDONLY/O_WRONLY */

struct task;

/* Ring capacity.  sys_write() formats through a 4096-byte stack buffer and
 * clamps to it, so a single write never asks for more than PIPE_SZ: the
 * "room for the WHOLE write" test below is always satisfiable, which is
 * what makes the wait atomic (POSIX writes of <= PIPE_BUF land together
 * or not at all) and keeps the park loop from waiting for space that can
 * never appear. */
#define PIPE_SZ 4096

/* One park queue.  `head` is the most recently parked task; the chain runs
 * through task->wait_next.  Guarded by the owning pipe's lock. */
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

/* Allocation.  pipe_new() starts with one reader and one writer counted --
 * the two ends pipe_end_new() is about to wrap around it. */
struct pipe *pipe_new(void);
/* Wrap `p` in a descriptor file; NULL is LNXRM_ENOMEM for the caller.  The
 * returned file BORROWS `p`: the pair of ends owns the pipe between them,
 * and pipe_end_close() frees it once both have gone. */
struct file *pipe_end_new(struct pipe *p, bool writer);

/* The pipe an end belongs to (f->drv), or NULL for any other flavour.
 * Public so a self-test can reach the same object the read/write paths do
 * without a test-only accessor of its own. */
struct pipe *pipe_of(const struct file *f);

/* pipe(2) itself: two free descriptor slots, then copy the pair out. */
long sys_pipe(int *ufds);

/* ---- wait-queue operations ----
 * The first three take the owning pipe's lock HELD by the caller: they are
 * the list, and the caller owns the critical section that proves the
 * condition false.  pipe_wq_wake() takes NO lock -- it must be called with
 * the pipe lock already dropped (rule 1 above), and it clears each node's
 * wait_next on the way past so a woken task cannot leave a stale link. */
void pipe_wq_push(struct pipe_wq *q, struct task *t);
bool pipe_wq_unlink(struct pipe_wq *q, struct task *t);
struct task *pipe_wq_detach(struct pipe_wq *q); /* hand over the whole chain */
void pipe_wq_wake(struct task *chain);
