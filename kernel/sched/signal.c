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

/* Signal delivery: default dispositions, user-installed handlers and the
 * sigreturn path that gets a process back to where it was interrupted.
 *
 * Disposition per signal (struct task):
 *   sig_handlers[sig] == NULL  -> SIG_DFL  (terminate / stop / ignore)
 *   sig_handlers[sig] == (void*)1 -> SIG_IGN
 *   anything else              -> user handler address
 */
#include <sys/sched.h>
#include <sys/cred.h>
#include <sys/protect.h>
#include <cpu.h>
#include <console.h>
#include <mm/mm.h>

/* Signals whose default disposition terminates the process.  Everything
 * else defaults to ignore
 * (SIGFPE/SIGBUS are raised straight to sys_exit by the CPU
 * exception path in isr.c, so they never reach this table). */
static bool sig_default_terminates(int sig)
{
    return sig == SIGINT || sig == SIGTERM || sig == SIGQUIT || sig == SIGILL ||
           sig == SIGABRT || sig == SIGSEGV || sig == SIGKILL;
}

/* True when `sig` is currently a no-op for task `t`: either the caller
 * installed SIG_IGN, or it still has the default ignore disposition.
 * SIGKILL / SIGSTOP can never be ignored. */
bool signal_ignored(struct task *t, int sig)
{
    if (!t || !t->sig || sig < 1 || sig >= _NSIG) return true;
    if (sig == SIGKILL || sig == SIGSTOP) return false;
    void *h = t->sig->handlers[sig];
    if (h == SIG_IGN) return true;
    if (h != SIG_DFL) return false; /* a real handler is never "ignored" */
    return !sig_default_terminates(sig);
}

/* Send signal `sig` to task `t`. */
void send_signal(struct task *t, int sig){
    /* Recheck after find_task's unlock window: the slot may have been
     * freed (waitpid on another CPU) or recycled. Writing signal bits
     * into a dead/reused task would signal the wrong process. */
    if (sig < 1 || sig >= _NSIG || !t) return;
    if (t->state == T_UNUSED) return;

    /* SIGKILL and SIGSTOP cannot be ignored/blocked */
    if (sig == SIGKILL) {
        t->signal_pending |= (1ULL << SIGKILL);
        /* Wake it so it can be killed.  A SLEEPING task would otherwise sit
         * in its wait forever, and a STOPPED one never returns to user space
         * on its own, so the SIGKILL just set would never be delivered: an
         * OOM victim that cannot die is no victim at all (kernel/mm/oom.c), and its
         * frames would stay held by a task nobody will ever run again. */
        if ((t->state == T_SLEEPING || t->state == T_STOPPED) &&
            !t->no_signal_wake) {
            t->state = T_RUNNABLE;
            runqueue_add(t);
        }
        return;
    }

    if (sig == SIGSTOP) {
        t->signal_pending |= (1ULL << SIGSTOP);
        if (t->state == T_SLEEPING && !t->no_signal_wake) {
            t->state = T_RUNNABLE;
            runqueue_add(t);
        }
        return;
    }

    /* SIGCONT must wake a stopped task, otherwise it stays off every
     * runqueue forever (STOPPED is not SLEEPING, so the generic wake
     * below would not catch it). */
    if (sig == SIGCONT) {
        t->signal_pending |= (1ULL << SIGCONT);
        if ((t->state == T_STOPPED || t->state == T_SLEEPING) &&
            !t->no_signal_wake) {
            t->state = T_RUNNABLE;
            runqueue_add(t);
        }
        return;
    }

    /* set pending bit */
    t->signal_pending |= (1ULL << sig);

    /* if task is sleeping, wake it up to deliver the signal */
    if (t->state == T_SLEEPING && !t->no_signal_wake) {
        t->state = T_RUNNABLE;
        runqueue_add(t);
    }
}

