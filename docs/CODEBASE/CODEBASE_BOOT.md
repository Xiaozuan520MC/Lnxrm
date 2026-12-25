# §2 启动：从 bootloader 到 idle_loop

> 本文回答：`bzImage` 里的几段东西怎么接力、`start_kernel` 为什么是这个顺序、UEFI/BIOS 两条路径在哪里分叉。具体物理地址与偏移以 `arch/x86_64/boot/*.S`、`arch/x86_64/boot/*.ld` 为准。

## 2.1 全景

```
bootloader（BIOS -kernel / GRUB BIOS linux / GRUB EFI）
  → setup.bin（实模式，切长模式）
  → 解压 stub（0x100000）
      BIOS 32 位入口 → 64 位主体
      EFI 两个 64 位入口 → efi_common → 64 位主体
  → inflate（0x200000 执行，gzip 在 0x300000，输出回 0x100000）
  → _start64（物理入口）→ start_kernel
  → sched_init → kernel_spawn("/bin/init") → idle_loop
```

## 2.2 代码地图

| 文件 | 职责 |
|---|---|
| `arch/x86_64/boot/setup.asm` | 实模式 setup：boot header、暂存 loader 参数、切长模式、跳到解压 stub |
| `arch/x86_64/boot/decompress_head.S` | 解压 stub 的四个入口与 64 位主体 |
| `kernel/lib/inflate.c` | gzip/DEFLATE 解压；同一份源码也单独链成 `inflate.elf` |
| `arch/x86_64/boot/entry64.S` | `_start32`/`_start64`、初始页表、BSP 早期入口 |
| `kernel/main.c` | `start_kernel`：所有初始化的顺序表 |
| `scripts/bzimage.py` | 构建期回填 header、检查解压预算 |

## 2.3 bootloader 交来的参数

两条来源，最后都汇合到 `start_kernel`：

- **legacy BIOS/CSM**（QEMU `-kernel`、GRUB BIOS `linux`）：loader 把 `boot_params` 指针放在固定低地址；QEMU 与 GRUB 的写法不同，内核用 `boot_params_pa()` 读取并校验。
- **UEFI**（GRUB EFI）：64 位 stub 在解压前把 `boot_params`、EFI system table 写进一个 handoff 块（magic `"EFI!"`），因为 32 位指针可能被截断；`boot_params_pa()` 先查 magic，再退回 legacy 位置。

**新增 loader 来源时，只改 `boot_params_pa()` 与对应的 stub 入口，不要在每个初始化函数里判断来源。**

## 2.4 解压 stub 的四个入口

| 入口 | 谁用 | 要点 |
|---|---|---|
| 32 位入口 | GRUB BIOS `linux` | 保存 loader 的 `ESI`（boot_params），自建临时 GDT/页表，开长模式后跳到 64 位主体 |
| `decompress_entry64` | `setup.bin` 回填的目标 | 从 GDT 重载数据段，清掉 handoff magic，进主体 |
| 64 位启动协议入口 | GRUB 2.14 EFI | 在 ExitBootServices 后进入，自带 `boot_params`；stub 自己装 GDT/页表并切 CR3 |
| EFI handover 入口 | GRUB ≤ 2.12 | 带 image/EFI system table/boot_params；header 的 `handover_offset` 按 Linux 约定回填 |

- 两个 EFI 入口共用 `efi_common`：先写 handoff 块，再装 GDT/页表/CR3。
- 32 位入口与 `0x200/0x400` 的偏移是硬编码，改 32 位 stub 大小时必须保证它仍在第一个 0x200 内。
- 临时 GDT 必须放在解压输出区之外：inflate 结束后 `_start64` 还要重载数据段，GDT 被内核镜像覆盖就会 #GP → 三重故障。

## 2.5 64 位解压主体

1. 设初始栈（满足 C 调用的 16 字节对齐约定）。
2. 把 stub 里的 inflate 器搬到 0x200000，把 gzip 数据搬到 0x300000。
3. 按 SysV 四参数跳 `inflate_main`：压缩数据、输出地址、压缩长度、`_start64` 物理入口。
4. `inflate()` 校验 gzip 头，解 stored/fixed/dynamic 三种块，末尾核对 CRC32/ISIZE；成功后跳到 `_start64`。

