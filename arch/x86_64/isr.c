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

/* Interrupt dispatch: exception reporting, IRQ routing, IPI dispatch. */
#include <cpu.h>
#include <sys/input.h>
#include <apic.h>
#include <sys/ps2.h> /* ps2_irq_pump() -- one locked 0x60 reader */
#include <io.h>
#include <console.h>
#include <sys/sched.h>
#include <sys/percpu.h>
#include <sys/spinlock.h>
#include <mm/pagefault.h>
#include <mm/mm.h>

/* ---- keyboard: IRQ1's stub ----
 *
 * The broker owns every 0x60 read.  ps2_irq_pump() takes at most one
 * non-AUX byte under ps2_lock, refuses while the ring3 driver is in its
 * claim window, and routes the byte to that module's dipc ring or to the
 * kernel decoder.  Keeping the read and the route in one critical section
 * is what stops IRQ1/IRQ12/release-drain from double-reading OBF or
 * reordering two scancodes across CPUs. */
/* kbd_info bookkeeping: keys the ring accepted vs. lost to a full ring,
 * and how many scancodes IRQ1 ever carried (the keyboard detector).
 * All monotonic, atomic, never reset. */
static volatile u32 in_pushed, in_dropped, kbd_scans;

void kbd_irq_handler(struct intr_frame *f)
{
    (void)f;
    if (ps2_irq_pump(LNXRM_PS2_KBD))
        __atomic_add_fetch(&kbd_scans, 1u, __ATOMIC_RELAXED);
}

/* ktest plumbing: one scancode byte down the exact decode path an IRQ1
 * byte takes (the state machine included: shift, capslock, the E0
 * prefix, break codes).  Deliberately *not* a bump of kbd_scans -- that
 * counter means "bytes the hardware carried" (the headless detector), and
 * injection is not hardware, exactly as kbd_inject 35 leaves it alone. */
void kbd_inject_scancode(u8 sc)
{
    kbd_process_sc(sc);
}

/* ---- serial COM1 receive ---- */
extern int lnxrm_uart_trygetc(void);
void serial_rx_handler(struct intr_frame *f)
{
    int c;
    while ((c = lnxrm_uart_trygetc()) >= 0) input_push((char)c);
}

/* ---- ring buffer for console input ---- */
#define INBUF_SZ 256
static volatile char inbuf[INBUF_SZ];
static volatile u32 in_r, in_w;

/* every task blocked in console_read, linked through each task's
 * con_next.  A single slot could only ever hold one reader -- a second arm()
 * threw the first waiter away, so it fell back on its 1-jiffy timeout instead
 * of waking on the key, and two looping readers kept overwriting each other.
 * con_lock guards the list: arm()/disarm() run in process context on any CPU
 * while input_push() runs in the UART ISR (hence irqsave -- see spinlock.h).
 * The lock, not a `volatile` head, is what orders access. */
static spinlock_t con_lock = SPINLOCK_INIT;
static struct task *con_waiters;

void console_waiter_arm(struct task *t)
{
    u64 flags;
    spin_lock_irqsave(&con_lock, &flags);
    t->con_next = con_waiters;
    con_waiters = t;
    spin_unlock_irqrestore(&con_lock, flags);
}

void console_waiter_disarm(struct task *t)
{
    u64 flags;
    spin_lock_irqsave(&con_lock, &flags);
    struct task **pp = &con_waiters;
    while (*pp) {
        if (*pp == t) {
            *pp = t->con_next;
            t->con_next = NULL;
            break;
        }
        pp = &(*pp)->con_next;
    }
    spin_unlock_irqrestore(&con_lock, flags);
}

void input_push(char c)
{
    if ((in_w + 1) % INBUF_SZ == in_r) {
        __atomic_add_fetch(&in_dropped, 1u, __ATOMIC_RELAXED);
        return;
    }
    inbuf[in_w] = c;
    __atomic_store_n(&in_w, (in_w + 1) % INBUF_SZ, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&in_pushed, 1u, __ATOMIC_RELAXED);

    /* wake *every* reader, not whoever held the single slot. Detach
     * the whole chain under the lock, then wake outside it so con_lock is
     * never held across runqueue_add().  The readers race for the byte; a
     * loser finds the queue empty, arms again and sleeps -- so the wait
     * never depends on a timeout. */
    u64 flags;
    spin_lock_irqsave(&con_lock, &flags);
    struct task *w = con_waiters;
    con_waiters = NULL;
    spin_unlock_irqrestore(&con_lock, flags);

    while (w) {
        struct task *next = w->con_next;
        w->con_next = NULL;
        /* A task that is still EXECUTING (cpu_id != -1) is inside
         * console_read's arm-then-recheck window: it has set T_SLEEPING
         * but has not switched away yet.  Enqueueing it now would let a
         * second CPU run it while its kernel stack is still live on the
         * first -- the double-run runqueue_add's contract forbids.  The
         * byte is already in the ring, so that task's own recheck (or its
         * 1-jiffy timeout) sees it; only a sleeper that has genuinely
         * switched away (cpu_id == -1) is woken here. */
        if (w->state == T_SLEEPING && w->cpu_id == (u32)-1) {
            w->state = T_RUNNABLE;
            runqueue_add(w);
        }
        w = next;
    }
}

