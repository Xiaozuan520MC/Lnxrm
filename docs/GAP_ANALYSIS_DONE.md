# lnxrm 差距分析：已收口条目（原 GAP_ANALYSIS.md 第 6 节）

> 2026-11-24 从 `GAP_ANALYSIS.md` 拆出：那篇只留**仍然开放**的条目（§1–§5），已关闭的全部在本文。
> 编号 C1–C72 是稳定 ID（README 与代码注释有交叉引用），不重排；本文小节号沿用原文的 **§6**，散见各处的「第 6 节」即指这里。
> 各轮次的基线与新增摘要仍在 `GAP_ANALYSIS.md` 头部。

## 6. 已收口条目

一行一条，只记结论与关键坑；实现细节看对应 ktest 用例与 git log。

- **2026-10-25**：C16 写超卷拒 `ENOSPC`、C17 LFN 校验和/序号、C19/C20/C21 静默损坏三件（`O_TRUNC` 落盘、按槽写回、找不到 dirent 回滚 EIO）、C23 目录扩链、C27 三道同步门 + `SYS_sync`、C29 `bps==512`、C35 空写回 0、C38 BPB 校验、C40 close 两层释放、C41 访问位、C44 getdent 小缓冲 `EINVAL`。

- **2026-10-30 边界与校验**：C30 getdent 恢复点游标、C31 LFN 260 字符缓冲、C32 表项 >2^28 拒挂载、C33 `max_cluster` 上限、C34 resolve 全对象清零、C36 MBR/EBR 范围与链遍历；目录结束符回归规范（0x00 止看、0x05 活记录），单簇自环即断。

- **2026-11-04 挂载与设备**：C28 分区先注册入 `diskinfo`、C39 挂载 ops/priv 成对下传、C43 close CAS 计数不回绕、C47 最长前缀路由 + `vfs_umount`（不加 syscall，ABI 冻结）、C55 IDE 写后 `0xE7` FLUSH 查返回。

- **2026-11-05 中断 I/O 与容量**：C49 AHCI 中断驱动、C51 多盘挂载分流（`/bin/init` 挂 `/`、余挂 `/mnt`）、C53 IDE LBA48；#UD 根因修复（`isr_common` 只发布 ring-3 帧）；q35 幻影盘回收。

- **2026-11-06 双缓冲与 LFB 写合并**：呈现频率门只认首 tick、`present` 全程持 `console_out_lock`、`panic()` 改无锁 flip；每 CPU PAT/MTRR 写合并（固件 UC 覆盖则落 UC）。

- **2026-11-07 匿名 mmap / 缺页分发 / COW fork**：42/43 匿名映射 + VMA 登记 + 需求分页（`brk` 上限移到 `MMAP_LO`）、`page_fault_try_fix` 三段分发、COW 共享帧（先复制再换 PTE）。

- **2026-11-07 栈保护页与 mprotect**：64 KiB 守护区永不映射 + RSP 邻近检查；44 `mprotect` 作用任意范围、授予 W 永不分配（共享帧标 `PG_COW`）；#PF `err` 位逐位认；拷贝门先补页；修 `MMAP_LO` 1 TiB 错值。

- **2026-11-03**：FAT 表分帧驻留（挂载上限改由物理内存决定）；`sched_wake_task` 自死锁修复；`t_input` waitlist 补排空。

- **2026-11-08 大扫除 1、2 轮**：信号表压实成 1..13 无空洞；删 11 处零引用 include、6 处重复逻辑合并；`syscall_do` 表驱动化；`systest.c` main 拆分。

- **2026-11-09 大扫除第 3 轮**：`isr_common`/`ahciProbe`/`sys_execve`/`fat_mount`/`fat_scan_dir_at` 函数瘦身（输出逐字不变）；smoke `SYSTEST_TAGS` 按 `SYSCALL_LAST` 现算。

- **2026-11-09 文件映射**：42 扩成 Linux 六参（匿名 + `MAP_SHARED` 共享页缓存 + `MAP_PRIVATE` 自有帧）；校验全在选址之前；写回只在 munmap/exec/exit 三处，脏页由硬件 `PG_D` 认定。

- **2026-11-11 stat / gettimeofday**：45 `stat` 56 字节路径元数据（不发描述符，size 取实时值）；46 `gettimeofday` CMOS 采样一次 + TSC 演进，单调不回退。

- **2026-11-12 OOM Killer**：用户缺页取不到帧时杀持有最多用户页的进程，一次短缺只杀一个、闩由帧真出手开；能回答的失败照旧只回答。

- **2026-11-12 死代码删除**：`isr.c` 的 `irq==7||irq==15` 里 `intno==0xFF` 分支可证不可达并删除，判据不变。

- **2026-11-12 内核 W^X**：`kernel.ld` 段边界 + `vmm_kernel_wx()` 按段给镜像两个别名赋权（text R-X / `.rodata` R-- / data、bss RW-），镜像外低内存与共享槽保持 `P|W`（AP trampoline 可执行）；ktest 逐页钉点。

- **2026-11-13 PP0 批次**：C4 `pick_next` 队头读纳入 `runq_lock`；C62 运行队列改尾插 FIFO/RR（钉 LIFO 的用例同步改写）；C10 半修——`blkdev` 每设备 `io_lock` + FIFO 队列两段式入队/排空，删 `ide_lock`/`ahci_lock`；smoke 加 `--repeat N` 连跑门。

- **2026-11-13 PP1 C7 半修**：`cache_lock` 改纯元数据锁——fill 先占槽、写回先拷任务自己的弹跳缓冲，victim/purge 跳 `busy` 槽，`blk_io_*` 全移到锁外；tick 回写门改 `trylock`；`fat_fs_lock` 改 `spin_lock_irqon` 不接管中断状态。

- **2026-11-14 换链（LLVM 工具链）**：`ld`→`ld.lld`、`objcopy`→`llvm-objcopy`；删 `--no-warn-rwx-segments`；`kernel.ld` 把孤儿段 `.trampoline` 显式摆成输出段。

- **2026-11-14 构建提速（KTEST 对象分目录）**：`OBJDIR := $(BUILD)/obj$(KTEST)`，两模式并存，删旧 `.ktest-mode-<n>` stamp，切换 0.2 s。

- **2026-11-15 注释清理**：只动注释、代码零改动——删复述代码的废话、历史叙事与多处重复，保留结构横幅、行尾契约、测试 ID 与非显然的「为什么」。

- **2026-11-15 PP2 可观测性最小集**：新增 `klog.h`/`klog.c`/`backtrace.c`/`t_klog.c`。loglevel 四级、只过滤控制台、环恒录；崩溃环 96 槽 ×160 B，panic 路径锁一律 `spin_trylock`；backtrace 帧指针走链，`Makefile` 加 `-fno-omit-frame-pointer`。

- **2026-11-15 PP3 `pipe(47)`**：新增 `pipe.h`/`kernel/fs/pipe.c`/`t_pipe.c`；`LNXRM_SYSCALL_LAST` 46→47、`LNXRM_EPIPE=-32`（信号表无 SIGPIPE 号，只回 errno 不发信号）。

- **2026-11-15 PP4 shell `\|`/`<`/`>`**：只改用户态 `lsh.c`/`cat.c`，内核与 ABI 零改动。

- **2026-11-15 用户态收敛（`rn` 并入 `mv`、`sh` 改名 `lsh`）**：程序数 16→15，删 `rn.c`，`sh.c`→`lsh.c` 且 `init.c` 三处 `/bin/sh` 同步改，提示符 `root@lnxrm$` 不动。

- **2026-11-15 syscall 轮（`reboot`/`chdir`/`getcwd` + lsh `cd`/`pwd` + `ls` 无参修复）**：`LNXRM_SYSCALL_LAST` 47→50、`LNXRM_ERANGE=-34`，`reboot`(48) 挂 `GATE_ADMIN`，用户程序数 15→16；`ls` 无参改 `kgetcwd()` 回退 `"/"`。

- **2026-11-16 S0 `shm_open(51)`/`shm_unlink(52)` 共享内存对象**：新增 `include/sys/shm.h`、`kernel/fs/shm.c`、`ktest/t_shm.c`；`LNXRM_SYSCALL_LAST` 50→52。