/* Process-directed delivery.  `t` names a thread group -- the leader a
 * kill() found -- and any thread in it that is not blocking `sig` may take
 * it.  The current thread is preferred, which is what makes `kill(getpid())`
 * behave like raise(); otherwise the group is walked in table order and the
 * first willing thread takes it, so one signal wakes one thread and never
 * the whole group.
 *
 * SIGKILL and SIGSTOP are the exception: they are answered by the GROUP, so
 * every live thread gets them.  Killing one thread of a group and leaving
 * its siblings running in the same address space is not what a caller that
 * said "kill <pid>" asked for.
 *
 * Synchronous faults do NOT come through here: pagefault/isr call
 * send_signal(current, SIGSEGV/...) so the signal hits the thread that
 * caused it and is never redirected to a sibling. */
void send_signal_group(struct task *t, int sig)
{
    if (!t || sig < 1 || sig >= _NSIG) return;
    u32 tgid = t->tgid ? t->tgid : t->pid;

    if (sig == SIGKILL || sig == SIGSTOP) {
        int i = 0;
        for (struct task *x = task_iter(&i); x; x = task_iter(&i))
            if (x->tgid == tgid && x->state != T_UNUSED && x->state != T_ZOMBIE)
                send_signal(x, sig);
        return;
    }

    struct task *pick = NULL;
    int i = 0;
    for (struct task *x = task_iter(&i); x; x = task_iter(&i)) {
        if (x->tgid != tgid || x->state == T_UNUSED || x->state == T_ZOMBIE) continue;
        if (x->sig_blocked & (1ULL << sig)) continue;
        if (x == current) {
            pick = x; /* the caller takes it: raise() semantics */
            break;
        }
        if (!pick) pick = x;
    }
    if (pick) {
        send_signal(pick, sig);
        return;
    }
    /* Every thread of the group has it blocked: keep it pending for the
     * group instead of dropping it.  The first thread to unblock claims it
     * in do_signal_check().  The bit is shared, so a second delivery of the
     * same signal coalesces exactly like a per-thread pending bit does. */
    if (t->sig) __atomic_fetch_or(&t->sig->pending, 1ULL << sig, __ATOMIC_RELAXED);
}

/* Machine code for the restorer the handler `ret`s into:
 *     mov eax, 20      ; SYS_sigreturn
 *     syscall
 *     ud2              ; must never fall through
 * Same nine bytes as the old `int 0x80` form -- 0F 05 is the two-byte
 * SYSCALL opcode where CD 80 was -- so nothing downstream has to know the
 * length changed.  The kernel takes it through entry_SYSCALL_64 like every
 * other user entry, and rcx/r11 the instruction kills never matter: the
 * sigreturn it performs restores the whole frame the interrupted context
 * left behind.  Every user page except code is NX, so this cannot be
 * written onto the stack any more: signal_map_restorer() puts it in a page
 * of its own, mapped execute-only-enough at USER_SIGRETURN_VA when the
 * address space is created. */
static const u8 sigreturn_code[] = {0xb8, 0x14, 0x00, 0x00, 0x00, 0x0f, 0x05, 0x0f, 0x0b};

/* Map the sigreturn restorer into `pml4`.  Called from the execve/spawn
 * paths; fork inherits the page through dup_user_aspace().
 * Returns LNXRM_ENOMEM when the frame or the mapping is not available: a
 * user program may well be the reason memory is short, and this
 * runs on a path that has a perfectly good error return to use. */