int input_pop(void)
{
    u32 r = __atomic_load_n(&in_r, __ATOMIC_SEQ_CST);
    if (r == in_w) return LNXRM_EFAIL;
    int c = (u8)inbuf[r]; /* 0..255: a 0xff key must never read as "empty" */
    __atomic_store_n(&in_r, (r + 1) % INBUF_SZ, __ATOMIC_SEQ_CST);
    return c;
}

/* kbd_get 34: one pending key, non-blocking. */
long kbd_get_byte(void)
{
    long c = input_pop();
    return c == LNXRM_EFAIL ? LNXRM_EAGAIN : c;
}

/* kbd_inject 35: run bytes through the same input_push() a keystroke
 * would -- waiters wake, the ring is the only consumer-visible effect --
 * and answer how many were accepted (ring-full drops are honest). */
long kbd_inject_bytes(const char *kbuf, u32 len)
{
    u32 d0 = __atomic_load_n(&in_dropped, __ATOMIC_RELAXED);
    for (u32 i = 0; i < len; i++) input_push(kbuf[i]);
    u32 d1 = __atomic_load_n(&in_dropped, __ATOMIC_RELAXED);
    return (long)len - (long)(d1 - d0);
}

/* kbd_info 36: counters snapshot.  in_r/in_w are seq_cst singles like the
 * ISR writers; a concurrent SMP inject may skew this by one key, which a
 * stats read is allowed to be. */
void kbd_stats(struct lnxrm_kbd_info *k)
{
    u32 r = __atomic_load_n(&in_r, __ATOMIC_SEQ_CST);
    u32 w = __atomic_load_n(&in_w, __ATOMIC_SEQ_CST);
    if (!k) return;
    k->capacity = INBUF_SZ - 1;
    k->pending = (w - r) % INBUF_SZ;
    k->pushed_total = __atomic_load_n(&in_pushed, __ATOMIC_RELAXED);
    k->dropped = __atomic_load_n(&in_dropped, __ATOMIC_RELAXED);
    k->ps2_scans = __atomic_load_n(&kbd_scans, __ATOMIC_RELAXED);
    k->reserved[0] = k->reserved[1] = k->reserved[2] = 0;
}

u32 kbd_pending(void)
{
    return (u32)((__atomic_load_n(&in_w, __ATOMIC_SEQ_CST) -
                  __atomic_load_n(&in_r, __ATOMIC_SEQ_CST)) % INBUF_SZ);
}

/* ---- central dispatch ---- */
/* Per-vector interrupt counts (/proc/interrupts, /proc/stat intr line).
 * Bumped with one locked add per entry, which is also what makes the count
 * correct when two CPUs take the same vector concurrently. */
u64 irq_counts[256];
u64 irq_cpu_counts[MAX_CPUS][256];

u64 irq_cpu_total(u32 vector)
{
    u64 n = 0;
    if (vector >= 256) return 0;
    for (u32 c = 0; c < MAX_CPUS; c++)
        n += __atomic_load_n(&irq_cpu_counts[c][vector], __ATOMIC_RELAXED);
    return n;
}

static const char *exc_names[32] = {
    "#DE", "#DB", "NMI", "#BP", "#OF", "#BR", "#UD", "#NM", "#DF", "?9",  "#TS",
    "#NP", "#SS", "#GP", "#PF", "?15", "#MF", "#AC", "#MC", "#XM", "#VE", "?21",
    "?22", "?23", "?24", "?25", "?26", "?27", "?28", "?29", "?30", "?31",
};

extern void ipi_dispatch(u32 vector);

