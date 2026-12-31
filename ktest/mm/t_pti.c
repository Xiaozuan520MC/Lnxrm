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

/* P3-3: prove the PTI user CR3 is a real, distinct address space.
 *
 * The probe never replaces the global IDT: idt_init() loads one shared
 * 256-gate table for every CPU, and this KTEST-only test validates vector
 * 14 before/after the probe.  A KTEST-only hook in isr_common() claims the
 * controlled CPL3 exception and rewrites the frame to the ring-0 resume
 * stub, so the IDT stays global and no per-CPU IDT switch exists. */
#include <sys/ktest.h>
#include <console.h>
#include <mm/mm.h>
#include <sys/sched.h>
#include <sys/percpu.h>
#include <cpu.h>

#define PTI_USER_CODE_VA   (USER_BASE + 0x10000UL)
#define PTI_USER_STACK_VA  (USER_BASE + 0x11000UL)
#define PTI_USER_RESULT_VA (USER_BASE + 0x12000UL)
#define PTI_USER_DATA_VA   (USER_BASE + 0x13000UL)

#define PTI_USER_MARKER    0x5054495f55534552UL /* "PTI_USER" */
#define PTI_DATA_MAGIC     0x1122334455667788UL
#define PTI_KERNEL_MAGIC   0x0fedcba987654321UL
#define PTI_FALL_MARKER    0x13579bdfUL

struct idt_gate16 {
    u16 off_lo;
    u16 sel;
    u8 ist;
    u8 type;
    u16 off_mid;
    u32 off_hi;
    u32 zero;
} __attribute__((packed));

struct idtr16 {
    u16 limit;
    u64 base;
} __attribute__((packed));

extern u64 isr_stub_table[]; /* entry64.S */
extern char *const idt_va;   /* cpu.c: the one global IDT table */

static u64 pti_kernel_secret = PTI_KERNEL_MAGIC;
static u8 probe_kstack[8192] __attribute__((aligned(16)));

struct probe_trap {
    volatile u64 active;
    volatile u64 count;
    volatile u64 intno;
    volatile u64 err;
    volatile u64 cr2;
    volatile u64 rip;
    volatile u64 cs;
    volatile u64 ussp;
    volatile u64 rflags;
    volatile u64 cr3;
};

static struct probe_trap probe;
volatile u64 ktest_probe_restore_cr3;
u64 ktest_probe_saved_rsp;

void ktest_pti_probe_enter(u64 user_rip, u64 user_rsp, u64 user_cr3);
void ktest_pti_probe_resume(void) __attribute__((noreturn));

/* Ring-3 entry and ring-0 recovery.  The caller has already saved its
 * callee-saved registers/IF on the original kernel stack.  The entry
 * trampoline lives in the PTI text window and replays its iretq frame on
 * the trampoline stack, because neither this C file's text nor the boot
 * stack is mapped in the temporary user CR3.  Recovery reloads the original
 * CR3, restores that stack, then returns normally to C. */
