# §8 SMP、ACPI 与中断

> 本文回答：第二颗 CPU 怎么起来、中断怎么进内核、多核下哪些锁是必须的、系统调用入口/出口在 ring 切换时做了什么。超时、向量号、锁的数量等数值见 `include/sys/smp.h`、`arch/x86_64/include/apic.h` 与 `arch/x86_64/`。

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
| `kernel/sched/sched.c` | 每 CPU 队列与各自 `rq_lock` | `runqueue_*`、`switch_to` |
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
- MADT 给出 AP 的 APIC ID 列表；FADT/DSDT 给 `shutdown(40)` 的断电/重启参数。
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
- IPI 向量必须显式覆盖 IDT 的 catch-all，否则会落到默认异常处理。当前向量：`0xF0` 重调度、`0xF2` stop、`0xF3` TLB shootdown。
- **TLB shootdown**（`kernel/mm/tlb.c`）：`mm->active_cpus` 在 `switch_to` 的 CR3 切换前后原子置/清；`tlb_shootdown_mm(mm, va, len)` 本地按范围 `invlpg`，远端逐 CPU 发 `0xF3` 并等 ack。发送锁只包住“发布序列号 + 发 IPI”，释放后开中断等待，ack 用 `ack >= seq` 判定；page table 释放前必须先等完 ack。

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
| `rq_lock`（每 CPU 一把，`cpu_info`） | 该 CPU 的运行队列与 `nr_running` | irqsave 叶子锁；`pick_next` 在锁内摘头并发布 `cpu_id`；跨队列搬任务按 CPU id 升序取两把（`rq_lock_pair`） |
| `task_table_lock` / `pid_lock` | 任务槽与 pid | 只在创建/回收的短临界区；新增嵌套前先核对现有调用链 |
| `pmm_lock` / `kheap_lock` | 物理页与内核堆 | 分配路径短临界区；堆的每 CPU magazine 只在本地 CPU 关中断访问 |
| `mm->lock` | 一个地址空间的 VMA 表、brk、内存账 | irqsave（#PF 也取它）；持锁时不做 I/O；缺页用 `vma_snapshot()` 取快照后出锁 |
| `mm->pt_lock` | 一个地址空间的用户页表（叶/中间表页的读写与回收） | irqsave；#PF 与 kswapd `swap_out` 共用；锁序 **`mm->lock → pt_lock`**（brk、mprotect 尾段嵌套），其下只挂叶子锁（pmm/lru/sw/io）；持锁不做 I/O（`vma_writeback` 逐页取锁、帧 `pmm_ref` 钉住后锁外做 ext2 写）；等 shootdown ack 必须先释放锁（swap_out 存完 entry 即解锁）；`mm_put` 的整棵树销毁在锁内走完。**已知边界**：#PF 等锁最坏 = 持有者跑完一段拆解/安装循环，实测 13610 页 teardown 在 TCG 下也远低于 ~1.8 s 的 `[stall]` 窗口；持锁者无睡眠、无 I/O，等待必有界 |
| `files->lock` | fd 表（`CLONE_FILES` 线程共享） | irqsave；close/dup2 的释放动作在锁外做 |
| futex 桶锁（256 桶） | futex 等待链 | 桶内只摘/挂链；REQUEUE 要跨两桶时按桶下标升序取锁；`sched_wake_task` 一律锁外 |
| `cache_shard->lock`（16 片） | 块缓存元数据（每片 4 槽、独立 LRU） | **不跨 `blk_io_*`**；一个 sector 只属一片；`busy` 槽不能被选中；跨片操作逐片取放，从不同时持两把 |
| `blkdev->io_lock` | 每设备请求队列 | 分区嵌套"分区 → 父盘" |
| ext2 `ino_locks[64]` / `grp_locks[groups]` / `gd_lock` / `ns_lock` | 一个 inode 的目录块与记录 / 一个块组的位图 / 空闲计数与描述符回写 / 多 inode 命名操作 | 可睡眠 mutex；锁序 **inode → group → gd**；`ns_lock` 只包 link/unlink/rmdir/rename（一次一个），create/mkdir/write 只取一把 inode 锁 |
| `fat_fs_lock` | FAT32 变更序列 | 可睡眠 mutex；只读 `fs_ops` 不取 |
| `print_lock` / `console_out_lock` | 控制台与帧缓冲拷贝 | 不与调度锁反序 |
| `tlb_send_lock` | shootdown 的"发序列号 + IPI" | 只包发送；等 ack 在锁外且开中断 |

详细不变量见 §10。

## 8.8 系统调用入口与出口

- 两道门：`syscall`（`EFER.SCE` → `LSTAR` = `entry_SYSCALL_64`）与 `int 0x80`（`isr128`）。它们压出的 `intr_frame` **逐字段同构**，所以分发层不知道来自哪道门。
- `syscall` 不压栈：stub 自己取内核栈（`cpu_info.entry_stack_top`，与 `TSS.rsp0` 同源）、保存用户 RSP、合成 `rip/cs/rflags/ussp/usss`。
- 出口：`syscall` 路径先检查目标 RIP 规范性，规范则 `sysretq`（rcx=rip、r11=rflags、显式装 rsp），否则退回 `iretq`；`int 0x80` 始终 `iretq`。
- **swapgs 配对**：入口由帧里的 `cs & 3` 判断是否来自 ring 3，是则 `swapgs`；出口在 `iretq/sysretq` 前换回。漏掉配对，`this_cpu_data()` 会读到用户 GS。
- TLS 走 FS：`arch_prctl` 写 `IA32_FS_BASE`；用户 GS 存在 `IA32_KERNEL_GS_BASE`（swapgs 的影子），每个任务在 `switch_to` 时保存/恢复。