/* ---- IPI vectors (0xF0..0xF3) ---- */
static bool handle_ipi(struct intr_frame *f)
{
    if (f->intno < 0xF0 || f->intno > 0xF3) return false;
    ipi_dispatch((u32)f->intno);
    apic_eoi();
    /* Reschedule IPI (runqueue_add on this CPU) must preempt a
     * returning-to-user task; without this, APs have no PIT and would only
     * schedule when the current task voluntarily blocks. */
    if (current && (f->cs & 3) == 3) sched_maybe_preempt(f);
    return true;
}

static u64 cr2_read(void)
{
    u64 v;
    __asm__ volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

/* ---- #PF page-table diagnostics ----
 * The report wants the same four-slot walk twice: once BEFORE anything is
 * printed (kprintf costs serial milliseconds and any CPU can write memory
 * in that window, so the first pass is the closest thing to the fault
 * moment) and once after, so the two lines can be compared.  Both passes
 * keep the table pointer of every level, not just the entry, so "read it
 * again" reads through the snapshot's own pointers rather than through
 * whatever the root points at now. */
struct pf_walk {
    u64 idx[4];  /* slot at pml4 / pdp / pd / pt */
    u64 e[4];    /* entry read there -- 0 when the level above was absent */
    u64 *tbl[4]; /* table read there -- tbl[0] is the pml4 itself */
};

static struct pf_walk pf_walk(u64 root, u64 va)
{
    struct pf_walk w = {0};
    w.tbl[0] = (u64 *)PHYS_TO_VIRT(root);
    w.idx[0] = (va >> 39) & 511;
    w.idx[1] = (va >> 30) & 511;
    w.idx[2] = (va >> 21) & 511;
    w.idx[3] = (va >> 12) & 511;
    w.e[0] = w.tbl[0][w.idx[0]];
    for (int lvl = 1; lvl < 4; lvl++) {
        if (!(w.e[lvl - 1] & 1)) break; /* absent: this slot stays 0 */
        w.tbl[lvl] = (u64 *)PHYS_TO_VIRT(w.e[lvl - 1] & ~0xfffUL);
        w.e[lvl] = w.tbl[lvl][w.idx[lvl]];
    }
    return w;
}

/* One slot re-read after the snapshot line, through the table the
 * snapshot captured.  Level 0 is read unconditionally -- it is the pml4
 * itself, which has no level above it to gate on. */
static u64 pf_slot_again(const struct pf_walk *w, int lvl)
{
    if (lvl == 0) return w->tbl[0][w->idx[0]];
    return w->e[lvl] ? w->tbl[lvl][w->idx[lvl]] : 0;
}

/* How much of a leaf page is alive: a wholesale zeroing means the frame
 * was repurposed (double alloc / memset), a lone zero entry means a
 * precise unmap hit it. */
static int pf_leaf_alive(const u64 *l1)
{
    int alive = 0;
    for (int i = 0; i < 512; i++) alive += !!(l1[i] & 1);
    return alive;
}

/* `pfx` labels whose root this walk came from: "" for current->mm->pml4 (the
 * shape the log has always had) and "cr3 " for the table the CPU is
 * actually paging with, printed alongside it on a desync. */
static void pf_walk_print(const struct pf_walk *w, const char *pfx)
{
    static const char *lvl_name[4] = {"pml4", "pdp", "pd", "pt"};
    for (int lvl = 0; lvl < 4; lvl++) {
        if (lvl && !(w->e[lvl - 1] & 1)) break; /* never reached: stop */
        kprintf("[exception] walk %s%s[%u]=%p\n", pfx, lvl_name[lvl],
                (unsigned)w->idx[lvl], (void *)w->e[lvl]);
        if (lvl == 3) /* leaf page: how much of it survived */
            kprintf("[exception] %sL1@%p alive=%d/512\n", pfx,
                    (void *)PHYS_TO_VIRT(w->e[2] & ~0xfffUL),
                    pf_leaf_alive(w->tbl[3]));
    }
}

/* Decode the #PF error code so a WP/SMAP regression is readable straight
 * from the log: P=1+W=1+U=0 is a ring-0 store to a read-only page OR a
 * SMAP violation -- identical error codes.  Tell them apart: f->rflags is
 * the hardware-pushed pre-clac value, so AC=1 means a STAC window was
 * open (SMAP disarmed -> must be WP); AC=0 plus a user-space cr2 means
 * the store/load had no window at all -> SMAP (or WP against a RO page). */
static void pf_error_print(struct intr_frame *f, u64 cr2)
{
    kprintf("[exception] #PF %s%s%s%s%s\n",
            (f->err & 1) ? "protection" : "not-present",
            (f->err & 2) ? ", write" : ", read",
            (f->err & 4) ? ", user" : ", supervisor",
            (f->err & 8) ? ", reserved-bit" : "",
            (f->err & 16) ? ", instr-fetch" : "");
    if ((f->err & 7) != 3) return;

    if (f->rflags & (1UL << 18))
        kprintf("[exception] ring-0 store to a read-only page (CR0.WP, "
                "AC=1 so SMAP was open)\n");
    else if (cr2 >= USER_BASE && cr2 <= USER_MAX_VMA)
        kprintf("[exception] supervisor %s to a user page with AC=0: "
                "missing STAC window (SMAP) or store to a RO user page "
                "(CR0.WP)\n",
                (f->err & 2) ? "store" : "load");
    else
        kprintf("[exception] ring-0 store to a read-only page "
                "(CR0.WP)\n");
}

/* The table state itself, read twice with the serial traffic in between
 * so a printout can be compared line by line, plus the hardware state
 * around the walk (PCID leftovers, cache mode).  Diagnostic only: nothing
 * here decides what the fault does. */
static void pf_tables_dump(u64 cr2)
{
    if (!current) return;

    u64 cr3 = 0;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));

    /* BOTH roots, walked at the same instant: the task's own table and the
     * one the CPU is really paging with.  Walking only current->mm->pml4 would
     * print "present" (from this walk) and "not-present" (from the
     * hardware) for the same address on a CR3 desync -- the walk that
     * matters would never be shown. */
    struct pf_walk snap = pf_walk(current->mm->pml4, cr2);
    struct pf_walk csnap = pf_walk(cr3, cr2);
    kprintf("[exception] snapshot cr3=%p match=%d pml4[e]: %p %p %p %p\n",
            (void *)cr3, (int)(cr3 == current->mm->pml4), (void *)snap.e[0],
            (void *)snap.e[1], (void *)snap.e[2], (void *)snap.e[3]);

    __asm__ volatile("mfence" ::: "memory");
    kprintf("[exception] live-now gfns: %p %p %p %p\n",
            (void *)pf_slot_again(&snap, 0), (void *)pf_slot_again(&snap, 1),
            (void *)pf_slot_again(&snap, 2), (void *)pf_slot_again(&snap, 3));
    kprintf("[exception] cr3=%p current->mm->pml4=%p%s\n", (void *)cr3,
            (void *)current->mm->pml4,
            cr3 == current->mm->pml4 ? " (match)" : " (*MISMATCH*)");

    /* The walk again, live, through the same high-half alias the C
     * walkers use (a raw low-half read is the identity alias, which is not
     * a guarantee of what the C walk actually reads). */
    struct pf_walk now = pf_walk(current->mm->pml4, cr2);
    pf_walk_print(&now, "");
    kprintf("[exception] vmm_translate_in=%p\n",
            (void *)vmm_translate_in(current->mm->pml4, cr2));

    if (cr3 != current->mm->pml4) {
        /* The table the hardware actually used, plus who owns it.  A named
         * owner = paging with another task's live tables; NONE = no live
         * task claims that root, i.e. it was destroyed (execve frees the
         * old pml4) and the frame has been recycled -- the CPU is walking
         * garbage and every answer below this line describes the wrong
         * table. */
        pf_walk_print(&csnap, "cr3 ");
        kprintf("[exception] vmm_translate_in(cr3)=%p\n",
                (void *)vmm_translate_in(cr3, cr2));
        struct task *owner = task_find_by_pml4(cr3);
        if (owner)
            kprintf("[exception] cr3 owner: pid=%u name=%s state=%d%s\n",
                    owner->pid, owner->name, (int)owner->state,
                    owner == current ? " (=current)" : "");
        else
            kprintf("[exception] cr3 owner: NONE -- root %p belongs to no "
                    "live task (destroyed / recycled)\n", (void *)cr3);
    }

    u64 cr0 = 0, cr4 = 0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    kprintf("[exception] cr3.low=%#lx cr0=%p (CD=%d NW=%d) cr4=%p "
            "(PCIDE=%d SMAP=%d PSE=%d PAE=%d)\n",
            (unsigned long)(cr3 & 0xfff), (void *)cr0,
            (int)(!!(cr0 & (1UL << 30))), (int)(!!(cr0 & (1UL << 29))),
            (void *)cr4, (int)(!!(cr4 & (1UL << 17))),
            (int)(!!(cr4 & (1UL << 21))), (int)(!!(cr4 & (1UL << 4))),
            (int)(!!(cr4 & (1UL << 5))));

    if (!(now.e[2] & 1)) return;
    /* The same L1 read through BOTH mappings of the frame: WB alias vs
     * the boot identity map.  A disagreement means the CPU is serving one
     * of them a stale cache line.  Then a WBINVD and one re-read says
     * which side is the truth. */
    u64 pa1 = now.e[2] & ~0xfffUL;
    volatile u64 *via_alias = (volatile u64 *)PHYS_TO_VIRT(pa1 + now.idx[3] * 8);
    volatile u64 *via_low = (volatile u64 *)(pa1 + now.idx[3] * 8);
    u64 a1 = *via_alias, l1 = *via_low;
    __asm__ volatile("wbinvd" ::: "memory");
    u64 a2 = *via_alias;
    kprintf("[exception] leaf pa=%p pt[%u]: alias=%p low=%p; "
            "after wbinvd alias=%p\n",
            (void *)pa1, (unsigned)now.idx[3], (void *)a1, (void *)l1,
            (void *)a2);
}

