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
#include <mm/vma.h>

/* ---- keyboard: IRQ1's stub */
static volatile u32 in_pushed, in_dropped, kbd_scans;

void kbd_irq_handler(struct intr_frame *f)
{
    (void)f;
    if (ps2_irq_pump(LNXRM_PS2_KBD))
        __atomic_add_fetch(&kbd_scans, 1u, __ATOMIC_RELAXED);
}

void kbd_inject_scancode(u8 sc)
{
    kbd_process_sc(sc);
}

extern int lnxrm_uart_trygetc(void);
void serial_rx_handler(struct intr_frame *f)
{
    int c;
    while ((c = lnxrm_uart_trygetc()) >= 0) input_push((char)c);
}

#define INBUF_SZ 256
static volatile char inbuf[INBUF_SZ];
static volatile u32 in_r, in_w;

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

    u64 flags;
    spin_lock_irqsave(&con_lock, &flags);
    struct task *w = con_waiters;
    con_waiters = NULL;
    spin_unlock_irqrestore(&con_lock, flags);

    while (w) {
        struct task *next = w->con_next;
        w->con_next = NULL;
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

long kbd_inject_bytes(const char *kbuf, u32 len)
{
    u32 d0 = __atomic_load_n(&in_dropped, __ATOMIC_RELAXED);
    for (u32 i = 0; i < len; i++) input_push(kbuf[i]);
    u32 d1 = __atomic_load_n(&in_dropped, __ATOMIC_RELAXED);
    return (long)len - (long)(d1 - d0);
}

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

static bool handle_ipi(struct intr_frame *f)
{
    if (f->intno < 0xF0 || f->intno > 0xF3) return false;
    ipi_dispatch((u32)f->intno);
    apic_eoi();
    if (current) sched_maybe_preempt(f);
    return true;
}

static u64 cr2_read(void)
{
    u64 v;
    __asm__ volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

/* ---- #PF page-table diagnostics */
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

static u64 pf_slot_again(const struct pf_walk *w, int lvl)
{
    if (lvl == 0) return w->tbl[0][w->idx[0]];
    return w->e[lvl] ? w->tbl[lvl][w->idx[lvl]] : 0;
}

static int pf_leaf_alive(const u64 *l1)
{
    int alive = 0;
    for (int i = 0; i < 512; i++) alive += !!(l1[i] & 1);
    return alive;
}

/* A protection fault is decided by the weakest level: print U/W/NX per level. */
static void pf_walk_print(const struct pf_walk *w, const char *pfx, u32 cpu, u32 pid)
{
    static const char *lvl_name[4] = {"pml4", "pdp", "pd", "pt"};
    for (int lvl = 0; lvl < 4; lvl++) {
        if (lvl && !(w->e[lvl - 1] & 1)) break; /* never reached: stop */
        kprintf_unlocked("[pf c%u p%u] %s%s[%u]=%#lx U%u W%u N%u\n", cpu, pid, pfx,
                         lvl_name[lvl], (unsigned)w->idx[lvl],
                         (unsigned long)w->e[lvl], (unsigned)!!(w->e[lvl] & PG_U),
                         (unsigned)!!(w->e[lvl] & PG_W),
                         (unsigned)!!(w->e[lvl] & PG_NX));
        if (lvl == 3) /* leaf table: how much of it survived */
            kprintf_unlocked("[pf c%u p%u] %sL1=%#lx alive=%d/512\n", cpu, pid, pfx,
                             (unsigned long)(w->e[2] & ~0xfffUL),
                             pf_leaf_alive(w->tbl[3]));
    }
}

static void pf_error_print(const struct intr_frame *f, u64 cr2, u32 cpu, u32 pid)
{
    kprintf_unlocked("[pf c%u p%u] %s%s%s%s%s\n", cpu, pid,
                     (f->err & 1) ? "protection" : "not-present",
                     (f->err & 2) ? ", write" : ", read",
                     (f->err & 4) ? ", user" : ", supervisor",
                     (f->err & 8) ? ", reserved-bit" : "",
                     (f->err & 16) ? ", instr-fetch" : "");
    if ((f->err & 7) != 3) return;

    if (f->rflags & (1UL << 18))
        kprintf_unlocked("[pf] ring-0 store to a RO page (CR0.WP, AC=1)\n");
    else if (cr2 >= USER_BASE && cr2 <= USER_MAX_VMA)
        kprintf_unlocked("[pf] ring-0 %s to a user page with AC=0 "
                         "(SMAP) or to a RO page (CR0.WP)\n",
                         (f->err & 2) ? "store" : "load");
    else
        kprintf_unlocked("[pf] ring-0 store to a read-only page (CR0.WP)\n");
}

/* what the mm thinks cr2 should be -- gathered before print_lock is taken */
struct pf_hint {
    bool has;
    u64 start, end;
    u32 prot;
    bool file;
};

static struct pf_hint pf_hint_get(u64 cr2)
{
    struct pf_hint h = {0};
    struct vma *v = current ? vma_find(current, cr2) : NULL;
    if (!v) return h;
    h.has = true;
    h.start = v->start;
    h.end = v->end;
    h.prot = v->prot;
    h.file = v->file != NULL;
    return h;
}

static void pf_tables_dump(u64 cr2, u64 err, const struct pf_hint *h)
{
    if (!current) return;

    u32 cpu = 0;
    struct cpu_info *ci = this_cpu_data();
    if (ci) cpu = ci->id;
    u32 pid = current->pid;

    u64 cr3 = 0;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    u64 cr3_root = cr3 & ~0xfffULL; /* low 12 bits are the PCID tag */
    struct task *owner =
        (cr3_root != current->mm->pml4) ? task_find_by_pml4(cr3_root) : NULL;

    kprintf_unlocked("[pf c%u p%u] err=%#lx cr2=%#lx cr3=%#lx mm=%#lx match=%d\n",
                     cpu, pid, err, (unsigned long)cr2, (unsigned long)cr3,
                     (unsigned long)current->mm->pml4,
                     (int)(cr3_root == current->mm->pml4));

    struct pf_walk sn = pf_walk(current->mm->pml4, cr2);
    kprintf_unlocked("[pf c%u p%u] again %#lx %#lx %#lx %#lx\n", cpu, pid,
                     (unsigned long)pf_slot_again(&sn, 0),
                     (unsigned long)pf_slot_again(&sn, 1),
                     (unsigned long)pf_slot_again(&sn, 2),
                     (unsigned long)pf_slot_again(&sn, 3));

    struct pf_walk now = pf_walk(current->mm->pml4, cr2);
    pf_walk_print(&now, "", cpu, pid);
    kprintf_unlocked("[pf c%u p%u] translate=%#lx\n", cpu, pid,
                     (unsigned long)vmm_translate_in(current->mm->pml4, cr2));

    if (h->has)
        kprintf_unlocked("[pf c%u p%u] vma %#lx-%#lx prot=%u file=%d\n", cpu, pid,
                         (unsigned long)h->start, (unsigned long)h->end, h->prot,
                         (int)h->file);
    else
        kprintf_unlocked("[pf c%u p%u] vma none\n", cpu, pid);

    if (current && current->mm && cr3_root != current->mm->pml4) {
        struct pf_walk csn = pf_walk(cr3_root, cr2);
        pf_walk_print(&csn, "cr3 ", cpu, pid);
        if (owner)
            kprintf_unlocked("[pf c%u p%u] cr3 owner pid=%u name=%s state=%d\n", cpu,
                             pid, owner->pid, owner->name, (int)owner->state);
        else
            kprintf_unlocked("[pf c%u p%u] cr3 owner none (dead/recycled root)\n",
                             cpu, pid);
    }

    u64 cr4 = 0, efer = 0;
    u32 pkru = 0;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    efer = rdmsr(MSR_IA32_EFER);
    if (cr4 & (1UL << 22)) /* CR4.PKE: rdpkru is #UD without the extension */
        __asm__ volatile("xor %%ecx, %%ecx; rdpkru" : "=a"(pkru)::"ecx", "edx");
    kprintf_unlocked("[pf c%u p%u] cr4=%#lx SMEP=%d SMAP=%d PKE=%d NXE=%d pkru=%#x\n",
                     cpu, pid, (unsigned long)cr4, (int)!!(cr4 & (1UL << 20)),
                     (int)!!(cr4 & (1UL << 21)), (int)!!(cr4 & (1UL << 22)),
                     (int)!!(efer & EFER_NXE), pkru);

    if (!(now.e[2] & 1)) return;
    u64 pa1 = now.e[2] & ~0xfffUL;
    volatile u64 *via_alias = (volatile u64 *)PHYS_TO_VIRT(pa1 + now.idx[3] * 8);
    volatile u64 *via_low = (volatile u64 *)(pa1 + now.idx[3] * 8);
    u64 a1 = *via_alias, l1 = *via_low;
    kprintf_unlocked("[pf c%u p%u] leaf pt=%#lx alias=%#lx low=%#lx\n",
                     cpu, pid, (unsigned long)pa1, (unsigned long)a1,
                     (unsigned long)l1);
}

static void exception_report(struct intr_frame *f, u64 cr2)
{
    unsigned char b[8] = {0};
    bool have_b = false;
    struct pf_hint h = {0};
    u32 cpu = 0;
    struct cpu_info *ci = this_cpu_data();
    if (ci) cpu = ci->id;

    /* gathers that take other locks happen before print_lock is taken */
    if (f->intno == 6 && copy_from_user(b, (const void *)f->rip, sizeof b) == 0)
        have_b = true;
    if (f->intno == 14) h = pf_hint_get(cr2);

    u64 lk;
    console_out_lock(&lk);
    kprintf_unlocked("\n[exception] c%u %s (%d) err=%#lx rip=%#lx rsp=%#lx "
                     "cr2=%#lx\n",
                     cpu, exc_names[f->intno & 31], (int)f->intno,
                     (unsigned long)f->err, (unsigned long)f->rip,
                     (unsigned long)f->ussp, (unsigned long)cr2);
    if (f->intno == 14) {
        pf_error_print(f, cr2, cpu, current ? current->pid : 0);
        pf_tables_dump(cr2, f->err, &h);
    }
    if (current)
        kprintf_unlocked("[exception] c%u task pid=%u name=%s cs=%#lx ss=%#lx\n",
                         cpu, current->pid, current->name, (unsigned long)f->cs,
                         (unsigned long)f->usss);
    if (have_b) {
        kprintf_unlocked("[exception] text@rip:");
        for (unsigned i = 0; i < sizeof b; i++) kprintf_unlocked(" %02x", b[i]);
        kprintf_unlocked("\n");
    }
    console_out_unlock(lk);
}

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

    void *h = current->sig->handlers[sig];
    bool catchable = h != SIG_DFL && h != SIG_IGN && !current->sig_in_handler &&
                     !(current->sig_blocked & (1ULL << sig));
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

static void irq_path(struct intr_frame *f)
{
    int irq = f->intno - 32;
    if (current && current->pid != 0 && (f->cs & 3) == 3) current->tf = f;

    if (irq >= 0 && irq < 16) {
        apic_eoi();
        irq_handler_t h = irq_get_handler(irq);
        if (h) h(f);
    } else {
        kprintf("stray vector %d\n", (int)f->intno);
    }

    if (current && (f->cs & 3) == 3) do_signal_check(current);
}

/* A fixer that says "fixed" but leaves the page broken loops forever with no
 * output at all: count repeats at one address and let the fault kill the task.
 * The repeat only counts as stuck when the page table entry did NOT change --
 * a fork's COW cycle breaks the same page into a fresh frame every run, and
 * that frame swap is progress, not a loop. */
struct pf_loop {
    u64 cr2;
    u64 pte; /* leaf PTE after the last successful fix */
    u32 pid;
    u32 n;
};
static struct pf_loop pf_loops[MAX_CPUS];

static u64 pf_leaf_now(u64 cr2)
{
    if (!current || !current->mm) return 0;
    extern u64 vmm_user_pte_raw(u64 root, u64 va);
    u64 fl;
    spin_lock_irqsave(&current->mm->pt_lock, &fl);
    u64 pte = vmm_user_pte_raw(current->mm->pml4, cr2 & ~0xfffULL);
    spin_unlock_irqrestore(&current->mm->pt_lock, fl);
    return pte;
}

static bool pf_loop_fixed(struct intr_frame *f, u64 cr2)
{
    if ((f->cs & 3) != 3) return false;
    struct cpu_info *ci = this_cpu_data();
    struct pf_loop *lp = &pf_loops[(ci && ci->id < MAX_CPUS) ? ci->id : 0];
    u32 pid = current ? current->pid : 0;

    if (!page_fault_try_fix(f, cr2)) {
        lp->n = 0;
        return false;
    }
    if (lp->cr2 == cr2 && lp->pid == pid) {
        u64 pte = pf_leaf_now(cr2);
        if (pte != lp->pte) { /* frame swapped: the page made progress */
            lp->pte = pte;
            lp->n = 1;
            return true;
        }
        if (++lp->n < 64) return true;
        lp->n = 0;
        kprintf("[pf] loop pid=%u cr2=%#lx err=%#lx: fixer says fixed, page "
                "stays broken\n", pid, (unsigned long)cr2, (unsigned long)f->err);
        return false;
    }
    lp->cr2 = cr2;
    lp->pid = pid;
    lp->pte = pf_leaf_now(cr2);
    lp->n = 1;
    return true;
}

/* Kernel-mode #PF on a user page is fixed by page_cow_break below.  A
 * concurrent fork's dup_user_aspace legally re-protects the page (under
 * mm->pt_lock) between the break and any later check, so the break alone
 * decides success; only a leaf PTE that stays identical across 64 breaks
 * is a real stuck loop. */
static bool pf_kernel_stuck(u64 cr2, u32 pid)
{
    struct cpu_info *ci = this_cpu_data();
    struct pf_loop *lp = &pf_loops[(ci && ci->id < MAX_CPUS) ? ci->id : 0];

    if (lp->cr2 == cr2 && lp->pid == pid) {
        u64 pte = pf_leaf_now(cr2);
        if (pte != lp->pte) { /* fresh frame: progress */
            lp->pte = pte;
            lp->n = 1;
            return false;
        }
        if (++lp->n < 64) return false;
        lp->n = 0;
        kprintf("[pf] kernel loop pid=%u cr2=%#lx: cow break keeps reverting\n",
                pid, (unsigned long)cr2);
        return true;
    }
    lp->cr2 = cr2;
    lp->pid = pid;
    lp->pte = pf_leaf_now(cr2);
    lp->n = 1;
    return false;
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

    if (g_smap) __asm__ volatile("clac" ::: "memory");

    if (handle_ipi(f)) return;

#ifdef CONFIG_KTEST
    /* P3-3: let the PTI probe claim a controlled CPL3 exception without
     * replacing the global IDT; hook is compiled only in KTEST builds. */
    extern bool ktest_probe_trap(struct intr_frame *f);
    if (ktest_probe_trap(f)) return;
#endif

    if (f->intno < 32) {
        u64 cr2 = 0;
        if (f->intno == 14) {
            cr2 = cr2_read();
            if (pf_loop_fixed(f, cr2)) return;
            if ((f->cs & 3) != 3 && (f->err & 3) == 3 && current &&
                vmm_is_user_range(cr2, cr2 + 1)) {
                u64 pg = cr2 & ~4095ULL;
                /* A concurrent fork re-protects the page right after the
                 * break (fork COW semantics); the retried store faults
                 * again and breaks again.  Panic only when the leaf PTE
                 * never changes across repeated breaks. */
                if (page_cow_break(current, pg) &&
                    !pf_kernel_stuck(cr2, current->pid))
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