**阅读顺序**：`arch/x86_64/boot/entry64.S` 的 `entry_SYSCALL_64` → `isr_common` → `kernel/syscall/syscall.c:syscall_do`。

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
4. 任何"能被中断路径拿到"的锁必须 irqsave；`fat_fs_lock` 与 ext2 的 inode/group mutex 不进中断路径，用可睡眠 mutex（`include/sys/wait.h`）。
5. `swapgs` 的入口/出口必须成对；新增 ISR 桩照抄 `SWAPGS_IN/OUT`。

## 8.11 维护提示

- 锁表只在 8.7 写一次；新增锁时同时更新 §10。
- 中断向量/超时数值不抄；写"见 `arch/x86_64/include/apic.h`"。
- 真机/固件差异（GRUB 版本、FADT 偏移）进 `GAP_ANALYSIS_DONE.md` 或 `../BUILD/ERROR.md`。

## 8.12 SMP 扩展性：目标锁层级与 P0 度量（2026-12-20）

P0–P5 扩展性改造期间的目标锁层级（外层 → 内层）：

`rq.spin → inode.mutex → group.mutex → shard.spin → dev.io_lock`

- 自旋锁不跨 I/O、不跨 `schedule()`；`spin_depth` 断言继续兜底。
- inode/group mutex 可以睡眠；同一时刻最多持一把 group mutex，跨组回退必须"先释放再取"。
- TLB shootdown、`irq_lock` 在所有上述锁之外。
- `gd_lock`（空闲计数 + 描述符/超级块回写快照）只出现在 ext2 收尾路径的最内层；回写在锁外进行，用 `gd_gen` 判据决定是否清 `space_dirty`。

P0 观测工具：

- `/proc/lockstat`：`spin_fast` / `spin_slow` / `mutex_lock` / `mutex_slow`，按 CPU 聚合（`include/sys/percpu.h` 的每 CPU 计数，`kernel/fs/procfs.c` 汇总）。
- `smpbench`：`-t N [-p phase]`，phase 为 `syscall|pagefault|fork|forkexec|create|read|pipe`，输出 `phase=... threads=... ops=... us=...`；用于 1/2/4 线程 × 1/2/4 vCPU 的对比。
- smoke 增加 `smp4` 形态：只证明四核功能正确，性能数字在 KVM 上取。

## 8.13 P1–P5 落地（2026-12-20）

| 阶段 | 内容 | 关键文件 |
|---|---|---|
| P1 | 每 CPU `rq_lock` + `nr_running`；`pick_next` 锁内摘头并发布 `cpu_id`；`rq_cpu` CAS 认领；tick push 到空闲 peer、idle 从最忙 peer pull；`cpus_allowed` 位图；`switch_finish` 用一对 fence 与 `runqueue_add` 完成"唤醒 vs 切出"交接 | `kernel/sched/sched.c`、`idle.c`、`include/sys/percpu.h` |
| P2 | PCP 扩到 order 0..2（每 CPU 每阶独立水位 `{32,16,8}`，批量补/退）；kheap 每 CPU magazine（每 bin 每 CPU LIFO，小 bin 8 槽、页级 2 槽；kfree 用 magic CAS 认领，`kheap_trim` 先倒空本地 magazine；`heap_used` 原子记账） | `kernel/mm/pmm.c`、`kernel/mm/kheap.c` |
| P3 | blk_cache 16 分片（每片 4 槽、独立锁与 LRU，`hash(dev,lba)`）；ext2 每 inode 64 条 stripe mutex + 每组位图 mutex + `gd_lock` 计数/回写 + `ns_lock` 串行多 inode 命名操作；分配从本 CPU 号对应的组开始扫 | `kernel/fs/blk_cache.c`、`kernel/fs/ext2/*` |
| P4 | IOAPIC 路由表 + 每 CPU IRQ 计数 `irq_counts`/`irq_cpu_counts`；`/proc/irq/<n>/smp_affinity` 可读写（写：mask→改路由→unmask，v1 取掩码中编号最小的在线 CPU，读回实际单 bit）；`/proc/interrupts` 每 CPU 一列；COW 破裂与 fork 写保护后补 TLB shootdown（释放旧帧前） | `arch/x86_64/acpi/apic.c`、`isr.c`、`kernel/mm/pagefault.c`、`vmm.c`、`kernel/fs/procfs.c` |
| P5 | PCI 固定容量设备表（bus/dev/fn、vendor/device、class、BAR、IRQ line/pin、capability 位、command），C56 host-bridge 守卫保留；AHCI 改为查表探测；`/proc/diskstats`（每设备 reads/writes/sectors）与 `/proc/iostat`（每 CPU 块请求数） | `kernel/drivers/pci.c`、`ahci/*`、`include/sys/percpu.h`、`kernel/fs/procfs.c` |

顺带修复：`copy_to_user` 的"检查后又被 fork 写保护"窗口——ring-0 写用户只读页时，若 PTE 带 `PG_COW` 就在 #PF 里就地破裂并重试（原先无 fixup 表，直接 panic）。

P0 基线（TCG、4 vCPU，仅功能参考，不代表 KVM 性能）：

- `syscall` 4 线程 800k ops / 240 ms；`pagefault` 40960 页 / 815 ms；`fork` 800 次 / 171 ms；`create` 2000 次 / 36 s。
- `/proc/lockstat` 在 create 后约 `spin_fast 1.02M`、`spin_slow 83k`、`mutex_slow 4k`。