/* Everything an exception prints, in the order the log has always had it:
 * header, #PF decode, #PF tables, the task, and -- for a #UD -- the bytes
 * the CPU actually decoded from.  The last one is what tells "the text is
 * bad" from "control was transferred there (bad frame, wild jump)" in a
 * single line. */
static void exception_report(struct intr_frame *f, u64 cr2)
{
    kprintf("\n[exception] %s (%d) err=%#lx rip=%#lx rsp=%#lx cr2=%#lx\n",
            exc_names[f->intno & 31], (int)f->intno, f->err, f->rip, f->ussp,
            cr2);
    if (f->intno == 14) {
        pf_error_print(f, cr2);
        pf_tables_dump(cr2);
    }
    if (current)
        kprintf("[exception] task pid=%u name=%s cs=%#lx ss=%#lx\n",
                current->pid, current->name, f->cs, f->usss);

    if (f->intno == 6) {
        unsigned char b[8];
        if (copy_from_user(b, (const void *)f->rip, sizeof b) != 0) return;
        kprintf("[exception] text@rip:");
        for (unsigned i = 0; i < sizeof b; i++) kprintf(" %02x", b[i]);
        kprintf("\n");
    }
}

/* A fault from user mode must kill the offending process, not panic the
 * whole kernel (this is what SIGSEGV/SIGILL/... are for).  Returns true
 * when the frame was redirected into a handler -- the caller iretq's back
 * to user mode and runs it there; false means "not a user-mode fault",
 * after which the only thing left to do is panic.  sys_exit() is noreturn,
 * so every path that kills falls out of the bottom of this function. */