- **2026-11-17 S1a `dipc_open(53)`/`dipc_recv(54)`/`dipc_send(55)` 驱动 IPC 通道**：新增 `include/sys/dipc.h`、`kernel/ipc/dipc.c`、`ktest/t_dipc.c`；`LNXRM_SYSCALL_LAST` 52→55。

- **2026-11-18 死代码删除：initramfs 整套 + `ide.c` + smoke 切 q35**：删 `kernel/fs/initramfs.c`、`scripts/mkinitramfs.py`、`vfs_mount_initramfs()` 回退及相关声明、`Makefile` 的 `initramfs` 目标族、`arch/kernel.ld` 的 `.initramfs` 段；删 `kernel/drivers/ide.c`，`SMOKE_QEMU_ARGS ?= -machine q35`，`main.c` 删 `ide_init()`。

- **2026-11-18 S1b 键盘通道 + ring3 驱动模块**：解码器单源——`include/abi/keyboard.h`，内核 `kernel/drivers/keyboard.c` 持自己的状态结构，导出 `kbd_process_sc()`/`kbd_decode_init()`。IRQ1 桩 ADDITIVE 不 REPLACE，`kbd_decode_init()` 排在 ktest 之后。模块 `userland/mod/keyboard.c` 不 mmap 环，成功路径不打印。`init.c` 新增 `spawn_modules()`，扫 `/mod`，`.km` 后缀大小写不敏感，一模块一子进程，pid 1 永不因此退出。

- **2026-11-18 S1b 第二半：鼠标通道**：`include/abi/mouse.h`，`lnxrm_mouse_decode()`，`ms_feed_byte` 逐字节等价，`t_mouse`/`t_input` 断言一字未改。IRQ12 桩镜像原始字节。模块 `userland/mod/mouse.c` 成功路径不打印。帧长自推：ring3 拿不到 `ms_dec.bytes`，按 3 字节读时 4 字节流在 flags 字节撞上滚轮字节，需两份证据才切 4 字节。

- **2026-11-18 修：`ps` 看不到 `/mod` 的驱动进程（`.km` 后缀丢失）**：`Makefile` 进 `disk.img` 前置；筛子改大小写不敏感；后缀挪到链期 `MOD_ELFS`，安装 `basename` 原样搬运（再补一次就是 `*.km.km`）。

- **2026-11-18 第二次修：`ps` 的 `NAME` 截断 + 启动期刷屏**：`TASK_NAME_LEN` 与 `ps_entry.name` 扩到 24；删成功路径打印，保留失败路径；唯一保留 `A tiny unix-like kernel in ASM + C!` boot 段第 20 条 marker（smoke 红线不可改）。

- **2026-11-19 S1c 解码器下沉到 ring3（键鼠）**：IRQ1/IRQ12 改为二选一——`dipc_push_if_listening()`，通道有 opener 则字节进环、内核不解码；无 opener 本地兜底。回传走 `dipc_create(name, sink)`。判据零改动。

- **2026-11-19 改名：键鼠文件全线加 `ps2-` 前缀**：模块 + 内核驱动 + 共享头，`Makefile` 自动发现，零规则改动。

- **2026-11-22 S2 ext2 换根（完整读/写文件系统）**：`disk.img` 由 FAT32 换成 ext2；`find_volume()` ext2 先于 FAT；新驱动 `kernel/fs/ext2/`（`ext2.c`/`block.c`/`inode.c`/`ext2.h`）；块层直走 `blk_io_*`（不经过 `blk_cache_*`）；`e2fsck -n` 是硬约束。FAT32 不拆，ktest 在 `kfatseed` 种子卷上跑。

- **2026-11-23 phase 5 间歇挂死收敛**：ext2 块层从 `blk_cache_*` 剥离为 `blk_io_*` 直写，超级块读取同步改直读，`ext2_finish()` 去掉 `blk_cache_flush`。

- **2026-11-23 O_TRUNC 不走 `ext2_finish()` 的真因**：`ext2_write()` 的 `n==0`（`O_TRUNC`）分支绕过了 `ext2_finish()`；修法：`O_TRUNC` 分支也走 `ext2_finish()`（与 `create`/`mkdir`/`unlink`/`rmdir`/`rename` 同一扇门）。

- **2026-11-24 phase 4 等待超时真因**：`ext2_read/write_data_block` 按 512 B 逐扇区调 `blk_io_*`，flush 放大；修法：整块单请求，两个函数各发一次 `blk_io_*(lba, sectors_per_block, ...)`。

- **2026-11-25 S3 动态链接与共享库**：`ld.so` + `libulib.so`，15 个 execve 程序全动态，init 保持静态；`sys_mmap` 加 `MAP_FIXED`，`elf.c` 加 `elf_interp_path` 等，`sys_execve` 双 `elf_load` + auxv 5 对。

- **2026-11-26 S3.1 ET_DYN（PIE）+ `AT_BASE`**：全部用户态映像改为 `-pie` 链接的 ET_DYN，init 保持静态 ET_EXEC；`elf.c` 新增 `elf_load_dyn()`/`elf_place()`，`exec_build_stack` 改签名，`AT_BASE = ibias`。

- **2026-11-27 S3.2 系统调用入口切 `syscall`**：用户态不再发 `int 0x80`，改走 `EFER.SCE → LSTAR → entry_SYSCALL_64`，参数约定切到 Linux 六寄存器 `rdi rsi rdx r10 r8 r9`；`int 0x80` 双门保留。

- **2026-11-28 S3.3 系统调用出口切 `sysretq`**：GDT Option A（Linux 同形），`STAR[63:48]=0x1B`，CS `0x1B→0x2B`，`tss_load(0x30)`；出口守卫只查 `f->rip` 规范性；`isr128` 出口保持 `iretq`。

- **2026-11-28 S3.4 `swapgs` 与 TLS（fs segment + `arch_prctl`，深度浅）**：`SWAPGS_IN/OUT` 宏（`cs & 3` 判，帧偏移 144）；`entry_SYSCALL_64` 无条件 `swapgs` + 两出口 `cli; swapgs`；`glue_first` 单次无条件 `swapgs`；`switch_to()` 进栈前存旧/装新 `IA32_KERNEL_GS_BASE` + `IA32_FS_BASE`；`cpu_set_gs_base()` 合成写 `IA32_GS_BASE`=per-CPU 块 + `IA32_KERNEL_GS_BASE=0`；`arch_prctl(56)`：SET_FS 写 `IA32_FS_BASE`，SET_GS 写 `IA32_KERNEL_GS_BASE`（绝不碰 `IA32_GS_BASE`），四操作门限 `USER_MAX_VMA`，未知码 `EINVAL`；`fork` 继承两段，`execve` 两段清 0。

- **2026-11-28 S3.5 gzip 启动解压**：`bzImage` 改为 `setup.bin + decompress.bin + vmlinux.bin.gz`；`kernel/lib/inflate.c`（stored/fixed/dynamic 三种 DEFLATE 块 + 32 KiB 窗口 + CRC32/ISIZE 校验）单独链接到 `0x200000` 并被 stub incbin。`arch/decompress_head.S` 在 `0x100000` 把 inflate blob 搬到 `0x200000`、gzip 搬到 `0x300000`，按 SysV 四参数跳 `inflate_main`（`rcx = kernel_entry_phys`，即 `_start64` 物理入口 `0x10010e`），解压回 `0x100000` 后直接进 `_start64`；`compressed_size`/`kernel_entry_phys`/`inflate_main` 由 Makefile 构建期生成 `.S`。`.bss` 不在裸二进制里，`inflate()` 每次重建 CRC32/fixed 表并清零 `window_pos`。修复要点：串口调试写 `dx` 会覆盖 `compressed_size` 低 16 位（`src_len` 被截短 → inflate 返回负数），参数改为最后加载；跳转目标不能是 `0x100000`（32 位 `_start32`），必须用 `_start64` 物理地址。GRUB `linux` 路径另加 32 位入口 `decompress_entry`（`code32_start=0x100000`）：保存 `ESI→0x6F00`、建临时页表与 GDT 后自切长模式；临时 GDT 放在 `0x63000`（解压输出区外），否则 `_start64` 重载 DS 时读到被内核镜像覆盖的描述符 → #GP(0x10) → 三重故障。`setup.bin` 的哨兵改为构建期回填 `decompress_entry64`。