串口标记（`-serial stdio`）是这条链的唯一早期证据：`E`（EFI 入口）、`D`（解压主体）、`1`（inflate 搬完）、`2`（gzip 搬完）、`I`（即将 inflate）。

## 2.6 UEFI 的额外约束

- 内核声明 `relocatable_kernel=0`、`pref_address=0x100000`，GRUB 的 relocator 因此把 payload 固定在低地址并预留一段窗口；handoff 块、临时 GDT、页表都在预留区内。
- EFI 入口不依赖 loader 的 GDT/页表：自己装 GDT、建 0..6 MiB 恒等页表并切 CR3；EFI 下不重载 CS（loader 已是 64 位）。
- ACPI RSDP 的查找顺序：`boot_params.acpi_rsdp_addr` → EFI ConfigurationTable → 传统 BIOS 区域。
- ExitBootServices 在 GRUB 2.14 路径上已由 loader 调用；handover 路径仍带 boot services，但内核不依赖任何 firmware 服务。

## 2.7 start_kernel 的顺序（顺序即契约）

| 阶段 | 做什么 | 为什么必须在这 |
|---|---|---|
| 1 | `console_init → gdt_init → cpu_set_gs_base → idt_init` | IDT 就位前任何异常都是三重故障，无痕复位 |
| 2 | 读 EFI 信息 → 收集 E820 → 横幅 → VBE → cmdline | 后面所有初始化都要用内存图/显示/参数 |
| 3 | `ktest_run(EARLY)` | CPU/启动基础自测 |
| 4 | `cpu_init_percpu` → `pmm_reserve` ×N | 固定窗必须先登记，播种才能避开 |
| 5 | `pmm_init → vmm_init → kheap_init` | 物理页 → 页表 → 堆，后者依赖前者 |
| 6 | `acpi_init → cpu_init → pit_init` | 读 ACPI 表需要 vmm；保护位/SYSCALL MSR 在 CPU init 收尾 |
| 7 | `ktest_run(MM)` | 内存子系统自测 |
| 8 | `fb/ps2/serial_irq/vfs/ahci` → `vfs_try_mount_disk` | 设备与根文件系统；根挂不上就是挂不上 |
| 9 | 全局构造 → `sched_init` | 调度器需要前面所有基础 |
| 10 | `ktest_run(LATE)` + 汇总 | 文件系统/驱动挂好后的自测 |
| 11 | `kernel_spawn("/bin/init")` | 第一个用户进程 |
| 12 | LAPIC 标定 → `smp_init` → LAPIC timer | AP 需要 BSP 已标定 |
| 13 | `[boot] ready` → `sti` → `sysfs_init()` → `idle_loop` | sysfs 放在中断打开之后：一次慢 walk 不能吞掉启动；`sti` 之前不得有任何可能阻塞的初始化（BSP 冻结 = jiffies/sleep 全停） |

改动顺序前先问：**后面的步骤是否依赖前面建立的状态？** 例如把 `acpi_init` 移到 `vmm_init` 前，读表会 #PF。

## 2.8 手工同步的硬编码

以下三处共享同一组物理页表/地址常量，改一处必须改另两处：

- `arch/x86_64/boot/kernel.ld`（段布局与边界符号）
- `arch/x86_64/boot/entry64.S`（初始页表物理地址）
- `kernel/mm/vmm.c`（同一组常量 + `__text_end`/`__rodata_end`/`__bss_end` 决定 W^X）

`t_mm.c` 的 `test_vmm_kernel_wx` 钉住 W^X 落点；启动链的串口标记钉住解压路径。

## 2.9 阅读顺序

`arch/x86_64/boot/setup.asm` → `arch/x86_64/boot/decompress_head.S` → `_start64`（`arch/x86_64/boot/entry64.S`）→ `kernel/main.c:start_kernel` → `kernel_spawn` → `idle_loop`。

## 2.10 维护提示

- 初始化顺序变了只改 2.7 的表；不要在别处重复一遍。
- 地址/偏移不抄全文，写"见 `arch/x86_64/boot/*.S`"。
- 默认启动必须安静：`[stall]`/`[lock]` 只在异常时直写串口与 VGA 底行，`diag` 命令行才放系统调用轨迹与心跳；新增诊断默认不打印。
- 某次启动问题的根因写 `GAP_ANALYSIS_DONE.md` 或 `../BUILD/ERROR.md`。