static bool fault_to_signal(struct intr_frame *f)
{
    if (!current || (f->cs & 3) != 3) return false;

    int sig = SIGSEGV;
    if (f->intno == 0 || f->intno == 16)
        sig = SIGFPE;
    else if (f->intno == 6)
        sig = SIGILL;
    else if (f->intno == 7 || f->intno == 17)
        sig = SIGBUS;
    kprintf("[exception] user fault -> sig %d pid=%u\n", sig, current->pid);

    /* A handler installed with sigaction() must win over the default
     * disposition, otherwise SIGSEGV/SIGILL/SIGFPE are uncatchable and
     * sigaction() is a lie.  Redirect to the handler the same way any
     * other deliverable signal does.  sig_in_handler keeps a fault inside
     * the handler from recursing forever: the second one kills it. */
    void *h = current->sig->handlers[sig];
    bool catchable = h != SIG_DFL && h != SIG_IGN && !current->sig_in_handler &&
                     !(current->sig_blocked & (1ULL << sig));
    /* sigreturn puts rip back on the faulting instruction.  If it faults
     * again at the very same RIP the handler did not fix the problem, so
     * kill instead of looping forever. */
    if (!catchable || current->sig_fault_rip == f->rip) sys_exit(-sig);

    current->sig_fault_rip = f->rip;
    current->tf = f;
    send_signal(current, sig);
    do_signal_check(current); /* redirects f->rip/ussp */
    return true;
}