- **2026-11-28 S4.0 软重启/软关机（shutdown 57）**：`shutdown(57)`：`LNXRM_RB_HALT`（`cli;hlt` 永停）、`LNXRM_RB_REBOOT`（8042 `0xFE` + 0xCF9 `0x02` 软复位）、`LNXRM_RB_POWER_OFF`（向 FADT 披露的 ACPI PM1a_CNT 端口写 `SLP_TYP=5|SLP_EN`，QEMU 优雅退出）；`sys_sync()` 先落盘，成功路径不返回；`GATE_ADMIN`，未知命令 `EINVAL`。`/bin/reboot`（重启）、`/bin/poweroff`（断电）两个用户命令分别对应两种命令；停机（LNXRM_RB_HALT）通过 shutdown(57) 直接调用。ACPI 扩展 `find_fadt()`/`parse_fadt()` 解析 FADT 表的 PM1a_CNT（rev 1 的 `pm1a_cnt_blk_v1` 或 rev 2+ 的 GAS address），`acpi_pm1a_cnt()` 导出端口。

- **2026-11-28 S4.0 真机修正（poweroff/reboot）**：FADT 的 `PM1a_CNT` 偏移原先写成 `0x34`/`0x64`（实际 legacy `0x40`；`X_PM1a_CNT_BLK` GAS 在 `0xAC`、地址 `0xB0`），poweroff 一直在写垃圾端口；现在按表长校验取值，先经 `SMI_CMD`/`ACPI_ENABLE` 置 `SCI_EN`，再从 DSDT `\_S5`（ACPI NameSeg 是 `_S5_`，不是三字节 `_S5`）取 `SLP_TYP`（默认 5），按 `SLP_TYP` → `SLP_EN` 两步写。reboot 原先 `0xFE` 后立刻 `0xCF9=0x06`，硬复位抢跑导致“掉电再上电”；现在 8042 等输入缓冲空 + 延迟，再 `0xCF9=0x02` 软复位、最后 `0x06` 兜底。`/bin/hello` 合并进 `/bin/systest`（`t_hello`），`/bin` 当时 16 个程序（2026-11-29 加 `ldisk` 后为 17 个）。

- **2026-11-29 全分区枚举 + ldisk**：`find_volume()` 拆成两阶段——先把 MBR 里所有非扩展分区 `blk_register` 成设备，再按 MBR 顺序探测并挂载第一个可用卷，因此第一个可挂载分区之后的分区也能被 `diskinfo`/`ldisk` 看到；`BLK_MAX` 8→64；分区名改为十进制后缀（`sdb10` 不再变成 `sdb:`）；新增 `/bin/ldisk`（`diskinfo(22)`，列出全部块设备、大小、扇区数）。实测三分区 MBR 盘：`sdb1` 挂到 `/mnt`，`sdb1`/`sdb2`/`sdb3` 均在 `ldisk` 中可见。

- **2026-11-29 GPT 分区表**：`gpt_parse()` 识别保护 MBR（0xEE）后的 GPT 头与项数组（128 B/项，32 位 LBA 上限），`find_volume()` 在注册任何分区前用 GPT 表替换 MBR 的 0xEE 占位，因此 GPT 盘不再把整盘保护分区当成 `sdX1`。FAT32 拒绝路径补了 exFAT、NTFS、BPB 扇区大小、几何的明确日志。实测 GPT 三分区（ext2/FAT32/未格式化）：`sdb1` 自动挂 `/mnt`，`sdb2` 显式挂 `/mnt2`，`sdb3` 被拒。

- **2026-11-29 显式挂载/弹出（mount 58 / umount 59）**：`vfs_mount_dev()` 按 `diskinfo` 的设备名查找块设备，只探测 ext2/FAT32，其他文件系统直接 `EINVAL`，不会自动挑分区；`umount` 只改命名空间并先 `sync`。两行都 `GATE_ADMIN`；`/` 是启动根，mount 不覆盖、umount 不弹出。新增 `/bin/mount`、`/bin/umount`，`/bin` 17→19。实测：`umount /mnt` → `mount sdb2 /mnt` 成功；`umount /` 与 `mount sdb4 /mnt2`（无文件系统）均被拒，根目录保持可用。

- **2026-11-30 S4.2 UEFI 引导**：不写自定义 `.EFI`，用发行版 GRUB 的 EFI 镜像。boot protocol 升到 2.15、`xloadflags=9`、`pref_address=0x100000`、`init_size=4 MiB`；`patch_bzimage.py` 按 Linux 的怪约定回填 `handover_offset = entry - (0x100000 + 0x200)`。解压 stub 新增 `0x100200` 的 64 位启动协议入口（GRUB 2.14 EFI 在 ExitBootServices 后从这里进，`rsi=boot_params`）与 `0x100400` 的 EFI handover 入口（GRUB ≤2.12，`rdi/rsi/rdx`），两者共用 `efi_common`：写 `0x4D0000` handoff 块（magic `"EFI!"`）、自装 GDT/页表、切 CR3，BIOS 入口清 magic。内核 `boot_params_pa()` 先查 handoff 块再退回 `0x6F00`；`boot_info.efi_systab` 从 handover 的 `%rsi` 或 `boot_params.efi_info`（`"EL64"`）恢复；ACPI RSDP 查找顺序改为 `acpi_rsdp_addr` → EFI ConfigurationTable（ACPI 2.0/1.0 GUID）→ BIOS 区域。OVMF/QEMU 实测：串口 `ED12I` → 内核横幅、RSDP/MADT/FADT 可达、1920x1080 fb、AHCI ext2、2 CPU、shell、poweroff；BIOS `-kernel` 与 BIOS GRUB ISO 均无回归。

- **2026-11-30 键盘 keycode 事件模型 / Num·Scroll LED / deferred restore 测试**：解码器新增 `lnxrm_kbd_decode_ex()`（`lnxrm_kbd_decode()` 保留为只取 ASCII 的薄包装）：base 表 0x01–0x53 与 Linux `KEY_*` 1–83 恒等，E0 表补编辑区/右修饰键/小键盘 Enter·`/`；按下=1、同键无 break 的连续 make=2（连发）、break=0；修饰键与 Caps/Num/Scroll 锁键各自成为 keycode 事件，`flags` 携带 shift/caps/ctrl/alt/gui/num/scroll。新 ABI `INPUT_EV_KEYCODE=5`（`a`=键号、`b`=值）与 `abi/lnxrm_keys.h`；`input_info.keys` 同时统计 KEY 与 KEYCODE，sum 不变。键盘模块回传协议由 2 字节 `[char,mods]` 改为 4 字节 `lnxrm_kbd_report`（keycode/value/mods/ch），`kbd_sink` 按 4 字节解析并分别落 `input_push`/`input_push_key`/`input_push_keycode`。Num/Scroll 锁定状态并入共享 state，`lnxrm_kbd_led_byte()`（scroll=1/num=2/caps=4）供模块 `0xED` 使用；模块在 F4 后无条件同步一次 LED（release 的 `0xF6` 会清 LED）。E1 Pause 前缀吞掉后两字节。ktest 新增：纯函数 0x00→0x04→0x06→0x07、make/break 与 E0 不变式、LED 状态字节；A 按下/连发/释放、E0 方向键、左右 Shift/Ctrl、Shift+1（`!`+KEY_1）、未知键静默、Pause 序列静默；deferred restore 用三个 fake task 驱动 claim/irq/release，验证 `ps2_dirty` 置位、init 门不被穿插、下次 claim 门内补 restore。`make smoke` 287/287；24 条正路径曾在无模块镜像上验证通过（该独立 target 已移除）。

