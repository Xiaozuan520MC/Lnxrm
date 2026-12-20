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

/* The seam between task.c (kernel_spawn), fork.c, exec.c, exit.c and
 * pid.c.  The exec pipeline's types and the two doors kernel_spawn shares
 * with sys_execve are private to this directory. */
#pragma once
#include <types.h>
#include <sys/sched.h>
#include <sys/vfs.h>
#include <elf.h>

#ifdef __cplusplus
extern "C" {
#endif

/* "either no array, or a readable pointer to its first entry" -- the
 * argument-array gate execve and clone share. */
#define UCP(p) ((p) ? user_ptr_ok((u64)(p), 8) : true)

#define EXEC_MAX_ARGS 16
#define EXEC_ARG_LEN  64

/* What execve unwinds and commits: the caller's strings, already copied. */
struct exec_args {
    char path[128];
    char argv[EXEC_MAX_ARGS][EXEC_ARG_LEN];
    char envp[EXEC_MAX_ARGS][EXEC_ARG_LEN];
    int argc;
    int envc;
};

/* What exec_load_images() learned about the images it mapped. */
struct exec_images {
    u64 entry;           /* AT_ENTRY: the program's entry, bias applied */
    u64 start;           /* where ring 3 begins: the interpreter's entry,
                          * or `entry` when there is no interpreter */
    u64 brk;             /* first free byte past BOTH images */
    u64 pbias;           /* program load bias (0 for an ET_EXEC program) */
    u64 ibias;           /* interpreter load bias, 0 when there is none */
    struct elf_phdrs ph; /* the program's header table, in LINK addresses */
    struct vfs_attr attr; /* the PROGRAM's identity: mode carries set-id */
};

/* Auxiliary vector entries execve publishes after envp. */
struct exec_auxv {
    u64 phdr;   /* AT_PHDR: where the program header table was mapped */
    u64 phent;  /* AT_PHENT */
    u64 phnum;  /* AT_PHNUM */
    u64 entry;  /* AT_ENTRY: where execution resumes once linked */
    u64 base;   /* AT_BASE: the interpreter's load bias */
};

/* First ring-3 instruction of a fresh task (entry64.S). */
extern void glue_first(void);

/* Map the 16 KiB user stack window ending at `stack_top`.  0, or a negative
 * LNXRM error. */
int user_stack_map(u64 pml4, u64 stack_top);
/* ASLR v1: the randomized stack top / mmap ceiling for a fresh image. */
u64 exec_stack_top(void);
u64 exec_mmap_top(void);
/* Read `path` and its interpreter, prove the two cannot collide, map both
 * into `pml4`.  Shared by sys_execve() and kernel_spawn(). */
long exec_load_images(u64 pml4, const char *path, struct exec_images *out);
/* Lay the SysV entry frame on the new stack; answers its rsp. */
u64 exec_build_stack(int argc, char (*argv)[EXEC_ARG_LEN], int envc,
                     char (*envp)[EXEC_ARG_LEN], const struct exec_auxv *aux,
                     u64 stack_top);

#ifdef __cplusplus
}
#endif
