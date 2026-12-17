# §8 SMP、ACPI 与中断

> 本文回答：第二颗 CPU 怎么起来、中断怎么进内核、多核下哪些锁是必须的、系统调用入口/出口在 ring 切换时做了什么。超时、向量号、锁的数量等数值见 `include/sys/smp.h`、`arch/x86_64/include/sys/apic.h` 与 `arch/x86_64/`。

## 8.1 职责边界

- 从 ACPI 表里拿 CPU/APIC 信息，拉起 AP。
- xAPIC/x2APIC 两条访问路径，IPI 与 LAPIC timer。
- 中断/异常的统一入口与分流。
- 全局锁的约定（哪些锁保护什么、锁序是什么）。
- `syscall`/`int 0x80` 两道门的入口与出口。

## 8.2 代码地图

| 文件 | 职责 | 关键入口 |
|---|---|---|
| `arch/x86_64/acpi/acpi.c` | RSDP→RSDT/XSDT→MADT/FADT/DSDT；电源管理 | `acpi_init`、`acpi_collect_ap_ids`、`acpi_enable_pm`、`acpi_pm1a_cnt`、`acpi_slp_typ` |
| `kernel/smp_percpu.c` | AP 拉起、在线计数、IPI | `smp_init`、`ap_main`、`trampoline_signal_ready` |
| `arch/x86_64/acpi/apic.c` | xAPIC/x2APIC、EOI、IPI、LAPIC timer | `apic_init`、`apic_send_ipi`、`apic_eoi`、`lapic_timer_*` |
| `arch/x86_64/isr.c` | 异常/IRQ 分发、IPI 处理 | `isr_common`、`irq_dispatch` |
| `arch/x86_64/boot/entry64.S` | 中断桩、syscall 门、上下文切换 | `ISR_NOERR`/`ISR_ERR`、`entry_SYSCALL_64`、`swtch` |
| `arch/x86_64/boot/trampoline.S` | AP 启动跳板 | 拷到低地址执行 |
| `kernel/sched/sched.c` | 每 CPU 队列与 `runq_lock` | `runqueue_*`、`switch_to` |
| `kernel/sched/process.c` | 进程资源对象（kernel/mm/files/fs/sig）的引用计数与内核栈 | `mm_*`、`files_*`、`fs_*`、`sig_*`、`kstack_alloc`/`kstack_free` |
| `kernel/sched/futex.c` | futex 等待队列（WAIT/WAKE） | `sys_futex`、`futex_cleanup` |

## 8.3 ACPI：先拿表，再谈多核

```
RSDP → RSDT/XSDT → MADT（CPU/APIC ID、IOAPIC）
                  → FADT（PM1a_CNT、SMI_CMD、SCI_EN）
                  → DSDT（\_S5 的 SLP_TYP，用于关机）
```

- ACPI 表可能不在恒等映射窗口内，**读表必须经过 `ACPI_SCRATCH_VA` 弹跳窗**；直接把表指针当普通指针解引用会在真机上 #PF。
- `acpi_init` 必须在 `vmm_init` 之后、`cpu_init` 之前：先有映射，才能读表；先有表，才能初始化 APIC/CPU。
- MADT 给出 AP 的 APIC ID 列表；FADT/DSDT 给 `shutdown(57)` 的断电/重启参数。
- 关机路径：先置 `SCI_EN`，再按 DSDT 的 `SLP_TYP` 写 PM1a_CNT；重启走 8042 + `0xCF9`（先软后硬）。

**阅读顺序**：`acpi_init` → `acpi_collect_ap_ids` → `acpi_enable_pm`。

## 8.4 AP 拉起

```
smp_init
  → 拷贝 trampoline 到低地址（0x8000 一带）
  → 写共享块（ap_main 的虚拟地址等）
  → INIT IPI → SIPI × N → 轮询 ready（有超时）
AP：
  trampoline（实模式→长模式）→ ap_main
  → apic_enable（x2APIC 要先于任何 MMIO 访问）
  → GDT → GS → IDT → cpu_protect_init
  → 建 idle → trampoline_signal_ready（必须先于任何控制台输出）
  → LAPIC timer → 标记 online
```