- **2026-11-30 S4.3 PS/2 主要逻辑下沉 Ring3**：新增 `kernel/drivers/ps2-bus.c` 与 syscall 60–65（`ps2_claim/release/cmd/write/read/irq`，全 `GATE_ADMIN`）。ring0 只留 IRQ 字节泵（1 字节 OBF 必须立刻读）与 0x60/0x64 端口代理；`ps2-keyboard.km` 负责 `0xF6/0xF3 0x00/0xF4` 与 caps/num/scroll `0xED` LED（字节由共享 `lnxrm_kbd_led_byte()` 生成），`ps2-mouse.km` 负责 `0xFF` reset、三重 rate 探测、`0xF2` 识别、4 字节帧长与 `0xF4`。claim mask 该角色 IRQ，`ps2_init_role` 保证同一时刻只有一个角色跑命令序列（另一个 `EAGAIN` 重试）；`release`/`sys_exit` 把设备恢复成内核 3 字节 fallback 并 unmask，模块被 kill 不会留下半初始化控制器。P0 加固：`ps2_releasing` 防止 restore 期间同角色被重新 claim，对方初始化时把 restore 延迟到下次 claim（`ps2_dirty`）；所有 0x60 读取统一走锁内 `ps2_take_byte_locked`（IRQ pump/release drain/同步 read），路由同临界区完成；异角色字节按 owner 走 `dipc_push` 而非 fallback，满环计入 `ps2_drop`；鼠标复位按 `0xFA→0xAA→0x00` 状态机结束。顺带修掉 console 唤醒竞态：`input_push` 不再对仍在执行的 `T_SLEEPING` 任务（`cpu_id != -1`）调 `runqueue_add`，避免双 CPU 同一任务双跑导致内核栈损坏。测试契约：普通镜像上 `make smoke` 覆盖 11 条负路径（claim EBUSY、非 owner EACCES、坏参数 EINVAL），287/287 通过；24 条正路径曾在删掉 `/mod/*.km` 的镜像上跑通（claim/幂等/0xEE echo/cmd 0x20/irq off-on/release/exit 自动释放/子进程冲突，24/24；该独立 target 后已移除）。QEMU 实测：2 CPU 下模块存活时 PS/2 输入 `ls` 正常、`mouse.info.pending0=6`/`inited=1`、systest 通过；kill 两个模块后 `[ps2] kbd/mouse released`，键盘与鼠标回退可用；BIOS/BIOS ISO 无回归。

- **2026-11-29 S4 递归 DT_NEEDED + GLOB_DAT**：`ld.so` 拆成 BFS 两阶段加载（先映射并收集整张依赖图，再统一重定位），符号查找只接受 GLOBAL/WEAK、过滤 LOCAL/HIDDEN/INTERNAL，weak 未定义按 0 处理，`DT_STRSZ` 做 dynstr 边界检查，`MAX_OBJS/MAX_NEEDED/PATH_MAX` 超限硬失败。新增 `/lib/libs4.so`（导出 `s4_global`，自身 `DT_NEEDED libulib.so`）与 `/bin/s4test`（只链 `-ls4`）。`readelf` 确认 s4test 只有 `NEEDED libs4.so`、`R_X86_64_GLOB_DAT s4_global`（无 COPY），libs4 有 `NEEDED libulib.so`；QEMU 实测输出 `s4.start`/`libs4.bump`/`s4.pass`，连续两次通过。`/bin` 19→20。

- **2026-12-02 ld.so RELRO + BIND_NOW**：`ld.so` 记录主程序（`AT_PHDR` 的 phdrs）和每个 DT_NEEDED 对象的 `PT_GNU_RELRO`，并校验按页外扩后的区间完整落在一个 `PF_W && !PF_X` 的 PT_LOAD 内（畸形布局直接失败，避免误封 text 或相邻段）；所有对象完成 eager 重定位后，逐个 `mprotect(PROT_READ)` 封死 RELRO。绑定本来就是 eager（`.rela.plt` 在返回 entry 前全部 apply），本次补上 `DT_BIND_NOW`/`DT_FLAGS(DF_BIND_NOW)`/`DT_FLAGS_1(DF_1_NOW)` 解析与 PLT 元数据硬校验（`DT_JMPREL` 与 `DT_PLTRELSZ` 必须同现、`PLTRELSZ` 是 `Elf64_Rela` 整数倍、`DT_PLTREL == DT_RELA`），确保封印前每个 GOT 槽都已写。用户态所有 PIE/共享库/`.km` 链接加 `-Wl,-z,relro,-z,now`，readelf 审计：20 个动态程序、`libs4.so`、`libulib.so`、两个模块均有 `GNU_RELRO` + `BIND_NOW`；静态 `init` 不受影响。新增 `/bin/relro`：子进程写自己 `xputs` 的 GOT 槽（RELRO 内）应被 SIGSEGV 杀死、写 `.data` 应成功，输出 `relro.got=-9`/`relro.data=0`/`relro.PASS`，已并入 smoke shell 步骤；`make smoke` 290/290。

- **2026-12-02 ld.so GNU hash + 符号版本化**：`nsyms` 不再只依赖 SYSV `DT_HASH`——GNU hash 从最大 bucket 沿 `chain[]` 走到 LSB 得到符号数（`DT_HASH.nchain` 存在时取较大值，缺失时用硬上限防畸形表），`[1, symoffset)` 的符号先线性补扫；查找按 bloom → bucket → chain，hash/名字命中后还要过版本匹配，版本不符必须继续走链。版本表通过 `DT_VERSYM/VERDEF(NUM)/VERNEED(NUM)` 读取：引用版本名按符号来源取（本对象已定义查 Verdef，未定义查 Verneed）；无版本引用绑定 base（index<=1）或默认版本（hidden 位为 0），显式版本引用按名字匹配（hidden 定义也可命中）；Verdef/Verneed 遍历有计数/硬上限与 `DT_STRSZ` 边界检查。构建改为程序、`libulib.so`、模块 `--hash-style=gnu`，`libs4.so` 保留 `--hash-style=sysv` 以同时覆盖回退路径；`libs4` 加 `kernel/lib/libs4.map` 与 `.symver`，导出 `s4_ver@VERS_1`（非默认）和 `s4_ver@@VERS_2`（默认）。`s4test` 同时引用两者，输出 `s4.ver.default=2`、`s4.ver.old=1`、`s4.pass`，smoke 新增 3 条检查；`make smoke` 293/293。

- **2026-12-02 ld.so PT_TLS + TLS 重定位**：`ld.so` 读取主程序与每个 DSO 的 `PT_TLS`（校验模板落在一个 `PT_LOAD` 内、`filesz<=memsz`、对齐为 2 的幂且不超过一页），按 x86-64 Variant II 布局静态 TLS：依赖块从低地址依次对齐放置，**主程序块最后、紧贴 TP 下方**（lld 对 PIE 的 local-exec 偏移按 `st_value - ALIGN_UP(memsz, align)` 写死，必须如此），模块 ID 为 1-based 对象下标，每块基址记入 TCB 的 `module_base[]`。loader 分配 `total + struct lnxrm_tcb` 的匿名 RW 页，拷贝各模板的 `filesz`、清零其余，把 `self/nmod` 写入 TCB，并用 `arch_prctl(SET_FS)` 设 TP；`fork` 复制 FS 与地址空间，TLS 天然隔离。新增 `abi/lnxrm_tls.h` 统一 TCB/`tls_index` 布局，`libulib.so` 提供 `__tls_get_addr()`（静态块，无 DTV；本内核无 dlopen/线程）。`lookup` 改为返回“定义对象 + 原始 `st_value`”，新增 `DTPMOD64/DTPOFF64/DTPOFF32/TPOFF64/TPOFF32/GOTTPOFF` 处理；`TLSGD/TLSLD` 若残留则失败，`TLSDESC` 明确提示改用 `-mtls-dialect=gnu`。测试：`libs4.so` 的 `__thread s4_tls=5`/`s4_tls_zero` 产生 DTPMOD64/DTPOFF64 + `JUMP_SLOT __tls_get_addr`，`s4test` 的 `static __thread` 走 local-exec 并覆盖 `.tbss`；输出 `s4.tls.main=9`、`s4.tls.lib=5`、`s4.tls.zero=0`、`s4.tls.child.ok=1`、父进程值不变。`make smoke` 295/295。

