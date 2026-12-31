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

#ifdef __cplusplus
extern "C" {
#endif

struct gdtr {
    u16 limit;
    u64 base;
} __attribute__((packed));

void cpu_init(void);
void gdt_init(void);
void gdt_init_cpu(int cpu); /* per-CPU GDT + TSS load (cpu id 0..MAX_CPUS-1) */
void idt_init(void);
void pit_init(u32 hz);
/* One-time LAPIC-period + TSC-rate measurement (BSP, before smp_init). */
u32 lapic_timer_calibrate(void);
void lapic_timer_start(u32 vector, u32 hz); /* any CPU, uses the shared period */
void mdelay(u32 ms);                        /* TSC-based busy wait */
u64 tsc_per_ms(void);                       /* calibrated TSC rate (0 = not yet) */
u64 rdmsr(u32 msr);
void wrmsr(u32 msr, u64 v);
u64 rdtsc(void);

#define MSR_IA32_EFER 0xC0000080
#define EFER_NXE      (1ULL << 11) /* PTE XD (bit 63) honoured */
#define EFER_SCE      (1ULL << 0)  /* SYSCALL/SYSRET enable: clear, and 0F 05
                                    * is #UD (SDM: "If IA32_EFER.SCE = 0
                                    * THEN #UD").  LME/LMA live in the boot
                                    * asm, NXE in vmm_init(); only this bit
                                    * is added here, on every CPU. */

/* ---- SYSCALL/SYSRET MSRs (Intel SDM Vol.2, "SYSCALL") */
#define MSR_STAR         0xC0000081
#define MSR_LSTAR        0xC0000082
#define MSR_SYSCALL_MASK 0xC0000084 /* SDM name IA32_FMASK */

/* ---- segment-base MSRs (Intel SDM Vol.2 "MSR 0xC0000101/2", SWAPGS) */
#define MSR_IA32_FS_BASE         0xC0000100
#define MSR_IA32_GS_BASE         0xC0000101
#define MSR_IA32_KERNEL_GS_BASE  0xC0000102

#define SYSCALL_RFLAGS_MASK 0x257FD5ULL

#define CR0_MP         (1UL << 1)
#define CR0_EM         (1UL << 2)
#define CR0_TS         (1UL << 3)
#define CR0_NE         (1UL << 5)
#define CR0_WP         (1UL << 16) /* ring-0 stores honor the page R/W bit:
                                    * a kernel write to a read-only page
                                    * raises #PF instead of landing */
#define CR4_OSFXSR     (1UL << 9)
#define CR4_OSXMMEXCPT (1UL << 10)
#define CR4_UMIP       (1UL << 11) /* user-mode instruction prevention: CPL=3
                                    * SGDT/SIDT/SLDT/STR/SMSW #GP instead of
                                    * disclosing kernel descriptor bases */
#define CR4_SMEP       (1UL << 20) /* supervisor-mode execution prevention:
                                    * CPL=0 cannot fetch from a user page */
#define CR4_SMAP       (1UL << 21) /* supervisor-mode access prevention:
                                    * CPL=0 cannot LOAD/STORE a user page
                                    * (U/S=1) unless EFLAGS.AC=1 via STAC */
#define CR4_PCIDE      (1UL << 17) /* process-context identifiers: CR3[11:0]
                                    * selects a tagged address space so a
                                    * switch keeps the old PCID's TLB warm */

bool cpu_has_smep(void);
bool cpu_has_smap(void);
/* CPUID.7.0:ECX.UMIP (bit 2) -- same reserved-bit trap as SMEP/SMAP. */
bool cpu_has_umip(void);
/* CPUID.1:ECX.[17]=PCID, [27]=INVPCID -- P1's tagged-CR3 pair. */
bool cpu_has_pcid(void);
bool cpu_has_invpcid(void);
extern bool g_pcid_on; /* CR4.PCIDE live: CR3 writes carry mm->pcid */
bool cpu_has_x2apic(void);
void cpu_protect_init(void);

/* ---- SMAP uaccess windows (only valid once cpu_protect_init ran) ---- */
extern bool g_smap;

static inline u64 smap_enter(void)
{
    u64 f;
    if (!g_smap) return 0;
    __asm__ volatile("pushfq; pop %0; stac" : "=r"(f) ::"memory");
    return f;
}
static inline void smap_leave(u64 saved)
{
    if (!g_smap) return;
    __asm__ volatile("push %0; popfq" ::"r"(saved) : "memory", "cc");
}

void gdt_reload(const struct gdtr *gdtr);
void tss_load(u16 sel);
void tss_set_rsp0(u64 rsp);

struct intr_frame;

/* irq registration (arch/x86_64/isr.c) */
typedef void (*irq_handler_t)(struct intr_frame *);
void isr_common(struct intr_frame *f);
void irq_install(int irq, irq_handler_t h);
irq_handler_t irq_get_handler(int irq);
void irq_set_name(int irq, const char *name);
const char *irq_get_name(int irq);

typedef void (*ipi_handler_t)(void);
void ipi_handler_install(u32 vector, ipi_handler_t h);
void ipi_dispatch(u32 vector);

void kbd_irq_handler(struct intr_frame *f);
void serial_rx_handler(struct intr_frame *f);
void input_push(char c);
int input_pop(void); /* -1 if empty */
struct task;
void console_waiter_arm(struct task *t);
void console_waiter_disarm(struct task *t);

struct lnxrm_kbd_info;
u32 kbd_pending(void);    /* keys buffered right now */
long kbd_get_byte(void);  /* 0..255 key code, LNXRM_EAGAIN when empty */
long kbd_inject_bytes(const char *kbuf, u32 len); /* keys accepted */
void kbd_stats(struct lnxrm_kbd_info *k);         /* counters snapshot */
void kbd_inject_scancode(u8 sc); /* ktest: one scancode down the real decode path */

void kbd_process_sc(u8 sc); /* one byte -> the console and input queues */
void kbd_decode_init(void); /* bind IRQ1's raw stream to the dipc channel */

struct lnxrm_mouse_state;
struct lnxrm_mouse_info;
void ps2_mouse_init(void);
void mouse_decode_init(void); /* bind IRQ12's raw stream to the dipc channel */
void ms_feed_byte(u8 b); /* ktest drives synthetic packets past the IRQ */
long mouse_pop(struct lnxrm_mouse_state *out); /* 0 ok, -1 empty */
u32 ms_pending(void);    /* events buffered right now */
void ms_stats(struct lnxrm_mouse_info *m); /* counters snapshot */
int ms_bytes_per_packet(void); /* 3 or 4 (wheel mode), set by the init probe */
void ms_set_packet_bytes(int n); /* ktest framing control */

extern volatile u64 jiffies;
#define HZ 100

#ifdef __cplusplus
}
#endif