static void kernel_context_dump(struct intr_frame *f)
{
    u64 gs_rd = rdmsr(0xC0000101);
    struct cpu_info *ci = this_cpu_data();
    kprintf("[exception] GS_MSR=%p this_cpu_data=%p\n", gs_rd, (void *)ci);

    u64 *sp = (u64 *)f;
    kprintf("[stack]");
    for (int q = 22; q < 44; q++) kprintf(" %lx", sp[q]);
    kprintf("\n");
}

/* ---- hardware interrupt path ---- */
static void irq_path(struct intr_frame *f)
{
    int irq = f->intno - 32;
    /* current->tf is the frame this task will iretq THROUGH to get back to
     * user mode -- sys_fork() copies it, sys_execve() rewrites its rip/ussp,
     * signal.c() redirects it (see the contract at signal.c:159).  An IRQ
     * that arrived in ring 0 pushed a frame that is discarded on the way
     * back INTO the kernel, so publishing it here hands those callers a
     * frame nobody returns through. made the HBA interrupt-driven,
     * which put an IRQ inside exactly the syscall that matters:
     * sys_execve() then wrote {rip=entry, ussp=sp} into the dead IRQ
     * frame, the live syscall frame kept /bin/init's "int 0x80" return
     * address, and iretq re-entered that address in the address space
     * execve had just installed -- /bin/sh died with #UD at a rip that was
     * not even an instruction boundary in its own text.  Only a user-mode
     * frame IS that frame, so only one is published. */
    if (current && current->pid != 0 && (f->cs & 3) == 3) current->tf = f;

    if (irq >= 0 && irq < 16) {
        /* EOI BEFORE the handler: handlers such as the PIT tick may call
         * schedule() and switch away; a delayed EOI would leave the LAPIC
         * ISR bit set and stall this vector until the interrupted task
         * resumes (losing ticks / hanging idle's hlt). */
        apic_eoi();
        irq_handler_t h = irq_get_handler(irq);
        if (h) h(f);
    } else {
        kprintf("stray vector %d\n", (int)f->intno);
    }

    /* deliver pending signals on every return path to user mode */
    if (current && (f->cs & 3) == 3) do_signal_check(current);
}

void isr_common(struct intr_frame *f)
{
    if (f->intno < 256) {
        __atomic_fetch_add(&irq_counts[f->intno], 1, __ATOMIC_RELAXED);
        struct cpu_info *ci = this_cpu_data();
        if (ci && ci->id < MAX_CPUS)
            __atomic_fetch_add(&irq_cpu_counts[ci->id][f->intno], 1,
                               __ATOMIC_RELAXED);
    }

    /* Ring-0 entry: drop EFLAGS.AC unconditionally (when SMAP exists).
     * Userspace owns AC and may have set it with POPF; entering the kernel
     * with AC=1 would let the very next user-page access bypass SMAP.
     * Hardware preserves AC across the iretq back (the frame carries the
     * user's original flags), so userspace loses nothing.  CLAC #UDs while
     * CR4.SMAP=0, hence the gate. */
    if (g_smap) __asm__ volatile("clac" ::: "memory");

    if (handle_ipi(f)) return;

    if (f->intno < 32) {
        u64 cr2 = 0;
        if (f->intno == 14) {
            cr2 = cr2_read();
            /* try to RESOLVE the fault (lazy stack growth) before
             * reporting or killing.  Only a user-mode fault is a
             * candidate; a kernel #PF (a bug) or an unfixable fault falls
             * through to the safe report+kill below.  A fixed fault is
             * silent -- iretq simply retries the instruction, now that
             * the page exists. */
            if ((f->cs & 3) == 3 && page_fault_try_fix(f, cr2)) return;
            /* A ring-0 store through copy_to_user() can meet a page that a
             * sibling thread re-COW'd (fork write-protects every writable
             * page) AFTER user_ptr_writable() cleared it.  That store is a
             * legitimate write to this task's own memory, so break the COW
             * and retry instead of dying -- the same fix the ring-3 path
             * makes.  Only a present, read-only, supervisor WRITE inside
             * user space qualifies; anything else is still a kernel bug. */
            if ((f->cs & 3) != 3 && (f->err & 3) == 3 && current &&
                vmm_is_user_range(cr2, cr2 + 1)) {
                u64 pg = cr2 & ~4095ULL;
                if (page_cow_break(current, pg) &&
                    vmm_writable_in(current->mm->pml4, pg))
                    return;
            }
        }
        exception_report(f, cr2);
        if (fault_to_signal(f)) return; /* -> POPALL; iretq into handler */
        kernel_context_dump(f);
        panic("unrecoverable exception");
    }

    irq_path(f);
}