- **2026-12-03 ld.so dlopen/dlclose（P3）**：`ld.so` 对外通过 libulib 的 `__lnxrm_dl_api` vtable 暴露 `dlopen/dlsym/dlclose/dlerror`（ld.so 无自重定位，启动完成重定位与 RELRO 封印后按名字找到 libulib 里那份并填入；`dlopen(NULL)` 返回主程序句柄代表全局作用域）。对象模型扩成可复用槽位：句柄是对象内嵌的 `{magic, gen, obj}`，槽位复用即 `gen++`，过期句柄被拒；`refcnt` = 显式句柄 + 所有存活父对象的 `DT_NEEDED` 边，启动图 `permanent`（dlclose 不卸载），`RTLD_NODELETE` 卸载时保留映射。作用域：`lookup` 先扫全局对象（主程序 + `RTLD_GLOBAL`），再按 `group` 指针扫本次 dlopen 的依赖闭包；`RTLD_GLOBAL` 把整棵闭包提升进全局，`RTLD_LOCAL` 的组外对象彼此不可见。dlopen 是一个事务：`fail()` 在事务中改为 `dl_longjmp` 回 `dl_setjmp`，回滚按记录的 `PT_LOAD` 区间 `munmap`、恢复 `g_nobj`/TLS 游标/关闭 fd，进程不退出。**关键坑 1**：自写的 `dl_setjmp` 原先保存“指向返回地址槽的 rsp”，而后续 `call dlopen_body` 复用了同一栈槽，`dl_longjmp` 经 `.resume: ret` 读到被覆盖的地址，失败的 dlopen 会“续接”成 dlopen_body 已返回、把陈旧句柄当成功返回（表现过 `h=1`、`h=旧句柄`）；改为保存调用方返回后的 rsp 并把恢复 PC 按值保存、`dl_longjmp` 直接 `jmp` 过去。**关键坑 2**：lld 对模块内 `static __thread` 生成的 `DTPMOD64` 符号索引是 `STN_UNDEF`，按 psABI 表示“当前模块”，旧的 `resolve` 当空名字查符号报 `undefined symbol` 并在 PLT 重定位前中止（GOT 因此一直未写）；现在 `sym==0` 直接取本对象 `tls_id`。TLS 增加 64 KiB surplus：布局为 `[依赖块][surplus][主程序块][TP][TCB]`，主程序块仍紧贴 TP 以维持 local-exec 偏移，dlopen 模块从 surplus 顶部向下分配、dlclose 不回收；TCB 模块表扩到 40（`MAX_OBJS` 32），`nmod` 用表容量而非对象数，slots 复用后 id 仍在界内。init/fini：`DT_INIT` → `DT_INIT_ARRAY` 正序、依赖先于依赖者（逆 BFS），fini 数组逆序后 `DT_FINI`、依赖者先卸载；构造函数在事务提交后运行，失败不会回滚已交付给程序的句柄。`dlsym` 对 TLS 符号返回 `TP + tp_base + st_value`。新增 `/lib/libdl1.so`（构造/析构、`dl1_value`、`dl1_add`、模块内 `__thread`、依赖 `libs4.so`）与 `/bin/dltest`（LOCAL 可见性、引用计数、卸载与过期句柄、重开 TLS 复位、GLOBAL 提升、失败后恢复、`RTLD_NOLOAD`/`RTLD_NODELETE`、fork 隔离、依赖函数与 PLT）；`make smoke` 302/302。

- **2026-12-04 M1 收口：C7 余项 + C68 smoke 矩阵 + CI**：
  - **C7（FS 锁拆出 I/O）**：`fs_ops` 按「纯读放锁 / 变更持锁」拆两套入口。ext2 的 `lookup/getdent/read/size/freespace/close_node` 与 FAT 的同六个只读 wrapper 不再取 `ext2_fs_lock`/`fat_fs_lock`；六个变更回调（`write`/`create`/`mkdir`/`unlink`/`rmdir`/`rename`）仍全程持锁，读-改-写序列保持原子。FAT 只读路径唯一共享的打开事务改为 `tx_seq` seqlock：`fat_journal_begin/add/commit` 用 `tx_write_begin/end` 包住 `tx_open`/`tx_nrec`/`tx_rec` 的每次修改，`fat_journal_read()` 在序号为奇或拷贝期间变化时返回 false，读者退回 cache/disk 的稳定副本；`fat_warns` 改原子步进（只读路径不再持锁）。`include/fat32.h`、`include/ext2.h`、`include/sys/spinlock.h` 与 `CODEBASE_FS.md`/`CODEBASE_INVARIANTS.md` 的锁契约同步改写。
  - **C7 tick 门**：`blk_cache_tick()` 只置 `sync_armed=1`，新增 `blk_cache_kick()` 在 `idle_loop()`（IF=1）执行 `blk_cache_sync_all_try()`；IRQ 路径不再发起设备 I/O。`include/disk.h` 导出 kick，`sched.c` 的 idle 循环每轮先 kick，panic 仍有自己的 trylock 门。
  - **C68 smoke 矩阵**：`scripts/smoke_test.py` 新增 `Flavour` 与 `--matrix`；`make smoke-matrix` 在默认档之后依次跑 q35+KVM（`/dev/kvm` 可用且宿主有 smep/smap，`-cpu host -enable-kvm`）、128 MiB、2048 MiB、双盘（第二份 `disk.img` 挂 `/mnt`，额外断言挂载行）与 GRUB/ISO（`make imageiso` + `-cdrom`）；每个 flavour 跑完整 boot markers + shell/systest，伪造 ext2 只在默认档；转写 `serial-<flavour>.log`，缺宿主能力（无 KVM/无 grub-mkrescue）记 SKIP 并列出。
  - **CI**：`.github/workflows/ci.yml`（`host-tests` + `build-and-smoke`）：宿主脚本语法与单测、KTEST=0/1 双档零警告构建（`grep -i "warning:"` 失败）、`make smoke`、`make smoke-matrix`，串口转写作为 artifact 上传。宿主单测并入 `scripts/smoke_test.py --host-only`（6 例：`bzimage.py patch` 的 setup_sects/syssize/init_size/handover 与两条拒绝路径、`bzimage.py check` 的两条预算边界），`make host-test` 是它的入口——全仓一个测试脚本。
  - **实测**：`make smoke` **PASS 302/302**；ktest **174 cases / 5591 checks [2 skipped]**（HEAD `3932d1f` 基线，C7 未改 ktest）；`make host-test` **6/6**；`make smoke-matrix` 见下一条。

