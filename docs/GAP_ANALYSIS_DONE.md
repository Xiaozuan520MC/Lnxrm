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

- **2026-11-15 PP3 `pipe(47)`**：新增 `pipe.h`/`fs/pipe.c`/`t_pipe.c`；`LNXRM_SYSCALL_LAST` 46→47、`LNXRM_EPIPE=-32`（信号表无 SIGPIPE 号，只回 errno 不发信号）。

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