__asm__(
    ".text\n"
    ".globl ktest_pti_probe_enter\n"
    ".type ktest_pti_probe_enter, @function\n"
    "ktest_pti_probe_enter:\n"
    "    pushq %rbx\n"
    "    pushq %rbp\n"
    "    pushq %r12\n"
    "    pushq %r13\n"
    "    pushq %r14\n"
    "    pushq %r15\n"
    "    pushfq\n"
    "    cli\n"
    "    movq %rsp, ktest_probe_saved_rsp(%rip)\n"
    "    jmp ktest_pti_probe_user_tramp\n"
    ".size ktest_pti_probe_enter, .-ktest_pti_probe_enter\n"
    "\n"
    ".section .text.pti_probe,\"ax\",@progbits\n"
    ".globl ktest_pti_probe_user_tramp\n"
    ".type ktest_pti_probe_user_tramp, @function\n"
    "ktest_pti_probe_user_tramp:\n"
    "    movq %gs:0, %rax\n"       /* per-cpu entry_stack_top */
    "    subq $40, %rax\n"
    "    movq %rdi, 0(%rax)\n"     /* user RIP */
    "    movq $0x2b, 8(%rax)\n"    /* user CS */
    "    movq $0x2, 16(%rax)\n"    /* user RFLAGS: IF=0, reserved bit 1 */
    "    movq %rsi, 24(%rax)\n"    /* user RSP */
    "    movq $0x23, 32(%rax)\n"   /* user SS */
    "    movq %rax, %rsp\n"
    "    movq %rdx, %rax\n"
    "    movq %rax, %cr3\n"
    "    xorl %eax, %eax\n"
    "    xorl %ebx, %ebx\n"
    "    xorl %ecx, %ecx\n"
    "    xorl %edx, %edx\n"
    "    xorl %esi, %esi\n"
    "    xorl %edi, %edi\n"
    "    xorl %ebp, %ebp\n"
    "    xorq %r8, %r8\n"
    "    xorq %r9, %r9\n"
    "    xorq %r10, %r10\n"
    "    xorq %r11, %r11\n"
    "    xorq %r12, %r12\n"
    "    xorq %r13, %r13\n"
    "    xorq %r14, %r14\n"
    "    xorq %r15, %r15\n"
    "    swapgs\n"
    "    iretq\n"
    ".size ktest_pti_probe_user_tramp, .-ktest_pti_probe_user_tramp\n"
    "\n"
    ".text\n"
    ".globl ktest_pti_probe_resume\n"
    ".type ktest_pti_probe_resume, @function\n"
    "ktest_pti_probe_resume:\n"
    "    cli\n"
    "    movw $0x10, %ax\n"
    "    movw %ax, %ss\n"
    "    movq ktest_probe_restore_cr3(%rip), %rax\n"
    "    movq %rax, %cr3\n"
    "    movq ktest_probe_saved_rsp(%rip), %rsp\n"
    "    popfq\n"
    "    popq %r15\n"
    "    popq %r14\n"
    "    popq %r13\n"
    "    popq %r12\n"
    "    popq %rbp\n"
    "    popq %rbx\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    ".size ktest_pti_probe_resume, .-ktest_pti_probe_resume\n"
);

/* Called by isr_common() only in KTEST builds, before normal fault routing. */
bool ktest_probe_trap(struct intr_frame *f)
{
    if (!probe.active || (f->cs & 3) != 3) return false;

    u64 cr3, cr2 = 0;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    if (f->intno == 14)
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    probe.count++;
    probe.intno = f->intno;
    probe.err = f->err;
    probe.cr2 = cr2;
    probe.rip = f->rip;
    probe.cs = f->cs;
    probe.ussp = f->ussp;
    probe.rflags = f->rflags;
    probe.cr3 = cr3;
    probe.active = 0;

    /* The exception frame and all ISR frames live on probe_kstack.  Abandon
     * them and return straight to the original kernel stack after restoring
     * the original CR3, GS pair, callee-saved registers and interrupt flag. */
    ktest_pti_probe_resume();
    __builtin_unreachable();
}

static void read_idtr(struct idtr16 *r)
{
    __asm__ volatile("sidt %0" : "=m"(*r));
}

static u64 raw_leaf(u64 root, u64 va)
{
    u64 i4 = (va >> 39) & 511, i3 = (va >> 30) & 511;
    u64 i2 = (va >> 21) & 511, i1 = (va >> 12) & 511;
    u64 *l4 = (u64 *)PHYS_TO_VIRT(root);
    if (!(l4[i4] & PG_P)) return 0;
    u64 *l3 = (u64 *)PHYS_TO_VIRT(l4[i4] & PTE_PA_MASK);
    if (!(l3[i3] & PG_P)) return 0;
    u64 *l2 = (u64 *)PHYS_TO_VIRT(l3[i3] & PTE_PA_MASK);
    if (!(l2[i2] & PG_P)) return 0;
    if (l2[i2] & PG_PS) return l2[i2];
    u64 *l1 = (u64 *)PHYS_TO_VIRT(l2[i2] & PTE_PA_MASK);
    if (!(l1[i1] & PG_P)) return 0;
    return l1[i1];
}