- **2026-12-04 C68 矩阵实测**：`make smoke-matrix` **PASS 1248/1248**——默认档 302/302；`mem128`（128 MiB，`mem.peak.kib=98468`，过新的 ≥10 MiB 判据）、`mem2048`（2048 MiB，PMM 2 GiB 窗口顶端，`mem.peak.kib=1999012`）、`dual-disk`（`sdb` 挂 `/mnt`，`[vfs] ext2 mounted at /mnt (whole disk, has /bin/init)`，`t_vfs` 动态前缀通过）、`iso`（GRUB `-cdrom`，KTEST=1 镜像，完整 shell+systest）全绿；`kvm` 档在本机 **SKIP**（沙箱拒绝对 QEMU 的 `/dev/kvm`，探测如实记 SKIP，不计失败）。各档 ktest 均 174 cases / 5591–5593 checks [2 skipped]。`make host-test` **6/6**。首轮矩阵的 ISO 档曾在一次 107 s 慢启动后出现 `err=86` 的异常入口 #GP 风暴（rip 落在 `.bss`，之后 `isr_common` 的 `get_current()` 连续 #GP，688 行）；同一 ISO 随后连续 3 次完整 shell+systest 均通过、未复现。异常发生在入口/`swapgs` 路径，不在本次 FS 锁/tick 改动范围内，留作单独条目审计。
- **2026-12-04 C68 矩阵实跑修复**：双盘档暴露 `t_vfs.test_a_disk_without_init_is_placed_below_root` 假设 `/mnt` 空闲——改为按 `vfs_stat_path` 的 mount `dev` 找第一个空闲 data 前缀（未挂载前缀会落回 `/` 的挂载项，`vfs_free_space()` 的返回值不能区分「空闲」和「根卷的剩余空间」；卸载后的断言同改）。128 MiB 档暴露 `mem.peak.kib` 判据按 256 MiB 写死——改为 ≥10 MiB（T-004 仍在跑空 buddy，意图不变）。`phase_iso` 显式继承 `KTEST`（裸 `make imageiso` 会按 KTEST=0 重编 bzImage，ISO 就丢掉 `[ktest]` 标记，boot markers 会集体落空）。KVM 档用一次 `qemu -enable-kvm -S` 实测探测（`/dev/kvm` 的模式位不足以判定：沙箱/权限可以让 QEMU 自己初始化失败），失败记 SKIP。
- **2026-12-04 构建脚本合并**：`check_decompress.py` / `patch_setup_jmp.py` / `patch_bzimage.py` 三个构建期助手并入 `scripts/bzimage.py`（子命令 `check` / `patch-setup` / `patch`）；Makefile 三处调用、`arch/setup.asm` / `arch/kernel.ld` 注释与 `smoke_test.py` 的 6 个宿主单测同步。行为、断言与错误前缀（`bzimage check:`）保持不变；`make clean` 后 `make -j8 all user mod` 走完整 patch 链零警告，`setup.bin` 的 jmp 目标与 `nm decompress.elf` 的 `decompress_entry64` 一致，bzImage 头（`55AA`/`HdrS`/`setup_sects=3`/`syssize`/`init_size=0x400000`/`handover=0x200`）核对通过。
- **2026-12-04 测试入口统一为 `make smoke`**：删除 `make smoke-matrix` / `make host-test` 两个 target 与脚本的 `--matrix` / `--host-only` 开关；`make smoke` 固定顺序跑 host 构建脚本单测（1 条汇总 check）→ 默认档 → 伪造 ext2 → C68 矩阵（q35+KVM、128/2048 MiB、双盘、GRUB/ISO；缺失宿主能力记 SKIP）。CI 同步为单 job：双 KTEST 零警告构建 + `make smoke`。串口驱动补了 prompt 门：每条命令匹配到预期输出后再等 `root@lnxrm$ ` 才发下一条（内核 syscall 全程 IF=0，期间到的字节会被 16550 丢掉；此前矩阵偶发 `kill 1` 变成 `ill 1`、随后几步等到 420 s 超时）。
- **2026-12-04 统一入口实测**：`make smoke` **PASS 1249/1249**（host 单测 1 + 默认档 302 + ISO 构建 1 + 矩阵 945；kvm 档本机 SKIP）。prompt 门之后 `mem128`/`mem2048`/`dual-disk`/`iso` 均在正常时长内完成，未再出现输入丢失或 420 s 等待超时；本机全量约 16 分钟，CI 的 120 min 上限有充足余量。

- **2026-12-05 M2：ld.so 的 RUNPATH/RPATH、符号介入与 INIT/FINI 数组**：
  - **搜索路径**：`parse_dynamic` 解析 `DT_RPATH`/`DT_RUNPATH`（按 `DT_STRSZ` 校验偏移并复制），`resolve_child()` 按 ELF 语义解析 `DT_NEEDED`：绝对路径原样 → 有 RUNPATH 时只搜 RUNPATH（RPATH 被忽略）→ 否则自身 RPATH + 祖先 RPATH 继承链 → `/lib/`。RUNPATH 不传给子对象，RPATH 沿 BFS 边继承（首个加载边决定）；`dlopen(裸名)` 用主程序 RUNPATH/RPATH 再 `/lib/`。候选路径先 `kopen` 探测存在，避免把"没找到"变成致命错误。`$ORIGIN` 未实现（没有可靠的可执行文件路径来源）。
  - **符号介入/全局作用域**：保持"全局对象按装载顺序（程序槽 0 → BFS）→ 本地 group 闭包"的查找顺序；`resolve()` 对引用对象自身的 `STV_PROTECTED` 定义直接绑定自身，禁止被全局同名符号抢占；`RTLD_GLOBAL` 提升整棵闭包、`RTLD_LOCAL` 只在本组可见（既有语义）。测试用 `libm2base`（先装载的全局定义 `m2_value=10`）与 `libm2alt`（自身 `m2_value=20`）证明 alt 的内部调用被 base 的 10 介入。
  - **INIT/FINI 优先级**：启动对象不再被预标记 `inited=true`；`ldso_main` 在 `publish_dl_api()` 之后、返回程序入口之前调用 `init_group(prog)`（逆 BFS：依赖先、程序最后）。单对象顺序固定为 `DT_INIT → INIT_ARRAY[0..n)`，`FINI_ARRAY[n-1..0] → DT_FINI`；`dlclose` 仍按"根先、子后"析构。`DT_PREINIT_ARRAY` 未实现（只有主程序会用，当前无需求）。
  - **顺带修复**：dlopen 映射的 PT_LOAD 最后一页仍可能是文件映射，`p_filesz` 之后可能有节头/节名；原先只依赖"越过 EOF 读零"，导致 `.bss` 未清零（`m2_alt_seq` 读到字符串）。`map_object()` 现在对 `PF_W && p_memsz > p_filesz` 的段显式清零尾部。
  - **测试**：新增 `/lib/libm2base.so`（DT_RPATH `/lib/m2`、依赖 `libm2deep.so`、启动构造函数计数）、`/lib/libm2alt.so`（介入 + 两个构造/析构）、`/lib/m2/libm2deep.so` 与 `/lib/m2/libm2dir.so`（真身）以及 `/lib` 下的同名 decoy；`/bin/dltest` 新增 `dltest.m2.startup/rpath/runpath/interpose/initorder`；`smoke_test.py` 增加两条判据，其中包含 `m2.alt.c1→c2` 与 `m2.alt.d2→d1` 的顺序检查。`pack_img.py` 的 `--libs` 支持 `src=dest`，把 m2 库放进 `/lib/m2`。
  - **实测**：`make smoke` **PASS 1259/1259**（默认档 + 伪造 ext2 + 矩阵；`kvm` 档本机 SKIP，QEMU 报 `failed to initialize kvm: Permission denied`）。较 2026-12-04 的 1249 条基线新增 10 条：默认档 2 条、`mem128`/`mem2048`/`dual-disk`/`iso` 各 2 条。定向 QEMU 日志中 `dltest.m2.startup/rpath/runpath/interpose/initorder=1`，构造顺序 `m2.alt.c1 → c2`、析构 `m2.alt.d2 → d1`，最后 `dltest.pass`。

