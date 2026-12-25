# §1 总览：目录、产物与构建链

> 本文回答：仓库里每个目录是干什么的、`make` 产出什么、一条 `bzImage` 是怎么拼出来的。具体常量值不在这里，见各头文件。

## 1. 一句话定位

x86-64 freestanding 单体内核：C 写主体，NASM 写启动/中断/上下文切换；产出 Linux boot protocol 的 `bzImage`，从 ext2 系统盘挂根并运行自带 shell 和用户态程序。

## 2. 构建产物

| 产物 | 是什么 | 谁生成 |
|---|---|---|
| `build/bzImage` | 可引导镜像：`setup.bin` + `decompress.bin` + `vmlinux.bin.gz` | `Makefile` + `scripts/bzimage.py` |
| `build/vmlinux.elf/.bin/.map` | 内核 ELF / 裸 payload / 链接映射 | `ld.lld`（`arch/x86_64/boot/kernel.ld`） |
| `build/disk.img` | ext2 系统盘（`/README.md`、`/bin`、`/mod`、`/lib`） | `scripts/pack_img.py` + `mke2fs`/`debugfs` |
| `build/user/<name>` | 用户程序 ELF（`init` 静态，其余动态） | `userland/Makefile` |
| `build/mod/<name>.km` | ring3 驱动模块（`/mod` 里同名） | `userland/Makefile` |
| `build/lnxrm.iso` | GRUB 引导 ISO（只有 bootloader + 内核） | `make imageiso` |
| `build/obj0/`、`build/obj1/` | `KTEST=0/1` 两套对象，切换只重链 | `Makefile` |
| `build/smoke/` | smoke 的串口转写与伪造镜像 | `scripts/smoke_test.py` |

## 3. 目录地图

```
arch/          启动与体系结构相关
  lnxrm_syscalls.def      syscall 编号/入口/门的唯一列表（X-macro，内核与用户态共用）
  x86_64/                 唯一体系结构目录
    boot/                 setup.asm、decompress_head.S、entry64.S、
                          trampoline.S、kernel.ld/inflate.ld/decompress.ld
    acpi/                 ACPI（MADT 等）与 APIC/LAPIC 编程
    include/              x86_64 专用头文件：boot.h、io.h、cpu.h、acpi.h、apic.h
    cpu.c                 GDT/TSS/IDT/PIT/LAPIC、保护位
    isr.c                 异常/IRQ 分发、IPI 处理

include/       通用头文件
  uapi/                   用户态可见 ABI：错误码、ABI 结构、DL/TLS、PS/2 键码
  fs/                    ext2/fat32/disk 头文件
  sys/                   内核内部接口：sched/vfs/spinlock/percpu/cred...
  mm/                    物理/虚拟内存接口
  （其余）                console/pci/elf 等

kernel/        内核主体
  main.c                  start_kernel：所有初始化的顺序表
  syscall/                系统调用表与分发（syscall.c）、sys*.c 子系统实现
  print.c/klog.c          控制台格式化与日志环
  smp_percpu.c            per-CPU 数据、GS base、AP 拉起与 IPI
  backtrace.c/cred.c/rtc.c/random.c/stack_guard.c/kassert.c
  sched/                  task/fork/clone/execve/exit、进程资源与线程、RR 调度、ELF 装载、信号、futex
  mm/                     pmm（buddy）、kheap、vmm、vma、pagefault、pagecache、rmap、reclaim、oom
  fs/                     vfs、pipe、blk_cache、mbr、devfs
    ext2/                 ext2 挂载/目录/文件/块层/inode（单层）
    fat32/                FAT32 挂载/目录/文件/元数据/journal
  ipc/                    dipc 驱动 IPC 通道、命名共享内存（shm_open/shm_unlink）
  drivers/                串口、PS/2 总线代理与键鼠、AHCI、帧缓冲、输入事件
  lib/                    inflate（启动解压，也单独链成 0x200000 的 blob）、string

ktest/         启动自测框架与 t_*.c
userland/      bin/ 用户程序（测试/演示：systest、fsstress、smpbench、smpchild、aslrtest）、mod/ ring3 驱动、lib/ crt0 + ulib、lib/tlib 测试套件与夹具、ldso/
scripts/       bzimage.py（构建期回填/检查）、pack_img.py（造盘）、smoke_test.py（唯一测试入口）
docs/          BUILD/ 构建运行、CODEBASE/ 代码导读、GAP_ANALYSIS*.md 差距与历史、image/ 图标
```

## 4. bzImage 构建链

```
vmlinux.elf ──objcopy──► vmlinux.bin ──gzip──► vmlinux.bin.gz ─┐
                                                             ├─► bzImage
decompress.elf（解压器 @0x200000）──objcopy──► decompress.bin ─┤
                                                             │
setup.asm ──nasm──► setup.bin（回填 jmp 到 decompress_entry64）┘
```

- `scripts/bzimage.py` 是这条链上唯一的构建期脚本，三个子命令：
  - `check`：断言解压输出/gzip 输入不越过固定内存区；
  - `patch-setup`：把 `setup.bin` 的哨兵 jmp 回填成解压 stub 的 64 位入口；
  - `patch`：填 boot header（`setup_sects`/`syssize`/`init_size`/`handover_offset`）并校验 `HdrS`/`0x55AA`/对齐。
- 三个构建期常量（`compressed_size`、`kernel_entry_phys`、`inflate_main`）由 Makefile 生成 `.S` 烘进解压器。
- 细节和失败对照见 `../BUILD/BUILD.md`、`../BUILD/ERROR.md`。

## 5. 常量住在哪

不在这里抄值，按主题找：

| 主题 | 头文件/源文件 |
|---|---|
| CPU 数、任务/描述符上限 | `include/types.h` |
| 内核栈、调度量子 | `include/sys/sched.h`、`kernel/sched/sched.c` |
| PMM 窗口、buddy 阶数、堆箱 | `include/mm/mm.h`、`kernel/mm/pmm.c`、`kernel/mm/kheap.c` |
| 用户地址空间窗口、VMA | `include/mm/vma.h`、`kernel/mm/vmm.c` |
| syscall 编号与 ABI 结构 | `arch/lnxrm_syscalls.def`、`include/uapi/lnxrm_abi.h` |
| 信号、凭据、配额 | `include/uapi/lnxrm_abi.h`、`include/sys/cred.h` |
| 块缓存、挂载表 | `include/fs/disk.h`、`kernel/fs/vfs/vfs.c` |
| PS/2 键码与鼠标协议 | `include/uapi/lnxrm_keys.h`、`include/uapi/ps2-*.h` |

## 6. 阅读顺序

1. 本文 → §2 启动：先知道机器怎么起来。
2. §5 系统调用：知道用户态怎么进内核。
3. §3 内存 / §4 进程：内核最重要的两套对象。
4. §6 文件系统 / §7 驱动：外设与持久化。
5. §8 SMP：把前面的单核路径放进多核。
6. §9 自测 / §10 不变式：怎么验证、改代码前看什么。

## 7. 维护提示

- 目录/产物变了改第 3、4 节；**不要**把常量值抄进第 5 节，只写"住在哪"。
- 新增构建期脚本时，先想它是否该并入 `scripts/bzimage.py` 或 `pack_img.py`，避免脚本碎片化。
- 历史原因（为什么删了 IDE、为什么换 ext2）写 `../GAP_ANALYSIS_DONE.md`，本文只描述现状。