static u64 read_cr3_now(void)
{
    u64 v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static void emit64(u8 *c, size_t *n, u64 v)
{
    for (int i = 0; i < 8; i++)
        c[(*n)++] = (u8)(v >> (8 * i));
}

/* User-side code: write user-page markers, read user data, read `target`,
 * record a fall-through marker, then trap through ud2 if target succeeded. */
static void build_probe_code(u8 *c, u64 result_va, u64 data_va, u64 target_va,
                             u64 *load_off, u64 *ud2_off)
{
    size_t n = 0;
    c[n++] = 0x48; c[n++] = 0xb8; emit64(c, &n, result_va); /* movabs rax,result */
    c[n++] = 0x48; c[n++] = 0xba; emit64(c, &n, PTI_USER_MARKER); /* rdx */
    c[n++] = 0x48; c[n++] = 0x89; c[n++] = 0x10; /* mov [rax],rdx */
    c[n++] = 0x48; c[n++] = 0xb9; emit64(c, &n, data_va); /* movabs rcx,data */
    c[n++] = 0x48; c[n++] = 0x8b; c[n++] = 0x19; /* mov rbx,[rcx] */
    c[n++] = 0x48; c[n++] = 0x89; c[n++] = 0x58; c[n++] = 0x08;
    c[n++] = 0x49; c[n++] = 0xb8; emit64(c, &n, target_va); /* movabs r8,target */
    *load_off = n;
    c[n++] = 0x4d; c[n++] = 0x8b; c[n++] = 0x08; /* mov r9,[r8] */
    c[n++] = 0x4c; c[n++] = 0x89; c[n++] = 0x48; c[n++] = 0x10;
    c[n++] = 0x48; c[n++] = 0xc7; c[n++] = 0x40; c[n++] = 0x18;
    c[n++] = (u8)(PTI_FALL_MARKER & 0xff);
    c[n++] = (u8)((PTI_FALL_MARKER >> 8) & 0xff);
    c[n++] = (u8)((PTI_FALL_MARKER >> 16) & 0xff);
    c[n++] = (u8)((PTI_FALL_MARKER >> 24) & 0xff);
    *ud2_off = n;
    c[n++] = 0x0f; c[n++] = 0x0b; /* ud2 */
}

static void probe_reset(void)
{
    probe.count = 0;
    probe.intno = 0;
    probe.err = 0;
    probe.cr2 = 0;
    probe.rip = 0;
    probe.cs = 0;
    probe.ussp = 0;
    probe.rflags = 0;
    probe.cr3 = 0;
    probe.active = 1;
}

static void test_pti_user_cr3_isolation(void)
{
    extern bool g_pti_on, g_pcid_on;
    if (!g_pti_on) {
        ktest_skip("pti off");
        return;
    }

    struct cpu_info *ci = this_cpu_data();
    if (!ci) {
        K_EXPECT(ci != NULL);
        return;
    }

    /* 1. IDT is global and untouched by this probe.  idt_init() installs
     * one shared table; vector 14 must remain the normal CPL0 gate. */
    struct idtr16 idtr_before, idtr_after;
    u8 gate_before[16], gate_after[16];
    read_idtr(&idtr_before);
    K_EXPECT_EQ(idtr_before.limit, 256 * 16 - 1);
    K_EXPECT(idtr_before.base != 0);
    K_EXPECT_EQ(idtr_before.base, (u64)(uptr)idt_va);
    if (!idtr_before.base) return;
    memcpy(gate_before, (const void *)(idtr_before.base + 14 * 16), 16);
    const struct idt_gate16 *pf_gate = (const struct idt_gate16 *)gate_before;
    u64 pf_off = (u64)pf_gate->off_lo | ((u64)pf_gate->off_mid << 16) |
                 ((u64)pf_gate->off_hi << 32);
    K_EXPECT_EQ(pf_gate->type, 0x8e);
    K_EXPECT_EQ(pf_gate->sel, 0x08);
    K_EXPECT_EQ(pf_gate->ist, 0);
    K_EXPECT_EQ(pf_off, isr_stub_table[14]);

    u64 irq_saved;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(irq_saved) :: "memory");

    const u64 orig_cr3 = read_cr3_now();
    const u64 orig_gs = rdmsr(MSR_IA32_GS_BASE);
    const u64 orig_kgs = rdmsr(MSR_IA32_KERNEL_GS_BASE);
    const u64 orig_fs = rdmsr(MSR_IA32_FS_BASE);
    const u64 old_kcr3 = ci->pti_kcr3;
    const u64 old_ucr3 = ci->pti_ucr3;
    const u64 old_kstack = ci->cur_kstack_top;
    const u64 old_entry = ci->entry_stack_top;
    const u64 pmm_before = pmm_free_bytes();

    struct mm_struct *mm = NULL;
    u64 pa[4] = {0, 0, 0, 0};
    bool mapped[4] = {false, false, false, false};
    u8 *code_mem = NULL;
    u64 *result_mem = NULL;
    u16 pcid = 0;
    bool pcid_valid = false;
    bool ci_dirty = false;
    bool probe_started = false;
    bool layout_ok = false;
    const u64 master = master_pml4_phys();
    const u64 outside_va = (u64)(uptr)&pti_kernel_secret;
    const u64 window_va = (u64)(uptr)idt_va;
    const u64 ustack_rsp = PTI_USER_STACK_VA + PAGE_SIZE - 8;

    K_EXPECT(master != 0);
    if (!master) goto cleanup;

    /* 2. Build an isolated temporary mm with its own roots and PCID. */
    mm = mm_alloc();
    if (!mm) {
        K_EXPECT(mm != NULL);
        goto cleanup;
    }
    pcid = mm->pcid;
    pcid_valid = g_pcid_on && pcid != 0;
    if (g_pcid_on) {
        K_EXPECT(pcid != 0);
        K_EXPECT(pcid <= 0x3FF);
        K_EXPECT((pcid & 0x800) == 0);
    } else {
        K_EXPECT_EQ(pcid, 0);
    }
    mm->pml4 = vmm_new_user_aspace();
    if (!mm->pml4) {
        K_EXPECT(mm->pml4 != 0);
        goto cleanup;
    }
    mm->uroot = vmm_new_uroot(mm->pml4);
    if (!mm->uroot) {
        K_EXPECT(mm->uroot != 0);
        goto cleanup;
    }

    /* A freed tag may be reused only after mm_put() flushed it; flush both
     * tags locally as well before this temporary mm goes live. */
    if (g_pcid_on && pcid) {
        invpcid_single_context(pcid);
        invpcid_single_context((u64)pcid | 0x800);
    }

    bool frames_ok = true;
    for (int i = 0; i < 4; i++) {
        pa[i] = pmm_alloc();
        if (!pa[i]) frames_ok = false;
    }
    K_EXPECT(frames_ok);
    if (!frames_ok) goto cleanup;

    code_mem = (u8 *)PHYS_TO_VIRT(pa[0]);
    result_mem = (u64 *)PHYS_TO_VIRT(pa[2]);
    memset(code_mem, 0x90, PAGE_SIZE);
    memset((void *)PHYS_TO_VIRT(pa[1]), 0, PAGE_SIZE);
    memset(result_mem, 0, PAGE_SIZE);
    memset((void *)PHYS_TO_VIRT(pa[3]), 0, PAGE_SIZE);
    *(volatile u64 *)PHYS_TO_VIRT(pa[3]) = PTI_DATA_MAGIC;

    int map_rc[4];
    map_rc[0] = vmm_map_user(mm->pml4, PTI_USER_CODE_VA, pa[0], false, true, true);
    map_rc[1] = vmm_map_user(mm->pml4, PTI_USER_STACK_VA, pa[1], true, true, false);
    map_rc[2] = vmm_map_user(mm->pml4, PTI_USER_RESULT_VA, pa[2], true, true, false);
    map_rc[3] = vmm_map_user(mm->pml4, PTI_USER_DATA_VA, pa[3], true, true, false);
    for (int i = 0; i < 4; i++) mapped[i] = (map_rc[i] == 0);
    K_EXPECT(map_rc[0] == 0 && map_rc[1] == 0 && map_rc[2] == 0 && map_rc[3] == 0);
    if (!(mapped[0] && mapped[1] && mapped[2] && mapped[3])) goto cleanup;
    vmm_uroot_sync(mm);

    /* 3. Structural checks before touching CR3: the kernel VA is mapped in
     * the kernel root, absent (P=0 candidate) in the user root, while a
     * trampoline-window page stays present with U=0 (P=1 candidate). */
    u64 master_leaf_out = raw_leaf(master, outside_va);
    u64 root_leaf_out = raw_leaf(mm->pml4, outside_va);
    u64 user_leaf_out = raw_leaf(mm->uroot, outside_va);
    u64 master_leaf_win = raw_leaf(master, window_va);
    u64 user_leaf_win = raw_leaf(mm->uroot, window_va);
    u64 ucode = raw_leaf(mm->uroot, PTI_USER_CODE_VA);
    u64 ustack = raw_leaf(mm->uroot, PTI_USER_STACK_VA);
    u64 uresult = raw_leaf(mm->uroot, PTI_USER_RESULT_VA);
    u64 udata = raw_leaf(mm->uroot, PTI_USER_DATA_VA);
    u64 *up4 = (u64 *)PHYS_TO_VIRT(mm->uroot);
    u64 *kp4 = (u64 *)PHYS_TO_VIRT(mm->pml4);

    K_EXPECT(mm->uroot != mm->pml4);
    K_EXPECT_EQ(up4[255], kp4[255]);
    K_EXPECT(up4[255] != 0);
    K_EXPECT(master_leaf_out != 0);
    K_EXPECT(root_leaf_out != 0);
    K_EXPECT(user_leaf_out == 0);
    K_EXPECT((master_leaf_win & PG_P) != 0);
    K_EXPECT((master_leaf_win & PG_U) == 0);
    K_EXPECT((user_leaf_win & PG_P) != 0);
    K_EXPECT((user_leaf_win & PG_U) == 0);
    K_EXPECT((ucode & PG_P) && (ucode & PG_U) && !(ucode & PG_NX));
    K_EXPECT((ustack & PG_P) && (ustack & PG_U) && (ustack & PG_NX));
    K_EXPECT((uresult & PG_P) && (uresult & PG_U) && (uresult & PG_NX));
    K_EXPECT((udata & PG_P) && (udata & PG_U) && (udata & PG_NX));
    K_EXPECT(old_entry != 0);

    layout_ok = (mm->uroot != mm->pml4) &&
                (up4[255] == kp4[255]) && (up4[255] != 0) &&
                master_leaf_out != 0 && root_leaf_out != 0 &&
                user_leaf_out == 0 &&
                ((master_leaf_win & PG_P) != 0) &&
                ((master_leaf_win & PG_U) == 0) &&
                ((user_leaf_win & PG_P) != 0) &&
                ((user_leaf_win & PG_U) == 0) &&
                (ucode & PG_P) && (ucode & PG_U) && !(ucode & PG_NX) &&
                (ustack & PG_P) && (ustack & PG_U) && (ustack & PG_NX) &&
                (uresult & PG_P) && (uresult & PG_U) && (uresult & PG_NX) &&
                (udata & PG_P) && (udata & PG_U) && (udata & PG_NX) &&
                old_entry != 0;
    if (!layout_ok) goto cleanup;

    /* Positive controls under the kernel CR3: the exact same VAs are
     * readable here, so a CPL3 #PF below is a property of the user CR3. */
    u64 kernel_out = *(volatile u64 *)(uptr)outside_va;
    K_EXPECT_EQ(kernel_out, PTI_KERNEL_MAGIC);
    volatile u64 *winp = (volatile u64 *)(uptr)window_va;
    u64 kernel_win = *winp;
    (void)kernel_win;

    /* 4. Install the temporary roots into this CPU's PTI slots and give
     * the entry path a private kernel stack (boot idle has none). */
    struct task fake;
    memset(&fake, 0, sizeof(fake));
    fake.mm = mm;
    ci_dirty = true;
    pti_refresh_current(&fake);
    const u64 want_ktag = g_pcid_on ? (u64)pcid : 0;
    const u64 want_utag = g_pcid_on ? ((u64)(pcid & 0x3FF) | 0x800) : 0;
    K_EXPECT_EQ(ci->pti_kcr3 & ~((1ULL << 63) | 0xFFFULL), mm->pml4);
    K_EXPECT_EQ(ci->pti_kcr3 & 0xFFFULL, want_ktag);
    K_EXPECT_EQ((ci->pti_kcr3 >> 63) & 1, g_pcid_on ? 1 : 0);
    K_EXPECT_EQ(ci->pti_ucr3 & ~((1ULL << 63) | 0xFFFULL), mm->uroot);
    K_EXPECT_EQ(ci->pti_ucr3 & 0xFFFULL, want_utag);
    K_EXPECT_EQ((ci->pti_ucr3 >> 63) & 1, g_pcid_on ? 1 : 0);
    const u64 user_cr3 = ci->pti_ucr3;
    ci->cur_kstack_top = (u64)(uptr)probe_kstack + sizeof(probe_kstack);
    ktest_probe_restore_cr3 = orig_cr3;

    /* 5. Real CPL3 execution under the temporary user CR3, three reads:
     * user page (positive), outside-window kernel VA (P=0), window U=0
     * kernel page (P=1). */
    probe_started = true;
    for (int round = 0; round < 3; round++) {
        u64 target = round == 0 ? PTI_USER_DATA_VA
                   : round == 1 ? outside_va : window_va;
        u64 load_off = 0, ud2_off = 0;
        memset(result_mem, 0, PAGE_SIZE);
        build_probe_code(code_mem, PTI_USER_RESULT_VA, PTI_USER_DATA_VA,
                         target, &load_off, &ud2_off);
        probe_reset();
        ktest_pti_probe_enter(PTI_USER_CODE_VA, ustack_rsp, user_cr3);

        u64 cr3_after = read_cr3_now();
        K_EXPECT_EQ(cr3_after, orig_cr3);
        if (cr3_after != orig_cr3)
            __asm__ volatile("mov %0, %%cr3" ::"r"(orig_cr3) : "memory");
        u64 gs_after = rdmsr(MSR_IA32_GS_BASE);
        u64 kgs_after = rdmsr(MSR_IA32_KERNEL_GS_BASE);
        K_EXPECT_EQ(gs_after, orig_gs);
        K_EXPECT_EQ(kgs_after, orig_kgs);
        if (gs_after != orig_gs) wrmsr(MSR_IA32_GS_BASE, orig_gs);
        if (kgs_after != orig_kgs) wrmsr(MSR_IA32_KERNEL_GS_BASE, orig_kgs);

        K_EXPECT_EQ(probe.count, 1);
        K_EXPECT_EQ(probe.cs, 0x2b);
        K_EXPECT_EQ(probe.ussp, ustack_rsp);
        K_EXPECT_EQ(probe.rflags & 0x200, 0);
        K_EXPECT_EQ(probe.cr3 & ~((1ULL << 63) | 0xFFFULL), mm->pml4);
        K_EXPECT_EQ(probe.cr3 & 0xFFFULL, want_ktag);
        K_EXPECT_EQ(result_mem[0], PTI_USER_MARKER);
        K_EXPECT_EQ(result_mem[1], PTI_DATA_MAGIC);

        if (round == 0) {
            K_EXPECT_EQ(probe.intno, 6);
            K_EXPECT_EQ(probe.err, 0);
            K_EXPECT_EQ(probe.rip, PTI_USER_CODE_VA + ud2_off);
            K_EXPECT_EQ(result_mem[2], PTI_DATA_MAGIC);
            K_EXPECT_EQ(result_mem[3], PTI_FALL_MARKER);
        } else if (round == 1) {
            K_EXPECT_EQ(probe.intno, 14);
            K_EXPECT_EQ(probe.err & 1, 0); /* not-present P=0 */
            K_EXPECT_EQ(probe.err, 0x4);   /* read + user */
            K_EXPECT_EQ(probe.cr2, outside_va);
            K_EXPECT_EQ(probe.rip, PTI_USER_CODE_VA + load_off);
            K_EXPECT_EQ(result_mem[2], 0);
            K_EXPECT_EQ(result_mem[3], 0);
        } else {
            K_EXPECT_EQ(probe.intno, 14);
            K_EXPECT_EQ(probe.err & 1, 1); /* protection P=1 */
            K_EXPECT_EQ(probe.err, 0x5);   /* present + read + user */
            K_EXPECT_EQ(probe.cr2, window_va);
            K_EXPECT_EQ(probe.rip, PTI_USER_CODE_VA + load_off);
            K_EXPECT_EQ(result_mem[2], 0);
            K_EXPECT_EQ(result_mem[3], 0);
        }
    }
    probe.active = 0;

    /* The shared IDT gate and IDTR are exactly as before the probe. */
    read_idtr(&idtr_after);
    memcpy(gate_after, (const void *)(idtr_after.base + 14 * 16), 16);
    K_EXPECT_EQ(idtr_after.limit, idtr_before.limit);
    K_EXPECT_EQ(idtr_after.base, idtr_before.base);
    K_EXPECT_EQ(memcmp(gate_before, gate_after, 16), 0);

cleanup:
    probe.active = 0;
    if (ci_dirty) {
        ci->pti_kcr3 = old_kcr3;
        ci->pti_ucr3 = old_ucr3;
        ci->cur_kstack_top = old_kstack;
        tss_set_rsp0(old_entry);
        ci_dirty = false;
    }
    if (probe_started) {
        K_EXPECT_EQ(read_cr3_now(), orig_cr3);
        K_EXPECT_EQ(rdmsr(MSR_IA32_GS_BASE), orig_gs);
        K_EXPECT_EQ(rdmsr(MSR_IA32_KERNEL_GS_BASE), orig_kgs);
        K_EXPECT_EQ(rdmsr(MSR_IA32_FS_BASE), orig_fs);
    }
    if (mm) {
        mm_put(mm);
        mm = NULL;
    }
    for (int i = 0; i < 4; i++)
        if (pa[i] && !mapped[i]) pmm_free(pa[i]);
    K_EXPECT_EQ(pmm_free_bytes(), pmm_before);

    /* The temporary PCID must have gone back to the pool only after the
     * release flush; the next mm_alloc() reuses it. */
    if (pcid_valid) {
        struct mm_struct *again = mm_alloc();
        K_EXPECT(again != NULL);
        if (again) {
            K_EXPECT_EQ(again->pcid, pcid);
            mm_put(again);
        }
        K_EXPECT_EQ(pmm_free_bytes(), pmm_before);
    }

    __asm__ volatile("push %0; popfq" ::"r"(irq_saved) : "memory", "cc");
}

KTEST("pti", KTEST_LATE, test_pti_user_cr3_isolation);