- `ap_main` 的顺序是硬约束：APIC 最先，ready 早于控制台输出（慢控制台会吃光 BSP 的等待预算，BSP 会误判失败并复位）。
- 启动块里传的是 `ap_main` 的**虚拟地址**，不是物理地址。
- AP 起来后走与 BSP 相同的 `cpu_protect_init`：CR0.WP/SMEP/SMAP、EFER.NXE、SYSCALL 四个 MSR。

**阅读顺序**：`smp_init` → `arch/x86_64/boot/trampoline.S` → `ap_main`。

## 8.5 APIC 与时钟

- xAPIC 走 MMIO，x2APIC 走 MSR；每个 CPU 各自定型，不能混用。
- APIC 只用于 INIT/SIPI/IPI 和 LAPIC timer；PIT 只用于标定 LAPIC。
- BSP 的 LAPIC tick 推进全局 `jiffies`、驱动调度 tick 与帧缓冲呈现；AP 的 tick 只做本地调度记账。
- IPI 向量必须显式覆盖 IDT 的 catch-all，否则会落到默认异常处理。

## 8.6 中断与异常分流

所有中断/异常最终压出同一种 `intr_frame`：

```
isr_common(f)
  → 向量 >= 32：先 apic_eoi，再调 handler（handler 可能切走）
  → 向量 < 32：异常
       ring 3 → 转信号（SIGSEGV/SIGILL/...）
       ring 0 → panic（带寄存器/栈回溯）
  → IPI：有自己的处理函数，不能走普通 IRQ 路径
```

- EOI 必须在 handler **之前**写：handler 里可能睡眠/切换，EOI 晚了会丢中断。
- #PF 用 `rflags.AC` 区分"页不存在"和"SMAP 拦截"。
- 异常处理只信 CPU 压进来的帧；不要从当前栈猜现场。

## 8.7 锁与锁序

多核下每类状态都有明确的锁；**锁序错了就是死锁，和单核调试无关**：

| 锁 | 保护什么 | 约定 |
|---|---|---|
| `runq_lock` | 所有 CPU 的运行队列 | irqsave；`pick_next` 读队头也在锁内 |
| `task_table_lock` / `pid_lock` | 任务槽与 pid | 只在创建/回收的短临界区；新增嵌套前先核对现有调用链 |
| `pmm_lock` / `kheap_lock` | 物理页与内核堆 | 分配路径短临界区 |
| `mm->lock` | 一个地址空间的 VMA 表、brk、内存账 | irqsave（#PF 也取它）；持锁时不做 I/O；缺页用 `vma_snapshot()` 取快照后出锁 |
| `files->lock` | fd 表（`CLONE_FILES` 线程共享） | irqsave；close/dup2 的释放动作在锁外做 |
| futex 桶锁（256 桶） | futex 等待链 | 桶内只摘/挂链；REQUEUE 要跨两桶时按桶下标升序取锁；`sched_wake_task` 一律锁外 |
| `cache_lock` | 块缓存元数据 | **不跨 `blk_io_*`**；`busy` 槽不能被选中 |
| `blkdev->io_lock` | 每设备请求队列 | 分区嵌套"分区 → 父盘" |
| `fat_fs_lock` / `ext2_fs_lock` | 各自文件系统的变更序列 | 只读 `fs_ops` 不取；变更序列持锁；锁内可嵌套 `cache_lock` |
| `print_lock` / `console_out_lock` | 控制台与帧缓冲拷贝 | 不与调度锁反序 |

详细不变量见 §10。

## 8.8 系统调用入口与出口

