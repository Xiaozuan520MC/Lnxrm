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
#include <sys/cred.h>
#include <mm/vma.h>

struct cpu_info;

#ifdef __cplusplus
extern "C" {
#endif

/* ---- signals (kernel/sched/signal.c) */
#define _NSIG LNXRM_NR_SIGNALS

LNXRM_STATIC_ASSERT(SIGKILL == 7 && SIGSTOP == 13 && SIGCONT == 12,
                    "signal numbering must match the ABI header");

struct intr_frame {
    u64 r15, r14, r13, r12;
    u64 r11, r10, r9, r8;
    u64 rbp, rdi, rsi, rdx, rcx, rax;
    u64 rbx; /* callee-saved: must survive the C handler */
    u64 intno;
    u64 err;
    u64 rip, cs, rflags, ussp, usss;
};

struct cpu_ctx {
    u64 sp;
};

enum task_state {
    T_UNUSED,
    T_EMBRYO,
    T_RUNNABLE,
    T_RUNNING,
    T_SLEEPING,
    T_ZOMBIE,
    T_STOPPED,
};

#define TASK_NAME_LEN 24

/* ---- process resources */
struct mm_struct {
    u32 refcnt;
    struct anon_vma anon_vma;
    spinlock_t lock;
    spinlock_t pt_lock;
    u64 pml4;    /* CR3 physical root; 0 = parks on the kernel master table */
    u16 pcid;    /* CR3[11:0] tag when PCID is live; 0 = kernel/master (P1) */
    u64 uroot;   /* P2 KPTI: user-only CR3 root (no kernel map); 0 = PTI off
                  * or kernel/master aspace (kernel_mm keeps it 0) */
    volatile u64 active_cpus;
    struct vma *vmas;
    void *brk_base; /* user heap start (= end of segments) */
    void *brk_cur;
    u64 mem_pages;
    u64 mem_peak;
    u64 min_flt;
    u64 maj_flt;
    u64 mmap_top;
};

struct files_struct {
    u32 refcnt;
    spinlock_t lock;
    struct file *fds[NR_FDS];
};

struct sighand {
    u32 refcnt;
    void *handlers[_NSIG]; /* NULL = default, (void*)1 = ignore */
    u64 masks[_NSIG];      /* sa_mask active while that handler runs */
    u64 pending;
};

struct sighand *sig_alloc(void);
struct sighand *sig_dup(const struct sighand *src);
void sig_put(struct sighand *sig);

struct fs_struct {
    u32 refcnt;
    char cwd[128];
};

struct mm_struct *mm_alloc(void);
struct mm_struct *mm_dup(const struct mm_struct *src);
void mm_put(struct mm_struct *mm);
struct files_struct *files_alloc(void);
struct files_struct *files_dup(const struct files_struct *src);
void files_put(struct files_struct *files);
struct fs_struct *fs_alloc(void);
struct fs_struct *fs_dup(const struct fs_struct *src);
void fs_put(struct fs_struct *fs);
char *kstack_alloc(void);
void kstack_free(char *ks);
void kstack_free_off_cpu(struct task *t);

struct task {
    u32 pid;
    u32 tgid;
    u64 clear_child_tid;
    u32 generation;
    u32 cpu_id; /* CPU running this task (-1 if none) */
    u32 last_cpu; /* CPU it last ran on (0 for a fresh slot) */
    enum task_state state;
    char name[TASK_NAME_LEN];
    struct cred cred; /* privilege tier + uid (fork copies it) */

    struct intr_frame *tf; /* points into kstack while in kernel */
    void *kthread;
    struct cpu_ctx ctx;
    char *kstack; /* kmalloc'd KSTACK_SIZE */
    char *kstack_top;

    u64 user_fs;
    u64 user_gs;

    struct mm_struct *mm;       /* address space: pml4, VMAs, brk, account */
    struct files_struct *files; /* descriptor table */
    struct fs_struct *fs;       /* cwd */
    struct sighand *sig;        /* shared dispositions + process pending */

    u64 ustack_lo;

    struct mm_struct *futex_mm;
    u64 futex_va;
    struct task *futex_next;

    int exit_code;
    u64 sleep_until;
    int quantum;

    char cmdline[128];
    char exe[128];
    u32 cmdline_len;
    u32 pad0;
    u64 start_jiffies;
    u64 utime_ticks;
    u64 stime_ticks;
    u32 last_sys;  /* last syscall number entered, for the stall reporter */
    u32 last_pad;
    u64 nvcsw;
    u64 nivcsw;

    u32 parent_pid;
    u32 parent_gen;
    struct task *rq_next; /* runqueue link */
    int rq_cpu;           /* CPU whose runqueue holds this task; -1 = not queued */
    u64 cpus_allowed;
    struct task *con_next; /* console-waiter list link (isr.c) */
    struct task *wait_next;

    u64 signal_pending; /* bitmask of pending signals */
    u64 sig_blocked;    /* bitmask of blocked signals */
    u64 sig_saved_blocked; /* sig_blocked to restore on sigreturn */
    bool sig_in_handler;       /* a user handler frame is currently live */
    bool no_signal_wake;
    struct intr_frame saved_tf; /* interrupted frame to restore via sigreturn */
    u64 sig_fault_rip;         /* RIP already given a fault handler once */
};

#ifdef CONFIG_SMP
#include <sys/percpu.h>
struct task *get_current(void);
#define current (get_current())
#else
extern struct task *current;
#endif

#define KSTACK_SIZE 32768

struct task *task_find_by_pml4(u64 pml4);

int sys_fork(void);
int sys_clone(u64 flags, u64 stack, u64 ptid, u64 ctid, u64 tls);
long sys_futex(u64 uaddr, u64 op, u64 val, u64 timeout, u64 uaddr2, u64 val3);
void futex_wake_word(struct mm_struct *mm, u64 va);
void futex_cleanup(struct task *t);
#ifdef CONFIG_KTEST
void futex_test_enqueue(struct task *t, struct mm_struct *mm, u64 va);
u32 futex_test_waiters(struct mm_struct *mm, u64 va);
#endif
long sys_execve(const char *path, char *const argv[], char *const envp[]);
void sys_exit(int code) __attribute__((noreturn));
int sys_waitpid(int pid, int *status, int opts);
long sys_nanosleep(u64 ns, struct lnxrm_timespec *urem);
long sys_gettimeofday(struct lnxrm_timeval *tv, struct lnxrm_timezone *tz);
long sys_ps(struct lnxrm_ps_entry *ubuf, int max);
long sys_sigaction(int sig, const struct lnxrm_sigaction *uact,
                   struct lnxrm_sigaction *uold);
long sys_sigprocmask(int how, const u64 *uset, u64 *uold);
long sys_sigreturn(void);
long sys_uname(struct lnxrm_utsname *u);
u32 next_pid(void);
struct task *find_task(u32 pid);
struct task *find_task_gen(u32 pid, u32 gen);
struct task *task_parent(struct task *t);

int copy_from_user(void *kdst, const void *usrc, size_t n);
int copy_to_user(void *udst, const void *ksrc, size_t n);
bool user_ptr_ok(u64 p, u64 n);
bool user_ptr_writable(u64 p, u64 n);
int copy_user_str(char *kdst, u64 usrc, size_t max);

void sched_init(void);
void schedule(void);
void sched_tick(void); /* PIT hook: quantum expiry */
void sched_balance(void);
void sched_pull_one(void);

extern u64 sched_ctxt;      /* context switches */
extern u64 sched_forks;     /* tasks created */
extern u64 irq_counts[256]; /* interrupts, indexed by IDT vector */
extern u64 irq_cpu_counts[MAX_CPUS][256];
u64 irq_cpu_total(u32 vector);

#define NR_IRQ_LINES 24
int irq_set_affinity(u32 irq, u64 mask); /* 0, or LNXRM_EINVAL */
u64 irq_get_affinity(u32 irq);           /* effective single-bit mask, 0 = unrouted */
bool irq_line_routed(u32 irq);
void sched_maybe_preempt(struct intr_frame *f);
struct task *task_iter(int *i);

void send_signal(struct task *t, int sig);
void send_signal_group(struct task *t, int sig);
void do_signal_check(struct task *t);
int signal_map_restorer(u64 pml4); /* 0, or LNXRM_ENOMEM */
bool signal_ignored(struct task *t, int sig);
void runqueue_add(struct task *t);void runqueue_remove(struct task *t);
void runqueue_add_local(struct task *t);
bool sched_wake_task(struct task *t);
void idle_loop(void) __attribute__((noreturn));
struct task *task_alloc_slot(void);
void task_free_slot(struct task *t);
struct task *sched_create_idle(int cpu_id);

#ifdef __cplusplus
}
#endif