- **2026-12-05 M3：ext2 硬链接与软链接**：
  - **ABI**：新调用 `symlink(66)`/`link(67)`/`readlink(68)`/`lstat(69)`，`LNXRM_SYSCALL_LAST` 65→69；新 errno `ELOOP -40`、`EMLINK -31`；新 `LNXRM_S_IFLNK 0120000`；`st_nlink` 从恒 1 改为 inode 的真实计数；dirent `d_type` 新增 `10 = DT_LNK`。四个调用都不需要门（与 create/unlink/stat 同级）。
  - **盘上形态**：硬链接是同一 inode 的多个目录项；`link()` 按 Linux ext2 顺序先 `ext2_dir_add` 再 `++i_links_count`，失败时删除刚加的目录项；`unlink` 保持“计数归零才 truncate + free”。软链接是独立 inode：`S_IFLNK|0777`、目录项 `FT_SYMLINK(7)`；目标 ≤60 字节走 fast（存 `i_block[15]`、`i_blocks==0`），更长走 slow（一个数据块）。读取两种都支持，创建按长度选择；`readlink` 不补 NUL，按调用者缓冲截断但返回完整长度。
  - **路径解析**：新增唯一 walker `ext2_walk(path, follow_last)`，逐组件读 inode 判类型；遇到软链接把目标拼回路径并从卷根重走（相对目标接在链接所在目录后），迭代重启而不是递归。边界：深度 8 → `ELOOP`，路径 512 / 目标 255 → `ENAMETOOLONG`，`file/child` 与 `link-to-file/` → `ENOTDIR`。`lookup` 跟随最后一项，新增 `lookup_nofollow` 供 `lstat/readlink` 使用；`unlink/rmdir/rename/link` 的最后一个名字仍走 `dir_find`，天然不跟随（POSIX）。
  - **VFS**：`fs_ops` 追加 `lookup_nofollow/readlink/symlink/link`（FAT32 留空 ⇒ `ENOSYS`）；`vnode`/`vfs_attr` 增加 `nlink`，新增 `vfs_stat_path_nofollow`；`sys_link` 两端跨 mount 返回 `EXDEV`；`vfs_lookup` 不再把 `ENOTDIR/ELOOP/ENAMETOOLONG` 折叠成 `ENOENT`（此前只有 `EIO` 能穿过），否则循环和“不是目录”无法与“不存在”区分。
  - **用户态**：`ulib.h` 增加 `ksymlink/klink/kreadlink/klstat`；新增 `/bin/ln [-s] target linkname`；`ls` 对 `d_type==10` 打 `@`；`systest` 新增 `t_links()`（硬链接 nlink/同 inode/删除一个仍可读、软链接 lstat/stat/open/readlink、目录链接、悬空、循环、尾部斜杠），所有测试名以 `m3.` 开头并在结束前清理。
  - **测试**：`ktest/t_ext2.c` 新增 `test_ext2_hard_links` 与 `test_ext2_symlinks`，直接断言盘上 `i_links_count`、`i_mode`、fast/slow 的 `i_blocks`/`i_size`、目录项 `FT_SYMLINK`、`ELOOP/ENOTDIR/EACCES/EEXIST`，并在收尾核对 inode/block 计数回到 forge 初值。`smoke_test.py` 的 `SYSTEST_TAGS` 增加 M3 判据（硬/软链接、路径边界），shell 增加 `ln -s`/`ln`/`ls @`/`cat` 链接的步骤。
  - **已知边界**：绝对软链接目标在“所属卷根”解析，不跨 mount（当前 VFS 把整条路径交给 fs 解析）；`open(O_CREAT)` 落在悬空软链接上返回 `EEXIST`，不会创建目标；外部镜像里超过 255 字节的 target 解析时 `ENAMETOOLONG`；FAT32 无链接语义。
  - **实测**：`make smoke` **PASS 1506/1506**（默认档 + 伪造 ext2 + 矩阵；`kvm` 档本机 SKIP，QEMU 报 `failed to initialize kvm: Permission denied`）。较 M2 的 1259 基线新增 247 条：39 条 systest M3 判据 × 5 个档 + 10 条 shell 链接步骤 × 5 个档 + 2 条 `/bin/ln` 产物检查。定向 QEMU 与各档串口日志中 `m3.*` 全部符合预期（`hard.nlink=2`、`sym.loop=-40`、`sym.file.trailing=-20` 等）。全部启动结束后 `e2fsck -n build/disk.img` 仍干净（50/16384 文件，1101/16384 块）。

- **2026-12-06 `/dev` 抽象（Step1–5）**：把字符设备从私有 syscall 搬到 `/dev`，并一次性压紧编号。
  - **devfs**：新增 `struct dev`/`struct dev_ops`（`include/sys/dev.h`）与 `kernel/fs/devfs.c`；`struct vnode` 增加 `dev` 指针；`/dev` 作为内置挂载点；`console` 迁移到 `/dev/console`。
  - **ioctl(47)**：Linux 形状 `ioctl(fd, req, arg)`，内核不解释请求，原样转给设备的 `ioctl`；无请求门的设备与普通 fd 回 `-ENOTTY`。
  - **设备节点**：`/dev/fb0`（`FBIO_INFO/CLEAR/FILL/CHAR/PUTS/FLIP`）、`/dev/kbd0`、`/dev/mouse0`、`/dev/input0`（`read` 取事件/字节，`ioctl` 取 info，`INPUTIO_WAIT` 阻塞读）、`/dev/ps2-kbd`、`/dev/ps2-mouse`（open=claim、close=release、`PS2IO_CMD/IRQ`）、`/dev/dipc-kbd`、`/dev/dipc-mouse`（backing file 复用通道的 read/write/mmap/close）。open 时做能力门：fb 需 `CAP_FB`，其余需 `CAP_SYS_ADMIN`。
  - **编号**：删除 23 个私有号（fb 23-27/32、kbd 34-36、mouse 37-38、input 39-41、dipc 53-55、ps2 60-65），剩余 48 项压紧为 `0..47`，`ioctl=47`；`LNXRM_SYSCALL_LAST` 70→47。`ulib` 删除 `kkbd_*/kmouse_*/kinput_*/kdipc_*/kps2_*` 包装，`systest` 与 `ktest` 改为走 `/dev`（t_abi 硬钉 `SYS_rename=25`、`SYS_ioctl=47`）。
  - **实测**：`make smoke` **PASS 1446/1446 checks**（默认档 + 伪造 ext2 + `mem128`/`mem2048`/`dual-disk`/`iso`；`kvm` 档本机 SKIP）；ktest **177 cases / 5668 checks，0 failed，2 skipped**；`e2fsck -n build/disk.img` 无问题。另修 `userland/Makefile` 的模块依赖文件路径（`usero/mod/*.d` → `usero/pic/mod/*.d`）：此前头文件改动不会触发 `.km` 重编译，镜像里的模块仍带旧号（`ioctl=70`），`PS2IO_IRQ` 失败后模块静默退出、角色无人持有。

- **2026-12-14 多线程/进程模型（M1–M6）**：
  - **资源与执行流分开**：`struct task` 只留 `mm`/`files`/`fs`/`sig` 四个引用计数对象（`kernel/sched/process.c`）；每个对象**只有最后一个 `*_put` 能销毁**，`sys_exit` 只递减，reap 与无主 corpse 回收才真正释放；idle/内核上下文共用静态 `kernel_*` 资源集。`fork` 走全复制，`clone` 按 `CLONE_VM/FILES/FS/SIGHAND` 改取引用；`CLONE_THREAD` 要求 VM+SIGHAND，`CLONE_CHILD_CLEARTID` 由 `sys_exit` 清零。
  - **信号**：处置表进入 `sighand`，进程内线程共享（每线程的屏蔽字与 pending 位仍在 `struct task`）；同步故障用 `send_signal(current, ...)` 精确投递，`kill(pid)` 走 `send_signal_group`（任一未屏蔽线程接手，全组屏蔽挂 `sighand->pending`，由 `do_signal_check` 原子领取），SIGKILL/SIGSTOP 发给全组。
  - **futex**：仅 WAIT/WAKE，键 `(mm, uaddr)`，256 桶自旋锁；等待节点内嵌在 task 里，`sys_exit` 先 `futex_cleanup` 再放槽位。
  - **内核栈**：每线程 32 KiB + 栈底一页不映射的 guard（`KSTACK_VMA` 的物理帧由 `pmm_reserve` 排除）；`#DF` 走 IST1，溢出时报 double fault 而不是 triple fault。
  - **锁**：新增 `mm->lock`（VMA、`brk`、内存账）、`files->lock`（fd 表）与 futex 桶锁；缺页路径在锁内用 `vma_snapshot()` 取快照并加文件引用，分配帧与读文件全部出锁做。
  - **测试**：systest 新增 `clone.*`/`futex.*` 判据；ktest 的 dipc 生命周期用例改为 `pmm_free_bytes() + kheap_cached_bytes()` 对照基线并核对 `kheap_used_bytes()`——`kfree` 不把腾空的堆页还给 buddy，原先"buddy 总量前后相等"的断言在本用例触发 bin 扩容时会误报泄漏一页。
  - **实测**：`make smoke` **PASS 1488/1488 checks**（默认档 + 伪造 ext2 + `mem128`/`mem2048`/`dual-disk`/`iso`；`kvm` 档本机 SKIP，QEMU 报 `failed to initialize kvm: Permission denied`）；ktest **179 cases / 5741 checks，0 failed，2 skipped，1 个刻意警告**。