int signal_map_restorer(u64 pml4)
{
    if (vmm_translate_in(pml4, USER_SIGRETURN_VA)) return 0; /* already mapped */
    u64 pa = pmm_alloc();
    if (!pa) return LNXRM_ENOMEM;
    memset((void *)PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
    memcpy((void *)PHYS_TO_VIRT(pa), sigreturn_code, sizeof(sigreturn_code));
    /* RX: the handler jumps here, and nothing ever writes it again. */
    if (vmm_map_user(pml4, USER_SIGRETURN_VA, pa, false, true, true) < 0) {
        pmm_free(pa);
        return LNXRM_ENOMEM;
    }
    return 0;
}

/* Redirect `t`'s return-to-user frame at `handler`, keeping the frame it
 * was about to resume in t->saved_tf so SYS_sigreturn can put it back. */
static void deliver_handler(struct task *t, int sig, void *handler)
{
    struct intr_frame *f = t->tf;
    u64 sp;

    if (!f) return; /* no frame to redirect (not on a return-to-user path) */

    t->saved_tf = *f;
    t->sig_saved_blocked = t->sig_blocked;
    t->sig_in_handler = true;
    t->sig_blocked |= (1ULL << sig) | t->sig->masks[sig];

    /* Build the frame a `call` would have produced: a return address
     * pointing at the restorer page, with rsp % 16 == 8 on handler entry
     * as the SysV ABI requires. */
    sp = f->ussp;
    sp -= 64;                 /* keep clear of the live stack */
    sp &= ~15UL;              /* restorer return slot at a 16-byte boundary */
    /* Validate [sp-8, sp+8): the return slot written below sits at sp-8
     * (rsp % 16 == 8 on handler entry), which is NOT inside the aligned
     * 16 bytes at sp -- checking only those would leave the actual store
     * one page short of coverage.  Unmapped or read-only (CR0.WP) both
     * mean the frame cannot be built: kill like an overflowing stack. */
    if (!user_ptr_writable(sp - 8, 16))
        sys_exit(-SIGSEGV);   /* noreturn: like an overflowing stack */
    sp -= 8;
    { /* SMAP: the return slot lives on a user page */
        u64 ac = smap_enter();
        *(u64 *)sp = USER_SIGRETURN_VA;
        smap_leave(ac);
    }
    f->ussp = sp;
    f->rip = (u64)handler;
    f->rdi = (u64)sig;
    f->rflags |= 0x200;
}

/* Apply every pending signal that is deliverable right now.  Called on
 * the way back to user space (syscall return and IRQ return), i.e. with
 * t == current and t->tf pointing at the frame that is about to be
 * restored by iretq. */
void do_signal_check(struct task *t)
{
    if (!t || t->pid == 0) return;

    /* Claim process-directed signals this thread is willing to take.  A
     * signal that arrived while EVERY thread had it blocked lives in the
     * shared pending set (send_signal_group parks it there instead of
     * dropping it) -- that is what makes block/unblock behave like POSIX.
     * One bit, claimed atomically, so a group-wide signal wakes one thread
     * and not all of them. */
    if (t->sig && t->sig->pending) {
        u64 takeable = __atomic_load_n(&t->sig->pending, __ATOMIC_RELAXED) & ~t->sig_blocked;
        if (takeable) {
            int sig = __builtin_ctzll(takeable);
            u64 bit = 1ULL << sig;
            if (__atomic_fetch_and(&t->sig->pending, ~bit, __ATOMIC_RELAXED) & bit)
                t->signal_pending |= bit;
        }
    }

    if (!t->signal_pending) return;

    /* SIGSTOP: uncatchable and unblockable, park at a scheduling point */
    if (t->signal_pending & (1ULL << SIGSTOP)) {
        t->signal_pending &= ~(1ULL << SIGSTOP);
        t->state = T_STOPPED;
        /* Park immediately: schedule() will not requeue a STOPPED task.
         * send_signal(SIGCONT) puts it back on a runqueue later. */
        schedule();
        return;
    }

    /* SIGCONT: continue a stopped process */
    if (t->signal_pending & (1ULL << SIGCONT)) {
        void *h = t->sig->handlers[SIGCONT];
        if (h == SIG_DFL || h == SIG_IGN)
            t->signal_pending &= ~(1ULL << SIGCONT);
        if (t->state == T_STOPPED) {
            t->state = T_RUNNABLE;
            if (t != current) runqueue_add(t);
        }
        /* a user handler for SIGCONT falls through to the loop below */
    }

    for (int sig = 1; sig < _NSIG; sig++) {
        if (!(t->signal_pending & (1ULL << sig))) continue;
        /* Blocked signals keep their pending bit: they are delivered
         * after sigprocmask unblocks them, not dropped. */
        if (t->sig_blocked & (1ULL << sig)) continue;

        void *h = t->sig->handlers[sig];

        if (h == SIG_IGN || (h == SIG_DFL && !sig_default_terminates(sig))) {
            t->signal_pending &= ~(1ULL << sig);
            continue;
        }

        if (h != SIG_DFL) {
            /* user-installed handler */
            if (t != current || !t->tf) continue;
            /* One frame at a time: a second signal raised while a
             * handler is running stays pending until sigreturn. */
            if (t->sig_in_handler) continue;
            t->signal_pending &= ~(1ULL << sig);
            deliver_handler(t, sig, h);
            return;
        }

        /* default disposition: terminate */
        t->signal_pending &= ~(1ULL << sig);
        if (sig == SIGKILL) sys_exit(-SIGKILL);
        if (sig_default_terminates(sig)) sys_exit(-sig);
    }
}

/* ================= sigaction ================= */
long sys_sigaction(int sig, const struct lnxrm_sigaction *uact, struct lnxrm_sigaction *uold)
{
    struct lnxrm_sigaction kact;

    if (sig < 1 || sig >= _NSIG) return LNXRM_EINVAL;
    /* SIGKILL / SIGSTOP may not be caught or ignored (POSIX). */
    if (sig == SIGKILL || sig == SIGSTOP) return LNXRM_EINVAL;

    if (uold) {
        memset(&kact, 0, sizeof(kact));
        kact.sa_handler = current->sig->handlers[sig];
        kact.sa_mask = current->sig->masks[sig];
        if (copy_to_user(uold, &kact, sizeof(kact)) < 0) return LNXRM_EFAULT;
    }

    if (!uact) return 0;

    if (copy_from_user(&kact, uact, sizeof(kact)) < 0) return LNXRM_EFAULT;
    /* Reject a handler address that is neither a sentinel nor mapped
     * user code -- otherwise the next signal would iretq into nowhere. */
    if ((u64)kact.sa_handler > (u64)LNXRM_SIG_IGN &&
        !user_ptr_ok((u64)kact.sa_handler, 1))
        return LNXRM_EFAULT;

    current->sig->masks[sig] = kact.sa_mask & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
    current->sig->handlers[sig] = kact.sa_handler;
    return 0;
}

/* ================= sigprocmask ================= */
long sys_sigprocmask(int how, const u64 *uset, u64 *uold)
{
    u64 old = current->sig_blocked;
    u64 set;

    if (uold && copy_to_user(uold, &old, sizeof(old)) < 0) return LNXRM_EFAULT;
    if (!uset) return 0;

    if (copy_from_user(&set, uset, sizeof(set)) < 0) return LNXRM_EFAULT;
    /* SIGKILL / SIGSTOP are always deliverable. */
    set &= ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));

    switch (how) {
    case LNXRM_SIG_BLOCK: current->sig_blocked |= set; break;
    case LNXRM_SIG_UNBLOCK: current->sig_blocked &= ~set; break;
    case LNXRM_SIG_SETMASK: current->sig_blocked = set; break;
    default: return LNXRM_EINVAL;
    }
    return 0;
}