- 两道门：`syscall`（`EFER.SCE` → `LSTAR` = `entry_SYSCALL_64`）与 `int 0x80`（`isr128`）。它们压出的 `intr_frame` **逐字段同构**，所以分发层不知道来自哪道门。
- `syscall` 不压栈：stub 自己取内核栈（`cpu_info.entry_stack_top`，与 `TSS.rsp0` 同源）、保存用户 RSP、合成 `rip/cs/rflags/ussp/usss`。
- 出口：`syscall` 路径先检查目标 RIP 规范性，规范则 `sysretq`（rcx=rip、r11=rflags、显式装 rsp），否则退回 `iretq`；`int 0x80` 始终 `iretq`。
- **swapgs 配对**：入口由帧里的 `cs & 3` 判断是否来自 ring 3，是则 `swapgs`；出口在 `iretq/sysretq` 前换回。漏掉配对，`this_cpu_data()` 会读到用户 GS。
- TLS 走 FS：`arch_prctl` 写 `IA32_FS_BASE`；用户 GS 存在 `IA32_KERNEL_GS_BASE`（swapgs 的影子），每个任务在 `switch_to` 时保存/恢复。

**阅读顺序**：`arch/x86_64/boot/entry64.S` 的 `entry_SYSCALL_64` → `isr_common` → `kernel/syscall.c:syscall_do`。

## 8.9 进程资源与线程（M1–M6）

- **资源与执行流分开**：`struct task` 现在只持有四个指针 —— `mm`（pml4/VMA/brk/内存账）、`files`（fd 表）、`fs`（cwd）、`sig`（共享信号处置 + 进程级 pending）。每个对象自带 `refcnt`，**只有最后一个 put 能销毁它**（`kernel/sched/process.c`）。`sys_exit` 只递减，`sys_waitpid`/无主 corpse 回收才真正销毁；因此线程组里死一个线程不会拆掉别人还在用的地址空间。
- **clone(48)**：`CLONE_VM/FILES/FS/SIGHAND` 是"再取一个引用"，不复制；`CLONE_THREAD` 要求 VM+SIGHAND（同 Linux），子线程 `tgid` 继承、`parent_pid=0`（不可 wait）、`CLONE_SETTLS` 覆盖 FS base。`fork` 是"全部复制"的另一条路径，两者共用同一套 put 规则。
- **信号**：同步故障（SIGSEGV/BUS/ILL/FPE）永远 `send_signal(current, ...)`，精确打给肇事线程；`kill(pid)` 走 `send_signal_group`，由任一未屏蔽线程接手，全组都屏蔽时停在 `sighand->pending`，解锁后由 `do_signal_check` 领取。SIGKILL/SIGSTOP 发给全组。
- **futex(49)**：键是 `(mm, uaddr)`，等待节点内嵌在 task 里（一个线程同时只等一个字），256 桶自旋锁；`sys_exit` 先 `futex_cleanup` 再放槽位。
- **内核栈**：每线程 32 KiB + 栈底一页**不映射**的 guard（`KSTACK_VMA`，PD 144..145 的物理页由 `pmm_reserve` 排除，见 `kernel/main.c`）；`#DF` 走 IST1（`arch/x86_64/cpu.c`），栈溢出时仍能报出 double fault 而不是 triple fault。
- **锁**：`mm->lock`（VMA/brk/账，irqsave —— #PF 也走它）、`files->lock`（fd 表，irqsave）、futex 桶锁；缺页路径用 `vma_snapshot()` 在锁内取快照 + 文件引用，出锁后再分配/读文件。pmm 的每 CPU `pcache` 已是分配快路径，全局 `pmm_lock` 只在大块和缓存空/满时进入。

## 8.10 改代码前必须记住

1. AP 的 `ready` 必须先于任何控制台输出。
2. EOI 在 handler 之前。
3. IPI 向量必须显式覆盖 catch-all。
4. 任何"能被中断路径拿到"的锁必须 irqsave；`fat_fs_lock`/`ext2_fs_lock` 是唯一例外，因为它们永不进中断路径。
5. `swapgs` 的入口/出口必须成对；新增 ISR 桩照抄 `SWAPGS_IN/OUT`。

## 8.11 维护提示

- 锁表只在 8.7 写一次；新增锁时同时更新 §10。
- 中断向量/超时数值不抄；写"见 `arch/x86_64/include/sys/apic.h`"。
- 真机/固件差异（GRUB 版本、FADT 偏移）进 `GAP_ANALYSIS_DONE.md` 或 `../BUILD/ERROR.md`。