- **2026-12-15 futex REQUEUE、内存回收与 pthread 压测**：
  - **futex 扩展**：新增 `REQUEUE(3)`/`CMP_REQUEUE(4)`，六参形状 `(uaddr, op, nr_wake, nr_requeue, uaddr2, expected)`（与 Linux 同槽位）；两桶按桶地址升序取锁、同桶只取一次，返回"被唤醒数"（被搬走仍在睡的不计），`CMP_REQUEUE` 在双锁内复读用户字，不符回 `EAGAIN`。`sys_exit` 的 CLEARTID 唤醒走新增的 `futex_wake_word()`：按新键整链摘除、锁外唤醒。
  - **pthread 层**：新增 `userland/lib/pthread.h`（header-only：create/join/mutex/cond）；cond 的 signal 是 `WAKE(1)`，broadcast 是"REQUEUE 到互斥字 + 在互斥字上 WAKE"，等待者回到普通加锁路径而不是被一起抛上运行队列。
  - **ptest**：新增 `/bin/ptest`：互斥计数精确性、signal 恰好唤醒一个、broadcast 唤醒全部、6 波 create/join churn（每线程摸自己栈的两页，逼内核栈与堆页进出）；`smoke_test.py` 增加 ptest 步骤与 4 条判据。
  - **内存回收**：`kheap_trim()` 把整页空闲 chunk 还给 buddy；`pmm_drain_stash()` 排空 per-CPU 帧缓存；新增 `filepage_reclaim()`（只回收 `pmm_refcount == 1` 的文件页）与统一入口 `mm_reclaim()`；缺页取帧失败时先回收再重试，仍失败才 OOM。ktest 新增 `t_reclaim` 三例，`t_oom` 增加注入用例并改为回收感知断言。
  - **竞态修复一（僵尸内核栈）**：`switch_to` 不再在 `swtch` 前清 `prev->cpu_id`，改为切前发布 `this_cpu_data()->switch_prev`，由切入侧 `switch_finish()`（被唤醒任务从 `swtch` 返回后 / 新任务 `glue_first` 的 `swapgs` 前）清 `cpu_id`；reap 与无主 corpse 回收一律 `kstack_free_off_cpu()`（等 `cpu_id == -1`，超时宁可泄漏）。原实现允许回收方在 `swtch` 还没返回时释放当前栈，实测 #DF（rip=`vmm_switch_to`、rsp 落在已回收栈上）。
  - **竞态修复二（futex 假唤醒）**：`futex_wait` 未设 `sleep_until`，`sched_tick` 的 `jiffies >= sleep_until`（默认 0）每个 tick 把全部 futex 等待者假唤醒——WAKE(1) 退化成广播、REQUEUE 与定时器赛跑。现按 pipe/input 同一写法置 `~0ULL`（无期限），只有 WAKE/信号能结束等待。修前默认档 smoke 稳定报 `ptest.cond.signal=0` 与 `futex.requeue` 偶发失败，修后隔离连跑两次与 smoke 均绿。
  - **测试**：systest 新增 `futex.requeue*` 三条与 `clone join sleeps on CLEARTID`；ktest 新增 `futex/test_futex_requeue`（假等待者钉桶，覆盖部分搬移/CMP 拒绝/退出摘链）。
  - **实测**：`smoke_test.py --flavours default` **PASS 363/363 checks**（含伪造 ext2 两例；`kvm` 档本机 SKIP，QEMU 报 `failed to initialize kvm: Permission denied`）；ktest **183 cases / 5791 checks，0 failed，2 skipped**（early 25/415、mm 18/462、late 140/4914）。

- **2026-12-15 目录重组与测试合并**：
  - **目录**：`kernel/` 只留核心文件与 `sched/`；`drivers/`、`fs/`、`ipc/`、`lib/`、`mm/` 提到项目顶层（2026-12-17 移回 `kernel/`，见末条）；原 `kernel/irq/` 的 ACPI/APIC 进 `arch/x86_64/acpi/`、ISR 进 `arch/x86_64/`；启动汇编与三个链接脚本进 `arch/x86_64/boot/`；x86_64 专用头文件集中在 `arch/x86_64/include/`（`boot.h`、`io.h`、`cpu.h`、`acpi.h`、`apic.h`），包含写法不变、由 `-Iarch/x86_64/include` 解析。`include/fs/{ext2,fat32,disk}.h` 与 `kernel/fs/ext2` 单层化同批落地。
  - **合并**：`kernel/percpu.c`（per-CPU 表/GS base）与 `kernel/smp.c`（trampoline/`smp_init`/`ap_main`）合成 `kernel/smp_percpu.c`——同一份"一颗 CPU 从 reset 到调度"的阅读顺序。
  - **测试合并**：`userland/lib/tlib/` 收纳所有测试专用件（`pthread.h`、`s4lib.c`/`libs4.map`、`dl1lib.c`、`m2*.c`）与四个套件实现（`t_ptest.c`/`t_relro.c`/`t_s4.c`/`t_dl.c`，入口 `run_*()` 见 `tlib.h`）；`bin/` 里 `ptest/relro/s4test/dltest` 四个程序删除，统一为 `/bin/systest` 的 `argv[1]` 子命令（`systest ptest|relro|s4test|dltest`，无参数跑原 syscall 全集）。systest 的链接并入原 dltest 的 `-lulib -ls4 -lm2base`、`-z nocopyreloc` 与 `rpath=/lib/m2`；smoke 的四步改为子命令调用。
  - **实测**：KTEST=0/1 构建通过；ktest **183 cases / 5791 checks，0 failed，2 skipped**；默认档 `smoke_test.py --flavours default` **PASS 355/355 checks**（较合并前 363 少 8 条，正是四个被删二进制各自的 "user ELF" 与 "/bin/… on image" 产物检查）；目录重排后的普通内核实测 5.9 s 到 `root@lnxrm$`。

- **2026-12-17 源码注释清理**：
  - **范围**：`kernel/ arch/ include/ ktest/ userland/ scripts/` 下的 `.c/.h/.S/.asm/.ld/.py`；`docs/` 不动。
  - **删除**：日期；里程碑/任务号（S1–S5.x、M1–M6、C1–C72、P0-2、four.x、PP2/PP3、OBS-x）；历史叙事（`was`/`used to`/`previously`/`原先`/`此前`/`收口`/`落地`）；逐行复述代码的注释；超过 6 行且无约束含义的设计哲学段；对已删除实现的引用（`kernel/rust/smp.rs`、`smp.cpp`、`lib.rs`、`ide.c`、`knew.cpp`/`ahci.cpp`、`uart.rs`）。
  - **保留**：锁序/并发不变式、失败路径与回滚原因、ABI 与汇编偏移契约、盘上格式边界、测试输出 tag。代码注释不再引用 C/S/M 编号，编号只留在 GAP 账目里。
  - **顺带修正的过期断言**：`include/mm/vma.h` 的 VMA 链表由 `mm->lock` 保护（原写 “single owner and unlocked”）；`ktest/t_cpu.c` 的 IDT 说明改为 `#DF` 使用 IST1（原写 “无 fault stack”）；`ktest/t_vfs.c` 删掉 Rust/C++ 迁移删除史；`kernel/main.c` 修好残缺的 `kernel_spawn` 注释。
  - **实测**：`make -j8 all build/disk.img` 与 `make -j8 KTEST=1 all` 通过；普通内核 **5.7 s** 到 `root@lnxrm$`，无 panic/#PF；零行为改动。

- **2026-12-17 子目录收回 `kernel/`、`image` 移入 `docs/`**：
  - `drivers/`、`fs/`、`ipc/`、`lib/`、`mm/` 从项目顶层移回 `kernel/`；`Makefile` 的 `KERN_SRC_C` 改为 `find kernel`，`inflate` 规则指向 `kernel/lib/inflate.c`。
  - `image/bitcat.svg` → `docs/image/bitcat.svg`，README 图标路径同步。
  - 源码注释与文档中的 `drivers/…`、`fs/…`、`ipc/…`、`lib/…`、`mm/…` 路径统一加 `kernel/` 前缀；`CODEBASE_OVERVIEW.md` 目录地图与 `BUILD.md` 构建链重画。
  - **实测**：`make clean && make -j8 all build/disk.img`、`make -j8 KTEST=1 all` 通过；普通内核 5.7 s 到 `root@lnxrm$`，无 panic/#PF。
