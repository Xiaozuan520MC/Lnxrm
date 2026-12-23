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

#include <sys/sched.h>
#include <sys/cred.h>
#include <sys/protect.h>
#include <cpu.h>
#include <console.h>
#include <mm/mm.h>

static bool sig_default_terminates(int sig)
{
    return sig == SIGINT || sig == SIGTERM || sig == SIGQUIT || sig == SIGILL ||
           sig == SIGABRT || sig == SIGSEGV || sig == SIGKILL;
}

bool signal_ignored(struct task *t, int sig)
{
    if (!t || !t->sig || sig < 1 || sig >= _NSIG) return true;
    if (sig == SIGKILL || sig == SIGSTOP) return false;
    void *h = t->sig->handlers[sig];
    if (h == SIG_IGN) return true;
    if (h != SIG_DFL) return false; /* a real handler is never "ignored" */
    return !sig_default_terminates(sig);
}

void send_signal(struct task *t, int sig){
    if (sig < 1 || sig >= _NSIG || !t) return;
    if (t->state == T_UNUSED) return;

    /* SIGKILL and SIGSTOP cannot be ignored/blocked */
    if (sig == SIGKILL) {
        t->signal_pending |= (1ULL << SIGKILL);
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

    if (sig == SIGCONT) {
        t->signal_pending |= (1ULL << SIGCONT);
        if ((t->state == T_STOPPED || t->state == T_SLEEPING) &&
            !t->no_signal_wake) {
            t->state = T_RUNNABLE;
            runqueue_add(t);
        }
        return;
    }

    t->signal_pending |= (1ULL << sig);

    if (t->state == T_SLEEPING && !t->no_signal_wake) {
        t->state = T_RUNNABLE;
        runqueue_add(t);
    }
}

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
    if (t->sig) __atomic_fetch_or(&t->sig->pending, 1ULL << sig, __ATOMIC_RELAXED);
}

static const u8 sigreturn_code[] = {0xb8, 0x14, 0x00, 0x00, 0x00, 0x0f, 0x05, 0x0f, 0x0b};

int signal_map_restorer(u64 pml4)
{
    if (vmm_translate_in(pml4, USER_SIGRETURN_VA)) return 0; /* already mapped */
    u64 pa = pmm_alloc();
    if (!pa) return LNXRM_ENOMEM;
    memset((void *)PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
    memcpy((void *)PHYS_TO_VIRT(pa), sigreturn_code, sizeof(sigreturn_code));
    if (vmm_map_user(pml4, USER_SIGRETURN_VA, pa, false, true, true) < 0) {
        pmm_free(pa);
        return LNXRM_ENOMEM;
    }
    return 0;
}

static void deliver_handler(struct task *t, int sig, void *handler)
{
    struct intr_frame *f = t->tf;
    u64 sp;

    if (!f) return; /* no frame to redirect (not on a return-to-user path) */

    t->saved_tf = *f;
    t->sig_saved_blocked = t->sig_blocked;
    t->sig_in_handler = true;
    t->sig_blocked |= (1ULL << sig) | t->sig->masks[sig];

    sp = f->ussp;
    sp -= 64;                 /* keep clear of the live stack */
    sp &= ~15UL;              /* restorer return slot at a 16-byte boundary */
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

void do_signal_check(struct task *t)
{
    if (!t || t->pid == 0) return;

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
        schedule();
        return;
    }

    if (t->signal_pending & (1ULL << SIGCONT)) {
        void *h = t->sig->handlers[SIGCONT];
        if (h == SIG_DFL || h == SIG_IGN)
            t->signal_pending &= ~(1ULL << SIGCONT);
        if (t->state == T_STOPPED) {
            t->state = T_RUNNABLE;
            if (t != current) runqueue_add(t);
        }
    }

    for (int sig = 1; sig < _NSIG; sig++) {
        if (!(t->signal_pending & (1ULL << sig))) continue;
        if (t->sig_blocked & (1ULL << sig)) continue;

        void *h = t->sig->handlers[sig];

        if (h == SIG_IGN || (h == SIG_DFL && !sig_default_terminates(sig))) {
            t->signal_pending &= ~(1ULL << sig);
            continue;
        }

        if (h != SIG_DFL) {
            if (t != current || !t->tf) continue;
            if (t->sig_in_handler) continue;
            t->signal_pending &= ~(1ULL << sig);
            deliver_handler(t, sig, h);
            return;
        }

        t->signal_pending &= ~(1ULL << sig);
        if (sig == SIGKILL) sys_exit(-SIGKILL);
        if (sig_default_terminates(sig)) sys_exit(-sig);
    }
}

long sys_sigaction(int sig, const struct lnxrm_sigaction *uact, struct lnxrm_sigaction *uold)
{
    struct lnxrm_sigaction kact;

    if (sig < 1 || sig >= _NSIG) return LNXRM_EINVAL;
    if (sig == SIGKILL || sig == SIGSTOP) return LNXRM_EINVAL;

    if (uold) {
        memset(&kact, 0, sizeof(kact));
        kact.sa_handler = current->sig->handlers[sig];
        kact.sa_mask = current->sig->masks[sig];
        if (copy_to_user(uold, &kact, sizeof(kact)) < 0) return LNXRM_EFAULT;
    }

    if (!uact) return 0;

    if (copy_from_user(&kact, uact, sizeof(kact)) < 0) return LNXRM_EFAULT;
    if ((u64)kact.sa_handler > (u64)LNXRM_SIG_IGN &&
        !user_ptr_ok((u64)kact.sa_handler, 1))
        return LNXRM_EFAULT;

    current->sig->masks[sig] = kact.sa_mask & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
    current->sig->handlers[sig] = kact.sa_handler;
    return 0;
}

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

long sys_sigreturn(void)
{
    struct task *t = current;
    struct intr_frame *f = t->tf;
    long rax;

    if (!t->sig_in_handler || !f) return LNXRM_EINVAL;

    rax = (long)t->saved_tf.rax;
    *f = t->saved_tf;
    t->sig_in_handler = false;
    t->sig_blocked = t->sig_saved_blocked;
    return rax;
}

static long kill_allowed(const struct task *t)
{
    if (kxld_protect_kill(t)) {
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

    long broadcast = 0;
    if (pid == -1 && !cred_capable(&current->cred, CAP_KILL)) {
        kprintf("[cap] denied kill(-1): pid %u (uid %u) lacks CAP_KILL\n",
                (unsigned)current->pid, (unsigned)current->cred.uid);
        broadcast = LNXRM_EACCES;
    }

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
        struct task *t = find_task(pid);
        if (!t) return LNXRM_ESRCH; /* ESRCH */
        long err = kill_allowed(t);
        if (err) return err;
        send_signal_group(t, sig);
        return 0;
    } else if (pid == -1) {
        if (broadcast) return broadcast; /* no CAP_KILL, no broadcast */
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
