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

/* Scheduler and task definitions (includes POSIX-like signal support). */
#pragma once
#include <types.h>
#include <sys/spinlock.h>
#include <sys/cred.h>
#include <mm/vma.h>

/* Forward declarations for percpu.h (breaks circular dependency) */
struct cpu_info;

#ifdef __cplusplus
extern "C" {
#endif

/* ---- signals (kernel/sched/signal.c) ----
 * Signal numbers and the user-facing `struct lnxrm_sigaction` live in
 * <uapi/lnxrm_abi.h> so that kernel and user space cannot drift apart.
 * types.h (included below) pulls that header in. */
#define _NSIG LNXRM_NR_SIGNALS

LNXRM_STATIC_ASSERT(SIGKILL == 7 && SIGSTOP == 13 && SIGCONT == 12,
                    "signal numbering must match the ABI header");

/* ---- interrupt frame & task context ---- */
/* Interrupt frame pushed by the stubs in entry64.S (ascending addresses). */
struct intr_frame {
    u64 r15, r14, r13, r12;
    u64 r11, r10, r9, r8;
    u64 rbp, rdi, rsi, rdx, rcx, rax;
    u64 rbx; /* callee-saved: must survive the C handler */
    u64 intno;
    u64 err;
    u64 rip, cs, rflags, ussp, usss;
};

/* Callee-saved context for swtch(): holds the saved-kernel-stack pointer.
 * The register save area itself lives on the task's kernel stack. */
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

/* 24 keeps the longest path this image can carry (mod/<8>.km + NUL = 17)
 * whole with no silent truncation -- /mod/keyboard.km is exactly 16
 * characters and would land in ps as "/mod/keyboard.k" in a 16-byte name --
 * and the PS/2 rename
 * still fits: /mod/ps2-keyboard.km is 20 characters, 21 with NUL.
 * struct lnxrm_ps_entry.name must be at least as wide or the kernel
 * would truncate again on the way out. */
#define TASK_NAME_LEN 24

/* ---- process resources ----
 *
 * An address space, a descriptor table and a working directory are PROCESS
 * state, not thread state: a second thread shares them instead of owning a
 * copy.  Each is a separately allocated, reference-counted object; a task
 * holds exactly one reference, fork() gives the child a fresh copy and a
 * clone that shares the object takes one more.
 *
 * The rule the whole lifetime hangs on: whoever drops the LAST reference
 * destroys the object, and nothing else ever frees one.  An exit zaps its
 * task first and its resources only when reaped -- for a thread group that
 * becomes "the last thread out turns off the lights".
 */
struct mm_struct {
    u32 refcnt;
    /* Protects the VMA list, brk and the account.  Two threads of one
     * process can mmap/brk fault concurrently, so this one lock guards the
     * list for both; irqsave because the #PF demand pager walks the same
     * list from interrupt context. */
    spinlock_t lock;
    /* Guards this mm's USER page tables against concurrent COW surgery:
     * fork's write-protect walk and every page_cow_break() take it, so a
     * page cannot be converted to COW while another CPU is breaking it
     * (which would resurrect a frame that was already freed).  irqsave
     * because the #PF fixer takes it.  Nesting: pt_lock -> pmm/kheap. */
    spinlock_t pt_lock;
    u64 pml4;    /* CR3 physical root; 0 = parks on the kernel master table */
    /* CPUs currently running this address space (bit = cpu_info.id).
     * switch_to() clears/sets this CPU's bit around every CR3 change, so a
     * TLB shootdown only IPIs the CPUs that can hold stale entries: a CPU
     * that switched away wrote CR3, and that write already flushed them. */
    volatile u64 active_cpus;
    /* The ranges this address space claimed with mmap(), sorted by
     * start (kernel/mm/vma.c).  NULL = none.  mmap only records here -- the pages
     * arrive on first touch through the #PF demand pager -- so the list is
     * the truth about the ADDRESS SPACE while the page tables are only the
     * truth about what has been touched. */
    struct vma *vmas;
    void *brk_base; /* user heap start (= end of segments) */
    void *brk_cur;
    /* what this user space costs, in 4 KiB pages.  mem_pages is refreshed
     * from the page tables themselves (at exec, fork and every brk) instead
     * of being bumped wherever a page happens to be mapped, so it cannot
     * drift out of step with the truth.  The ceiling is not stored here:
     * cred_mem_quota() derives it from the tier. */
    u64 mem_pages;
    u64 mem_peak;
    /* Demand faults resolved for this address space, split the Linux way:
     * a fault that needed the file's bytes is major, one served by a fresh
     * anonymous frame (or the shared page cache) is minor.  /proc/<pid>/stat
     * reports these; COW breakage is not counted here. */
    u64 min_flt;
    u64 maj_flt;
    /* ASLR: the top of this process's anonymous-mmap window.  0 means the
     * compile-time MMAP_TOP (a task that never went through exec). */
    u64 mmap_top;
};

struct files_struct {
    u32 refcnt;
    /* A CLONE_FILES thread shares this table, so open/close/dup2 must
     * serialize on the table itself -- one lock per descriptor table, not a
     * global one, is what keeps two processes' file work independent.
     * irqsave because a device's release may run from an IRQ-woken path. */
    spinlock_t lock;
    struct file *fds[NR_FDS];
};

/* Signal DISPOSITIONS belong to the process, not to one of its threads: a
 * handler installed by any thread is the handler every thread runs, and
 * SIGKILL/SIGSTOP are answered by the group as a whole.  The per-thread
 * halves (blocked mask, pending bits, the saved frame) stay in struct task:
 * one thread blocking SIGUSR1 must not block it for its siblings.
 *
 * `pending` is the PROCESS-directed set -- a signal sent to the pid (or the
 * group) is recorded here and claimed by whichever thread is willing to take
 * it.  Thread-directed signals (tgkill, and every synchronous fault) go
 * straight into task->signal_pending and are never redirected. */
struct sighand {
    u32 refcnt;
    void *handlers[_NSIG]; /* NULL = default, (void*)1 = ignore */
    u64 masks[_NSIG];      /* sa_mask active while that handler runs */
    u64 pending;
};

/* Lifecycle: alloc/dup/put, same last-reference rule as the other two. */
struct sighand *sig_alloc(void);
struct sighand *sig_dup(const struct sighand *src);
void sig_put(struct sighand *sig);

/* Working directory for relative paths (chdir 49 writes it, vfs.c's
 * abs_path() reads it): absolute and lexically normalised, so "." and ".."
 * never reach the filesystem.  Starts "/" -- a slot claim resets it, fork
 * copies it, exec keeps it (it describes the process, not the image). */
struct fs_struct {
    u32 refcnt;
    char cwd[128];
};

/* Lifecycle (kernel/sched/process.c).  mm_dup() builds a NEW address space
 * that is a COW copy of `src` (fork); sharing comes with clone. */
struct mm_struct *mm_alloc(void);
struct mm_struct *mm_dup(const struct mm_struct *src);
void mm_put(struct mm_struct *mm);
struct files_struct *files_alloc(void);
struct files_struct *files_dup(const struct files_struct *src);
void files_put(struct files_struct *files);
struct fs_struct *fs_alloc(void);
struct fs_struct *fs_dup(const struct fs_struct *src);
void fs_put(struct fs_struct *fs);
/* Kernel stacks: 32 KiB of frames above one unmapped guard page, so an
 * overflow faults instead of overwriting the heap.  NULL on a dry buddy. */
char *kstack_alloc(void);
void kstack_free(char *ks);
/* Reaper variant: frees `t`'s kernel stack only after switch_finish() has
 * cleared t->cpu_id, i.e. after no CPU can still be executing on it.  A
 * zombie is not off-CPU the moment it becomes one. */
void kstack_free_off_cpu(struct task *t);

struct task {
    u32 pid;
    /* Thread-group id: the pid of the thread that created the group (the
     * leader).  A plain process is its own group (tgid == pid); a clone with
     * CLONE_THREAD joins the caller's group and cannot be waited for -- it is
     * an execution context, not a child.  "Any live task with my tgid" is
     * what decides whether an exit is the last one out. */
    u32 tgid;
    /* CLONE_CHILD_CLEARTID: where the child's tid is zeroed on exit, and
     * the futex word joiners sleep on. 0 = not requested. */
    u64 clear_child_tid;
    /* bumped on every slot claim, so (pid, generation) names exactly
     * one *incarnation* of a task.  pid alone stops being unique the moment
     * pid_counter wraps past 2^32 forks; a stale reference would then resolve
     * to a stranger and kill()/getppid() would hit the wrong process.  The
     * generation makes such a lookup miss instead of impersonating. */
    u32 generation;
    u32 cpu_id; /* CPU running this task (-1 if none) */
    u32 last_cpu; /* CPU it last ran on (0 for a fresh slot) */
    enum task_state state;
    char name[TASK_NAME_LEN];
    struct cred cred; /* privilege tier + uid (fork copies it) */

    struct intr_frame *tf; /* points into kstack while in kernel */
    struct cpu_ctx ctx;
    char *kstack; /* kmalloc'd KSTACK_SIZE */
    char *kstack_top;

    /* This task's ring-3 segment bases -- FS (the System V thread
     * pointer, what `__thread` would sit on) and GS (the one SWAPGS exchanges
     * with IA32_KERNEL_GS_BASE).  IA32_FS_BASE and IA32_KERNEL_GS_BASE are
     * per-CPU, the values they hold are per-task, and switch_to() is the
     * seam where the two are put back in step: it saves the outgoing task's
     * pair on the way out and installs the incoming one on the way in.  Skip
     * that and the next task scheduled on the CPU inherits the previous
     * task's TLS through an arch_prctl(ARCH_GET_FS) of its own.  0 = "no base
     * set", which is what a fresh slot reads as (task_alloc_slot clears
     * both); fork copies the parent's, execve drops them with the image. */
    u64 user_fs;
    u64 user_gs;

    /* The three PROCESS resources (process.c).  A task owns one reference to
     * each; fork() gives the child a fresh copy (mm_dup/files_dup/fs_dup) and
     * a clone that shares them simply takes another reference.  Nothing but
     * the last put may destroy one. */
    struct mm_struct *mm;       /* address space: pml4, VMAs, brk, account */
    struct files_struct *files; /* descriptor table */
    struct fs_struct *fs;       /* cwd */
    struct sighand *sig;        /* shared dispositions + process pending */

    /* lowest page currently mapped for the user stack. The stack
     * is mapped 16 KiB at exec/spawn and grows DOWN on demand: a not-present
     * #PF below this line (and above the growth floor, USER_STACK_TOP minus
     * USTACK_MAX_GROW) maps another page here.  0 = no user stack tracked
     * (idle/kernel-only task), which makes every growth attempt decline. */
    u64 ustack_lo;

    /* futex wait state: a thread sleeps on at most ONE word at a time, so the
     * queue node lives here instead of being allocated per wait.  Owned by
     * the bucket lock in kernel/sched/futex.c; cleared before the task runs
     * again.  futex_mm also keys the wait, so two processes' words never
     * collide. */
    struct mm_struct *futex_mm;
    u64 futex_va;
    struct task *futex_next;

    int exit_code;
    u64 sleep_until;
    int quantum;

    /* /proc accounting.  `cmdline` is the argv block execve installed, NUL
     * separated and ending in a second NUL (Linux's /proc/<pid>/cmdline
     * shape); `cmdline_len` counts the bytes (0 = no image yet).  `exe` is
     * the path the image was loaded from.  The tick counters are charged by
     * the timer interrupt, `nvcsw` by switch_to(), and start_jiffies is the
     * slot-claim time. */
    char cmdline[128];
    char exe[128];
    u32 cmdline_len;
    u32 pad0;
    u64 start_jiffies;
    u64 utime_ticks;
    u64 stime_ticks;
    u64 nvcsw;

    /* the parent link is (pid, generation), never a raw pointer.
     * A pointer into task_table dangles the instant the slot is recycled, and
     * a free-time sweep cannot repair a reference it was never told about --
     * so there is no pointer left to dangle.  Resolve with task_parent(),
     * which returns NULL once the slot no longer names that incarnation. */
    u32 parent_pid;
    u32 parent_gen;
    struct task *rq_next; /* runqueue link */
    int rq_cpu;           /* CPU whose runqueue holds this task; -1 = not queued */
    /* Placement mask; 0 means "any online CPU".  No syscall sets it yet, but
     * every placement path honours it so sched_setaffinity is a one-liner
     * later. */
    u64 cpus_allowed;
    struct task *con_next; /* console-waiter list link (isr.c) */
    /* input_wait parking link (input_event.c): the queue's wait list is a
     * push-front singly linked list threaded through this field.  Owned by
     * evq_lock, not the run queue locks: a waiter links/unlinks itself
     * inside that lock, the producer evicts it there and wakes AFTER
     * dropping it. */
    struct task *wait_next;

    /* signal support -- the per-thread half.  Dispositions live in the shared
     * sighand; what is here is what belongs to ONE execution context. */
    u64 signal_pending; /* bitmask of pending signals */
    u64 sig_blocked;    /* bitmask of blocked signals */
    u64 sig_saved_blocked; /* sig_blocked to restore on sigreturn */
    bool sig_in_handler;       /* a user handler frame is currently live */
    /* Set while parked in an uninterruptible kernel wait (mutex).  Signal
     * delivery still records the pending bit, but must not wake this task:
     * a handoff may already name it the next lock owner, and resuming early
     * would run it with the lock still held by nobody. */
    bool no_signal_wake;
    struct intr_frame saved_tf; /* interrupted frame to restore via sigreturn */
    u64 sig_fault_rip;         /* RIP already given a fault handler once */
};

/* current task macro: SMP mode reads from per-CPU data via GS. */
#ifdef CONFIG_SMP
#include <sys/percpu.h>
struct task *get_current(void);
#define current (get_current())
#else
extern struct task *current;
#endif

#define KSTACK_SIZE 32768

/* Which live task owns address-space root `pml4` (NULL = none).  #PF
 * diagnostics only -- see sched.c. */
struct task *task_find_by_pml4(u64 pml4);

int sys_fork(void);
/* clone(48): flags decide what the child shares with the caller (see
 * uapi/lnxrm_abi.h's LNXRM_CLONE_*).  Returns the child's pid in the parent
 * and 0 in the child; a CLONE_THREAD child is not waitable. */
int sys_clone(u64 flags, u64 stack, u64 ptid, u64 ctid, u64 tls);
/* futex(49): futex(uaddr, op, val, timeout, uaddr2, val3).  WAIT, WAKE,
 * REQUEUE and CMP_REQUEUE are implemented; a wait is keyed on (mm, uaddr),
 * so threads of one process meet on the same word and two processes never
 * do.  REQUEUE's second count rides in the `timeout` slot (Linux's own
 * historical shape) and its target word in uaddr2. */
long sys_futex(u64 uaddr, u64 op, u64 val, u64 timeout, u64 uaddr2, u64 val3);
/* Wake every sleeper parked on one word.  Kernel-internal: sys_exit uses it
 * after clearing CLONE_CHILD_CLEARTID, which is what lets pthread_join sleep
 * on the tid instead of polling it. */
void futex_wake_word(struct mm_struct *mm, u64 va);
/* Unlink a task that is exiting from whatever futex queue it sits on. */
void futex_cleanup(struct task *t);
#ifdef CONFIG_KTEST
/* Pin fake waiters onto a word (and count them) without going through the
 * syscall's value re-check: the ktest drives queue mechanics with tasks that
 * never sleep.  Test hooks, not a kernel interface -- waking one of these
 * tasks would put a non-running slot on a runqueue. */
void futex_test_enqueue(struct task *t, struct mm_struct *mm, u64 va);
u32 futex_test_waiters(struct mm_struct *mm, u64 va);
#endif
long sys_execve(const char *path, char *const argv[], char *const envp[]);
void sys_exit(int code) __attribute__((noreturn));
int sys_waitpid(int pid, int *status, int opts);
long sys_nanosleep(u64 ns, struct lnxrm_timespec *urem);
/* gettimeofday(32): wall clock into *tv (NULL allowed) and/or a
 * timezone struct that always comes back zeroed (NULL allowed; both NULL
 * is EINVAL).  The clock itself lives in kernel/rtc.c. */
long sys_gettimeofday(struct lnxrm_timeval *tv, struct lnxrm_timezone *tz);
long sys_ps(struct lnxrm_ps_entry *ubuf, int max);
long sys_sigaction(int sig, const struct lnxrm_sigaction *uact,
                   struct lnxrm_sigaction *uold);
long sys_sigprocmask(int how, const u64 *uset, u64 *uold);
long sys_sigreturn(void);
long sys_uname(struct lnxrm_utsname *u);
u32 next_pid(void);
struct task *find_task(u32 pid);
/* find_task(), but pid AND generation must both match.  This is the lookup a
 * *stale* reference performs: a recycled slot keeps its pid out of trouble only
 * by luck, while a mismatched generation makes the lookup miss outright. */
struct task *find_task_gen(u32 pid, u32 gen);
/* Resolve t's parent link, or NULL when it no longer names a live incarnation
 * (parent died and was reaped, or its slot has been recycled for someone else). */
struct task *task_parent(struct task *t);

int copy_from_user(void *kdst, const void *usrc, size_t n);
int copy_to_user(void *udst, const void *ksrc, size_t n);
/* True iff [p, p+n) lies in user space and every page is mapped. */
bool user_ptr_ok(u64 p, u64 n);
/* Same, plus: every page is mapped writable.  This is what a kernel STORE
 * through a user address needs -- with CR0.WP on, writing a read-only user
 * page (text/.rodata) from ring 0 would raise #PF, and this kernel has no
 * #PF fixup table, so callers check first and report LNXRM_EFAULT. */
bool user_ptr_writable(u64 p, u64 n);
/* Copy a NUL-terminated string from user space (byte-wise validated).
 * Always NUL-terminates kdst. Returns 0 on success, -1 if any byte of the
 * source is outside the user range or not mapped. */
int copy_user_str(char *kdst, u64 usrc, size_t max);

/* scheduler (kernel/sched/sched.c) */
void sched_init(void);
void schedule(void);
void sched_tick(void); /* PIT hook: quantum expiry */
/* Per-CPU-queue balancing: sched_balance() pushes one task to an idle peer
 * (tick), sched_pull_one() steals one from the busiest peer (idle loops). */
void sched_balance(void);
void sched_pull_one(void);

/* Kernel statistics /proc publishes (kernel/sched/sched.c,
 * arch/x86_64/isr.c).  All monotonic since boot. */
extern u64 sched_ctxt;      /* context switches */
extern u64 sched_forks;     /* tasks created */
extern u64 irq_counts[256]; /* interrupts, indexed by IDT vector */
/* Same events, split by the CPU that took them.  The global counter above
 * stays as the cheap aggregate /proc/stat and /proc/interrupts print. */
extern u64 irq_cpu_counts[MAX_CPUS][256];
u64 irq_cpu_total(u32 vector);

/* IOAPIC line routing/affinity (arch/x86_64/acpi/apic.c).  A mask is a
 * bitmap of logical CPU ids; v1 routes each line to the LOWEST online CPU
 * in it (the IOAPIC has one destination per line), and reports back that
 * single bit.  mask 0 means "any online CPU". */
#define NR_IRQ_LINES 24
int irq_set_affinity(u32 irq, u64 mask); /* 0, or LNXRM_EINVAL */
u64 irq_get_affinity(u32 irq);           /* effective single-bit mask, 0 = unrouted */
bool irq_line_routed(u32 irq);
void sched_maybe_preempt(struct intr_frame *f);
struct task *task_iter(int *i);

/* signal helpers (kernel/sched/signal.c) */
void send_signal(struct task *t, int sig);
/* Process-directed delivery: any thread of `t`'s group that is not blocking
 * the signal may take it (SIGKILL/SIGSTOP go to every thread).  Synchronous
 * faults use send_signal(current, ...) instead -- they must hit their
 * author. */
void send_signal_group(struct task *t, int sig);
void do_signal_check(struct task *t);
/* Map the execute-only sigreturn restorer page into a fresh address space
 * (every other user page is NX, so the handler cannot ret into its stack). */
int signal_map_restorer(u64 pml4); /* 0, or LNXRM_ENOMEM */
/* True when `sig` would currently do nothing to `t` (SIG_IGN, or the
 * default ignore disposition).  SIGKILL / SIGSTOP are never ignored. */
bool signal_ignored(struct task *t, int sig);
void runqueue_add(struct task *t);void runqueue_remove(struct task *t);
/* Requeue the outgoing current on THIS CPU's queue (see sched.c). */
void runqueue_add_local(struct task *t);
/* Wake ONE parked task: T_SLEEPING -> T_RUNNABLE + runqueue_add, the exact
 * dance send_signal / sched_tick perform inline.  Deliberately defensive:
 * a NULL or not-parked task answers false and touches nothing, so best-
 * effort wakeups (producer code, test fakes) can call it without a dance
 * of their own.  Callers must not hold the producer queue's lock: this
 * takes the target CPU's run queue lock. */
bool sched_wake_task(struct task *t);
void idle_loop(void) __attribute__((noreturn));
struct task *task_alloc_slot(void);
void task_free_slot(struct task *t);
struct task *sched_create_idle(int cpu_id);

#ifdef __cplusplus
}
#endif