/* ================= sigreturn ================= */
long sys_sigreturn(void)
{
    struct task *t = current;
    struct intr_frame *f = t->tf;
    long rax;

    if (!t->sig_in_handler || !f) return LNXRM_EINVAL;

    /* The interrupted context lives in saved_tf.  Its rax is returned as
     * the syscall result because syscall_entry() writes `ret` back into
     * f->rax right after we return; every other field is copied over
     * directly. */
    rax = (long)t->saved_tf.rax;
    *f = t->saved_tf;
    t->sig_in_handler = false;
    t->sig_blocked = t->sig_saved_blocked;
    return rax;
}

/* ---- kill(pid, sig) ---- */
/* may `current` signal `t`? Two gates, in order:
 *  1. kxld protection: pid 1 and kxld tasks are untouchable -- EACCES
 *     for everyone, root included;
 *  2. the regular gate: same uid, or CAP_KILL.
 * A broadcast (pid == -1) never reaches this function: sys_kill refuses
 * it up front unless the caller holds CAP_KILL. */
static long kill_allowed(const struct task *t)
{
    if (kxld_protect_kill(t)) {
        /* a denial receipt, like the CR0.WP / SMEP / SMAP ones: without
         * it "kill 1 did nothing" is indistinguishable from "kill is
         * broken". */
        kprintf("[kxld] denied kill: pid %u -> pid %u\n",
                (unsigned)current->pid, (unsigned)t->pid);
        return LNXRM_EACCES;
    }
    if (cred_same_uid(&t->cred, &current->cred)) return 0;
    if (cred_capable(&current->cred, CAP_KILL)) return 0;
    kprintf("[kill] denied: pid %u (uid %u) -> pid %u (uid %u)\n",
            (unsigned)current->pid, (unsigned)current->cred.uid,
            (unsigned)t->pid, (unsigned)t->cred.uid);
    return LNXRM_EACCES;
}

static long sys_kill(int pid, int sig)
{
    if (sig < 0 || sig >= _NSIG) return LNXRM_EINVAL;

    /* `kill(-1,...)` is a broadcast, so it is a CAP_KILL
     * operation in its own right.  Without this a plain user's broadcast
     * is either a silent no-op (every target refused) or a way to
     * enumerate who else it may signal; the sig==0 probe asks the same
     * permission question and gets the same answer. */
    long broadcast = 0;
    if (pid == -1 && !cred_capable(&current->cred, CAP_KILL)) {
        kprintf("[cap] denied kill(-1): pid %u (uid %u) lacks CAP_KILL\n",
                (unsigned)current->pid, (unsigned)current->cred.uid);
        broadcast = LNXRM_EACCES;
    }

    /* kill(pid, 0) is the POSIX existence/permission probe: it never
     * delivers anything, so it must not fall through to send_signal()
     * (which silently drops sig == 0 and would report a fake success). */
    if (sig == 0) {
        if (pid > 0) {
            struct task *t = find_task(pid);
            if (!t) return LNXRM_ESRCH;
            return kill_allowed(t); /* probe checks permission too */
        }
        if (pid == -1) return broadcast; /* broadcast probe gated too */
        return LNXRM_EINVAL;
    }

    if (pid > 0) {
        /* send to specific process */
        struct task *t = find_task(pid);
        if (!t) return LNXRM_ESRCH; /* ESRCH */
        long err = kill_allowed(t);
        if (err) return err;
        /* A pid names a THREAD GROUP: the signal goes to whichever
         * thread of it can take it, not necessarily the leader -- and
         * SIGKILL takes the whole group. */
        send_signal_group(t, sig);
        return 0;
    } else if (pid == -1) {
        if (broadcast) return broadcast; /* no CAP_KILL, no broadcast */
        /* send to all processes we may signal: idles and half-built
         * forks drop out on pid==0, kxld/init targets on kill_allowed */
        int i = 0;
        for (struct task *t = task_iter(&i); t; t = task_iter(&i)) {
            if (t->pid == 0) continue;
            if (kill_allowed(t)) continue;
            send_signal(t, sig);
        }
        return 0;
    }
    return LNXRM_EINVAL;
}

long h_kill(struct intr_frame *f, u64 a3)
{ return sys_kill((int)f->rdi, (int)f->rsi); }
