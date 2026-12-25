# Linux 功能对照

> 本文只回答一个问题的**功能面**：**Linux 能做的事，LNXRM 现在能不能做、缺什么、补什么。**
> 不讨论系统调用编号、结构体布局、进程入口栈等 ABI 细节——那属于"能不能直接跑现成二进制"，不是本文范围。本文的判据是"同一类程序/同一类场景，在这个内核上能否完成"。
> 接口语义层面的缺口（`wait` 状态、`errno`、`open` 的 mode 等）见姊妹篇 `docs/COMPATIBLE/POSIX.md`；本文只写功能域。
>
> 基线：73 个系统调用、ktest 214 cases / 6080 checks、smoke 分段全绿（default 413/413；各形态数字见 `GAP_ANALYSIS.md`）。

---

## 0. 结论

**LNXRM 的功能面是一个"单机、无网络、单控制台、ext2/FAT32、少量设备、SMP 可用"的最小内核。**

它已经具备 Linux 的骨架：进程/线程、抢占式调度、虚拟内存与按需分页、VFS 与两种磁盘文件系统、字符/块设备、帧缓冲、ACPI 关机、多核启动、`/proc` 与 `/sys` 观测面。这些不是玩具实现——有 COW、有 OOM、有 TLB shootdown、有 per-CPU 运行队列、有用户态驱动模型。

它缺的是 Linux 的"外围生态功能"：

| 缺什么 | 直接后果 |
|---|---|
| tty/termios/pty | 交互式程序、终端模拟器、`ssh` 类场景不可用 |
| `SIGPIPE`/`SIGALRM`/作业控制 | 管道、超时、`Ctrl-C/Z`、`&` 的后台管理不完整 |
| `poll/select`/`epoll` | 一切事件循环、服务程序 |
| `AF_UNIX` socket | 本地服务/客户端模型 |
| 网络栈与网卡驱动 | 所有网络程序 |
| `tmpfs`、inotify、FUSE | 临时文件、文件监控、用户态文件系统 |
| 内核模块/eBPF | 第三方驱动、动态追踪 |
| namespace/cgroup/seccomp | 容器、资源隔离、沙箱 |
| 完整 sysfs 设备模型/热插拔 | udev、设备枚举、USB |
| 电源管理（suspend/cpufreq/thermal） | 笔记本/功耗场景 |

**判断**：作为"自研 OS 的单机演示 + 教学内核"，功能已经够用；作为"能替代 Linux 跑日常程序"的系统，还差 tty、事件通知、socket、网络四道大门，以及设备生态。

---

## 1. 功能域总览

状态定义：**完整**＝同类功能不缺关键项；**基本**＝主线可用但边界缺口明显；**部分**＝只覆盖一类用法；**缺失**＝没有。

| # | 功能域 | 状态 | 一句话 |
|---|---|---|---|
| 1 | 进程与线程 | 基本 | fork/clone/exec/exit/wait + 线程组；无进程组/会话/调试 |
| 2 | 调度 | 基本 | per-CPU FIFO + RR 时间片；无优先级/亲和/迁移 |
| 3 | 信号 | 部分 | 13 个信号；缺 `SIGPIPE/SIGALRM`、`siginfo`、作业控制信号 |
| 4 | 内存管理 | 基本 | 按需分页/COW/按 inode 键控的页缓存/双 LRU + 水位/直接回收 + kswapd + flusher/OOM/配额；无 swap/大页/NUMA |
| 5 | 文件系统 | 部分 | ext2 + FAT32 + 三个内存 fs；无 tmpfs/日志/扩展属性/网络 fs |
| 6 | 设备与驱动 | 部分 | UART/PS2/AHCI/PCI/帧缓冲/ACPI；无 USB/网络/virtio/热插拔 |
| 7 | 终端与输入 | 缺失 | 只有行缓冲控制台，无 tty 层 |
| 8 | IPC 与同步 | 部分 | pipe/futex/命名 shm/dipc；无 socket/FIFO/事件通知 |
| 9 | 网络 | 缺失 | 无协议栈、无网卡、无 netlink |
| 10 | 时间与定时器 | 部分 | tick + RTC + `nanosleep`；无 POSIX 时钟/定时器 |
| 11 | 权限与安全 | 基本 | 三元组/DAC/sticky/3 个 capability/硬件加固；无 LSM/seccomp/审计 |
| 12 | 可观测性 | 部分 | 串口日志/回栈/`/proc`+`/sys` 子集；无 ftrace/perf/kallsyms |
| 13 | 启动/SMP/电源 | 基本 | 多核启动/IPI/S5 关机；无 suspend/cpufreq/CPU 热插拔 |
| 14 | 扩展机制 | 不同路线 | 无内核模块；`.km` 是 ring3 驱动 |
| 15 | 容量与规模 | 固定小 | 64 任务/16 fd/8 挂载/8 CPU |

---

## 2. 逐域分析

### 2.1 进程与线程

**Linux 提供**：`fork/vfork/clone` 三种创建路径、线程组（`clone(CLONE_THREAD)`）、进程组/会话、作业控制（前台组、`SIGTTIN/TTOU/TSTP`）、`ptrace`、coredump、`/proc/<pid>` 全量视图、pid 复用、`pidfd`、 namespace 隔离。

**LNXRM 提供**（`kernel/sched/{fork,exec,exit,task_table}.c`）：

- `fork`（COW 地址空间）、`clone`（9 个 flag：`VM/FS/FILES/SIGHAND/THREAD/SETTLS/PARENT_SETTID/CHILD_SETTID/CHILD_CLEARTID`）、`execve`（ELF，支持 PIE/PT_INTERP）、`exit`（最后一个线程退出时回收组资源）、`wait4`（阻塞 + `WNOHANG`）。
- 线程组：`pid/tgid` 分离；线程不作为子进程等待；`SIGKILL` 杀整个组；最后一个线程退出才释放地址空间。
- 孤儿进程回收：父进程退出时孤儿 reparent 到 init（`task_table.c` 的 slot 释放路径保证这一点）。
- pid 由单调计数器分配，**永不复用**（`exit.c` 注释）。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| 进程组/会话 | `sh -i` 的 `&`、`fg/bg`、`Ctrl-Z`；`kill -PGID` | task 增 `pgid/sid` + `setpgid/setsid/getpgid/getsid` + `kill(0/-pgid)` | **P1** |
| `#!` 脚本 | 任何脚本不能直接执行 | exec 识别 `#!` 并转交解释器 | **P0** |
| `ptrace` | 调试器、`strace`、崩溃分析 | 需要停止/单步/寄存器与内存访问接口 | P2 |
| coredump | 崩溃现场 | 需要信号默认动作里写 ELF core | P2 |
| pid 复用 | 长期运行后 pid 空间只增不减（u32 内无实际风险） | 位图分配 + 回收 | P2 |
| 进程 resource 统计/父子关系查询 | 监控工具 | `/proc` 补全 + `getrusage` | P1 |
| namespace（pid/mount/user/net） | 容器 | 独立大项（见 2.11/2.15） | P2 |

**判断**：进程/线程的主线（创建、执行、退出、回收、线程组）是完整的；缺的是"围绕进程的管理面"。

### 2.2 调度

**Linux 提供**：CFS/EEVDF 公平调度、实时调度（`SCHED_FIFO/RR/DEADLINE`）、`nice`、CPU 亲和、cgroup 权重、跨 CPU 负载均衡与迁移、可抢占内核（`PREEMPT`）、`NO_HZ`。

**LNXRM 提供**（`kernel/sched/sched.c` 注释与实现）：

- "Round-robin preemptive scheduler with per-CPU FIFO run queues"。
- 时间片 `quantum = 6` ticks；时钟中断递减，归零换下一个就绪任务。
- 抢占发生在**返回 ring 3**、**可抢占的 ring 0 帧**（`sched_maybe_preempt`）与 idle 的 `sti;hlt` 循环；`preempt_count != 0`（持 irqsave 自旋锁或 `preempt_disable()`）时只记一次延迟，等下次 tick。
- `syscall` 入口在帧完整后 `sti`，**内核态可抢占**；中断处理程序本身仍 IF=0（不嵌套）。慢 I/O 由每设备 `io_lock` 占住 `preempt_count`，该核照常收时钟但不切换，I/O 完成由中断/唤醒接续。
- 每 CPU 一条运行队列，**没有迁移/负载均衡**（`sched.c` 无 steal/migrate 逻辑）。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| 跨 CPU 负载均衡 | 一个 CPU 排队、另一个空闲；`make -j8` 类负载不均 | 周期性 balance + 唤醒时选核（idle steal） | P1 |
| `nice`/优先级 | 后台任务不能降权；编译时前台卡顿 | 多级队列或权重（CFS 式子集） | P1 |
| 实时策略 | 延迟敏感任务无保证 | `SCHED_FIFO/RR` + 优先级队列 | P2 |
| CPU 亲和 | 绑核/隔离核 | `sched_setaffinity` | P2 |
| `NO_HZ` | 空闲功耗 | 停止周期 tick | P2 |

**判断**：单核/轻负载够用；多核重负载下会因为"无迁移"出现明显不均，这是最值得先补的调度功能。

### 2.3 信号

**Linux 提供**：64 个信号（含实时信号）、`siginfo_t`（`si_code/si_addr/...`）、`SA_RESTART/SA_SIGINFO/SA_NODEFER/SA_RESETHAND`、`sigpending/sigsuspend/sigwait/sigtimedwait/sigqueue`、`signalfd`、作业控制信号、`SIGPIPE/SIGALRM`、`pidfd_send_signal`。

**LNXRM 提供**（`kernel/sched/signal.c`）：

- 13 个信号：`INT QUIT ILL ABRT BUS FPE KILL USR1 SEGV TERM CHLD CONT STOP`。
- `sigaction`（handler/mask；`sa_flags` 必须为 0）、`sigprocmask`、`sigreturn`、`kill`（pid>0、-1 广播需 `CAP_KILL`、`sig==0` 探测）。
- 子进程退出时向父进程投递 `SIGCHLD`（`exit.c`）。
- 可中断睡眠：`nanosleep`/pipe 阻塞/控制台读返回 `EINTR`；`SIGSTOP/SIGCONT/SIGKILL` 在返回用户态前处理。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| `SIGPIPE` | 写无读端 pipe 只返回 `EPIPE`；按 Linux 语义写会死 | 补信号编号 + 写路径投递 | **P0** |
| `SIGALRM`/`alarm`/`setitimer` | 超时逻辑只能靠 `nanosleep` | 定时器 + 信号 | P1 |
| `SIGUSR2` | 用户自定义通知少一个 | 补编号 | P1 |
| `SIGTSTP/TTIN/TTOU` | 作业控制 | 与 2.1 的会话一起做 | P1 |
| `siginfo` + `SA_*` | 无法知道"谁发的/什么地址"；无法 `SA_RESTART` | 扩展 handler 参数与投递路径 | P1 |
| `sigpending/sigsuspend/sigwait` | 信号驱动程序的常见写法 | 查询 pending + 原子挂起 | P1 |
| 实时信号/排队 | 高频事件合并 | RT 信号队列 | P2 |
| `signalfd` | 事件循环统一处理信号 | 依赖事件通知（2.8） | P2 |

**判断**：信号"能用"但"不全"；`SIGPIPE` 和作业控制信号是分水岭。

### 2.4 内存管理

**Linux 提供**：虚拟内存、按需分页、COW、swap、page cache 与周期性回写、多级回收、OOM、大页、NUMA、`mlock`、KSM、内存 cgroup、`mremap`。

**LNXRM 提供**（`kernel/mm/`）：

- buddy 物理页分配（`pmm.c`）、内核堆（`kheap.c`）、页表与地址空间（`vmm.c`）、VMA（`vma.c`）。
- 按需分页（`pagefault.c`）、COW（注释明确"copy FIRST, swap PTE SECOND"）。
- **统一文件页缓存**（`pagecache.c`）：按 `(dev, ino)` 键控，`MAP_SHARED` 与 `MAP_PRIVATE` 共用一帧（私有映射只读 + 首次写 COW），`struct page` 的 `mapping/index` 做反向映射；同一 inode 的多次打开共享对象，引用按绑定的 vnode 计。
- **页面回收 v1**（`reclaim.c`）：文件/匿名双 LRU、`refcount == 1 + mapcount` 判据、三级水位（min = managed/64、low = 1.25×min、high = 1.5×low）、直接回收 + 单实例 kswapd（50 ms）+ flusher（1 s）；匿名页只记账不回收，无 swap。
- `/proc/meminfo` 的 `MemAvailable = free + 可丢弃干净文件页`，并给出 `WatermarkMin/Low/High`、`FilePages`、`AnonPages`。
- OOM killer（`oom.c`）：无帧可给时选进程杀掉；内核线程（`mm == kernel_mm`）与 kxld 除外。
- 每凭据内存配额（`cred_mem_quota`，`mmap_syscall.c` 检查），普通用户不能无限吃内存。
- 用户拷贝边界（`uaccess.c`）、跨 CPU TLB shootdown（`tlb.c`）、反向映射（`rmap.c`，anon_vma + `address_space.i_mmap`）。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| swap | 内存压力下只能 OOM 杀进程 | 需要块设备 swap 层 + 页换出 | P2（设计取舍） |
| 匿名页回收 | LRU 只记账，回收只挑干净文件页 | 需要 swap 或压缩 | P2（随 swap） |
| 周期性回写 | 脏文件页只在 munmap/exit/execve/`sync` 落盘；flusher 只回收干净页 | 页缓存持可写句柄 + 脏页链表 + 后台 I/O | P1 |
| `mlock`/`mlockall` | 实时/加密程序无法锁定内存 | 无 swap 时可返回成功并记账 | P2 |
| `mremap`/`madvise` | `realloc` 大块、内存归还 | 可选 | P2 |
| 大页/NUMA/KSM | 性能与密度 | 单机小内存场景不需要 | P3 |
| 内存 cgroup | 多租户限额 | 与 2.11 一起 | P2 |

**判断**：内存管理是完成度最高的部分之一；缺 swap 是明确的设计取舍，不是遗漏。

### 2.5 文件系统

**Linux 提供**：VFS + ext4/xfs/btrfs/tmpfs/proc/sys/devtmpfs/overlayfs/NFS/FUSE；日志、扩展属性、ACL、配额、`inotify/fanotify`、`fsync`、稀疏文件、文件锁。

**LNXRM 提供**：

- VFS（`kernel/fs/vfs/`）：路径解析（唯一 walker）、挂载表（8 个上限）、权限/DAC/sticky、fd 表、`*_ctx` per-open 模型。
- ext2：读写、目录、inode、块层、符号链接/硬链接/rename（`kernel/fs/ext2/`）。
- FAT32：读写、目录、簇链（`kernel/fs/fat32/`），无日志。
- 内存文件系统：`devfs`、`procfs`、`sysfs`。
- 特殊文件：pipe、命名 shm、块缓存（`blk_cache.c`）、MBR/GPT 分区解析（`mount.c`）。
- 全局 `sync`；无 per-file `fsync`。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| `tmpfs`/`ramfs` | `/tmp`、`/run`、`/dev/shm` 没有内存文件系统；只能放磁盘 | 新增基于 VMA/page cache 的内存 fs | **P1** |
| 日志文件系统 | ext2 崩溃后一致性无保证 | 可先做 ext2 的 `fsck` 保证，或引入 ext4 子集 | P2 |
| 扩展属性/ACL | 权限模型只有 9 位 | xattr 表 + VFS 接口 | P2 |
| 文件监控（inotify） | 编辑器/构建工具无法感知变更 | 事件通知框架 | P2 |
| 文件锁（`flock/fcntl`） | 多进程协作 | OFD 锁表 | P2 |
| `fsync/fdatasync` | 数据安全无法保证（只有全局 sync） | `file_ops` 增 flush + ext2/FAT 落盘 | P1 |
| `truncate/ftruncate` | 日志、shm 调整大小 | inode 截断 | P1 |
| `statvfs` 语义 | `df` 类工具 | 已有 freespace，补字段 | P1 |
| 挂载选项（ro/remount/noexec/noatime） | 只读挂载、容器根 | 挂载参数解析 + VFS 检查 | P1 |
| overlay/FUSE/网络 fs | 容器镜像、用户态 fs | 独立大项 | P3 |

**判断**：ext2 + FAT32 足以支撑单机；缺 `tmpfs`、`fsync`、只读挂载是"日常可用"的硬缺口。

### 2.6 设备与驱动

**Linux 提供**：PCI/USB/virtio/NVMe/网络/声音/GPU/输入子系统、设备模型（bus/driver/class）、热插拔、电源管理、DMA API、设备树/ACPI。

**LNXRM 提供**（`kernel/drivers/`）：

- 串口 16550（`uart.c`）、PS/2 总线 + 键盘 + 鼠标（`ps2-*.c`）、输入事件（`input_event.c`）。
- AHCI（`ahci/`）：命令、DMA、完成中断、IOAPIC 路由。
- 帧缓冲（`framebuffer/`）：模式信息、绘制、双缓冲、fb 文本控制台。
- PCI 枚举（`pci.c`）：配置空间读写、总线/桥递归、多功能设备、按类匹配；不做 BAR 资源分配。
- ACPI（`arch/x86_64/acpi/`）：MADT、S5 关机；无 AML 解释器。
- RTC、PIT/LAPIC 定时器。
- 用户态驱动模型：`.km` 进程通过 `/dev/ps2-*`、`/dev/dipc-*` 认领设备（`kernel/ipc/dipc.c`），init 监督重启。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| 网卡驱动 | 无网络（见 2.9） | virtio-net 或 e1000 先做一种 | P2 |
| USB | 键鼠之外的设备 | xHCI + HID | P3 |
| virtio（blk/net/console） | 虚拟机里性能/便利 | virtio-pci 现代设备 | P2 |
| NVMe | 新机器启动盘 | NVMe 队列/中断 | P3 |
| 热插拔 | 插拔设备 | 设备模型 + uevent + 重扫描 | P2 |
| 电源管理 | 待机/调频/温度 | ACPI 续接 + cpufreq/thermal | P3 |
| GPU/DRM | 硬件加速 | 只有帧缓冲，无 DRM | P3 |
| 输入协议（evdev） | Linux 输入程序 | 现为自有 ioctl 协议，需补 evdev 语义 | P2 |

**判断**：能在一台 QEMU/老式 PC 上跑起来；真实硬件的覆盖面很窄，这是"通用 OS"与"演示 OS"的分界。

### 2.7 终端与输入

**Linux 提供**：tty 层（line discipline）、`termios`、控制终端、前台进程组、`/dev/tty`、pty（`/dev/ptmx`、`/dev/pts/N`）、VT 切换、`TIOCGWINSZ`/`SIGWINCH`、evdev 输入。

**LNXRM 提供**：

- `/dev/console`：字符读（**读到换行才返回**）、字符写；单个等待者（`console_waiter`）。
- fb 文本控制台：ANSI 转义、滚动、光标（`fb_console.c`）。
- `/dev/kbd0`、`/dev/mouse0`、`/dev/input0`：自有 ioctl 取事件。
- 无 tty 层、无 `termios`、无 `isatty`、无控制终端、无 pty、无 VT。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| tty 层 + `termios` | 任何需要关回显/改行缓冲/原样读键的程序 | line discipline（ICANON/ECHO/ISIG/IEXTEN） | **P1** |
| 控制终端 + 前台组 | `Ctrl-C` 只杀前台组、`Ctrl-Z` 挂起 | 与 2.1 会话、2.3 信号一起 | P1 |
| `/dev/tty` | 程序找"我的终端" | tty 层附带 | P1 |
| pty | 终端模拟器、`ssh`、`script` | 主/从端 + `TIOCSPTLCK` 等 | P2 |
| `TIOCGWINSZ`/`SIGWINCH` | 全屏程序 | 从 fb 几何取行列 | P2 |
| VT 切换 | 多控制台 | 可选 | P3 |
| evdev | Linux 输入程序 | 补事件编码与 ioctl | P2 |

**判断**：这是"能不能跑交互式 Linux 程序"的第一道门，当前是**缺失**。

### 2.8 IPC 与同步

**Linux 提供**：pipe/FIFO、SysV IPC（shm/sem/msg）、POSIX mq/sem/shm、`AF_UNIX` socket、futex（完整）、`eventfd/timerfd/signalfd`、`epoll/poll/select`、`inotify`、`memfd`。

**LNXRM 提供**：

- `pipe`：4 KiB 环形缓冲，阻塞读写，读到 EOF/写 `EPIPE`，`EINTR` 可中断。
- `futex`：`WAIT/WAKE/REQUEUE/CMP_REQUEUE`，按 `(mm, uaddr)` 键；**带非 0 timeout 返回 `EINVAL`**。
- 命名共享内存：`shm_open/shm_unlink`（32 B 名），`mmap(MAP_SHARED)` 共享同一批帧，最后一个 close 销毁。
- `dipc`：ring3 驱动与内核代理之间的共享环。
- libc 侧 `pthread`（header-only）：create/join/mutex/cond，全部建在 `clone` + `futex` 上。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| 事件通知（`poll/select/epoll`） | 一切事件循环、服务程序 | 等待队列 + 就绪掩码；pipe/console/设备接入 | **P1** |
| `AF_UNIX` socket | 本地服务/客户端、`ss`、`dbus` 类模型 | socket 抽象 + unix 实现 | **P1** |
| FIFO（`mkfifo`） | 命名管道 | 有名字的 pipe | P1 |
| futex 超时/`WAIT_BITSET` | 带超时的锁/条件变量 | 定时器 + futex 队列 | P1 |
| `eventfd/timerfd/signalfd` | 事件统一 | 依赖事件通知 | P2 |
| POSIX `sem_*`/`mq_*` | 进程间同步/消息 | 可先 libc 用 futex 实现无名信号量 | P2 |
| SysV IPC | 老程序 | `shmget/semget/msgget` | P3 |
| `memfd_create` | 匿名文件 | 可选 | P2 |

**判断**：进程内并发够用（pthread 的四个原语）；进程间与服务模型缺"事件 + socket"两件。

### 2.9 网络

**Linux 提供**：完整 TCP/IP（IPv4/IPv6）、UDP、raw、netfilter、路由、netlink、socket API、网络命名空间、网卡驱动、`/proc/net`、`/sys/class/net`。

**LNXRM 提供**：**无**。没有协议栈、没有网卡驱动、没有 socket 抽象、没有 netlink、没有 `/proc/net`。

**影响**：所有网络程序（浏览器、`curl`、`ssh`、服务端）都不可用；`AF_UNIX` 也不存在，所以连"本地 socket"都不行。

**要做什么**（按依赖顺序）：

1. socket 抽象与 fd 类型（`struct socket` + `file_ops`）。
2. `AF_UNIX`（本地，先做 `socketpair`）。
3. 一种网卡驱动（virtio-net 最容易在 QEMU 验证）。
4. 链路层 + ARP + IPv4 + ICMP + UDP + TCP（最小子集）。
5. netlink（udev/iproute2 需要）。
6. `/proc/net/*`、`/sys/class/net`、net namespace。

**优先级**：P2（工作量是本文最大的一项；没有明确需求前不建议启动）。

### 2.10 时间与定时器

**Linux 提供**：clocksource/clockevent 框架、高精度定时器（hrtimer）、timer wheel、POSIX 时钟（REALTIME/MONOTONIC/CPU 时间）、`timer_create/settime`、`alarm`、NTP/PTP、时间命名空间。

**LNXRM 提供**：

- `jiffies` + `HZ`；PIT/LAPIC 周期 tick 驱动调度。
- RTC 墙钟（`wall_clock`）；`gettimeofday`。
- `nanosleep`（相对时间，`EINTR` 时写回剩余）。
- 无 `CLOCK_MONOTONIC` 对外接口、无 POSIX 定时器、无 `alarm`、无 hrtimer、无 NTP。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| `clock_gettime`（MONOTONIC/CPU） | 所有超时、`pthread_cond_timedwait`、`select` 超时 | 用 `jiffies` 暴露单调时钟；CPU 时钟用任务 ticks | **P0（对程序）** |
| POSIX 定时器/`alarm` | 超时与周期任务 | 定时器轮 + 信号 | P1 |
| 高精度定时器 | 亚 tick 精度 | 可先保持 tick 精度 | P2 |
| NTP | 墙钟校准 | 无网络时不可做 | P3 |

**判断**：tick 精度（毫秒级）对单机够用；缺的是"把时间暴露成 POSIX 接口"。

### 2.11 权限与安全

**Linux 提供**：uid/gid/补充组、完整 capabilities（~40 个）、LSM（SELinux/AppArmor）、seccomp、namespace、cgroup、audit、keyring、IMA、ASLR、KPTI、栈 canary。

**LNXRM 提供**：

- `struct cred`：`uid/ruid/suid`、`gid/rgid/sgid`、最多 8 个补充组、`umask`；`kind`（USER/ROOT/KXLD）由 euid 派生。
- capability 只有 3 个：`CAP_KILL`、`CAP_SYS_ADMIN`、`CAP_FB`。
- DAC：文件 9 位权限 + sticky 目录规则 + 属主/root 的 chmod/chown 规则；`umask`。
- KXLD 层：保护内核与系统文件，`syscall_entry` 里 `BUG_ON` 拒绝 KXLD 任务进入系统调用。
- 硬件加固：SMEP、SMAP、CR0.WP、NX；用户指针校验（`user_ptr_ok`）与 SMAP 窗口；内核栈 canary、init_on_alloc、kheap 尾哨兵、用户态 ASLR（栈/镜像/mmap 基址）、内核镜像 KASLR（物理+虚拟基址耦合随机化）。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| 完整 capability 集 | 细粒度授权（如 `CAP_NET_RAW`） | 按需扩展位 + 检查点 | P2 |
| LSM | 强制访问控制 | 钩子框架 + 一个策略 | P3 |
| seccomp | 沙箱 | 过滤器 + 允许列表 | P2 |
| RLIMIT | 单进程资源上限 | `getrlimit/setrlimit` + 分配路径检查 | P1 |
| 登录会话 | 多用户 | 会话 + `/etc/passwd` 解析（libc） | P2 |
| KPTI | 漏洞利用难度 | KASLR 已落地；KPTI 要先量代价 | P2 |
| audit | 安全审计 | 事件日志 | P3 |
| namespace/cgroup | 隔离与配额 | 独立大项 | P2 |

**判断**：单用户/少量用户的权限模型是自洽的；安全加固是"有硬件位、缺软件随机化"。

### 2.12 可观测性

**Linux 提供**：`/proc`/`/sys` 全量、`dmesg`/`/dev/kmsg`、`kallsyms`、ftrace、perf、tracepoints、kprobes、`sysrq`、coredump、`/proc/<pid>/stack`。

**LNXRM 提供**：

- 串口日志环（`klog`）+ loglevel；panic 时打印回栈（`backtrace.c`）。
- `/proc`：11 个全局文件 + `sys/kernel/{hostname,osrelease}` + `<pid>/{status,stat,cmdline,maps,cwd,fd,task}`。
- `/sys`：`block`、`class/mem`、`devices/system/cpu`、`kernel/osrelease`。
- `ps`、`diskinfo` 两个自有 syscall；`/proc/meminfo` 等给 `ps` 用。

**缺什么**：

| 缺口 | 影响 | 要做什么 | 优先级 |
|---|---|---|---|
| `dmesg`/`/dev/kmsg` | 用户态读内核日志 | 日志环设备化 | P1 |
| `kallsyms` | 回栈符号化、调试 | 符号表导出（内核镜像内建） | P2 |
| ftrace/perf/tracepoints | 性能分析 | 独立大项 | P3 |
| `sysrq` | 卡死时诊断 | 键盘/串口触发 | P2 |
| `/proc` 全量字段 | `top/free/ps` 类工具 | 见 `POSIX.md` 与上轮 procfs 分析 | P1 |
| coredump | 崩溃现场 | 与 2.1 一起 | P2 |

**判断**：开发期够用（串口 + 回栈 + 子集 `/proc`）；生产期不够（无 dmesg 设备、无符号表、无性能工具）。

### 2.13 启动、SMP 与电源

**Linux 提供**：多种 boot protocol、EFI/ACPI、CPU 热插拔、suspend/resume、cpufreq、thermal、watchdog。

**LNXRM 提供**：

- bzImage（BIOS）+ ISO（GRUB）两种启动；E820 内存图；ACPI MADT 解析。
- SMP：AP 启动、per-CPU 数据（GS base）、IPI、自旋锁、远程 TLB shootdown；最多 8 CPU。
- 电源：ACPI S5 关机、芯片组复位、`hlt` 停机。
- 无 suspend/resume、无 cpufreq、无 thermal、无 CPU 热插拔、无 EFI runtime。

**缺什么**：

| 缺口 | 影响 | 优先级 |
|---|---|---|
| suspend/resume | 笔记本合盖/待机 | P3 |
| cpufreq/thermal | 功耗与温度 | P3 |
| CPU 热插拔 | 虚拟化弹性 | P3 |
| EFI 启动 | 新机器 | P2 |
| watchdog | 卡死自恢复 | P2 |

**判断**：作为固定硬件的单机内核够用；移动/虚拟化场景不够。

### 2.14 扩展机制

**Linux**：内核模块（`.ko`）、eBPF、kprobes、FUSE。

**LNXRM**：**没有内核模块**。驱动扩展走 `.km` 用户态进程：ring3 代码通过 `/dev/ps2-*` 认领设备、通过 `dipc` 与内核代理通信，`init` 负责监督与重启（见 `userland/mod/`、`docs/CODEBASE/CODEBASE_DRIVERS.md`）。

**影响与判断**：

- 好处：驱动崩溃不拖垮内核，开发/调试成本低，权限模型清晰。
- 代价：需要内核侧代理（每种设备一个），中断/ DMA 类设备无法完全用户态化；不能加载第三方内核代码。
- 要补的话：先做"内核模块"最小模型（加载/符号解析/init/exit），或继续扩展 `.km` 代理（virtio 类设备可走共享环）。

**优先级**：P2（取决于是否要接更多硬件）。

### 2.15 容量与规模

| 限制 | 值 | 出处 | 影响 |
|---|---|---|---|
| 任务数 | 64 | `NR_TASKS` | 线程多/服务多的场景很快用满 |
| 每进程 fd | 16 | `NR_FDS` | `a|b|c` 就用 6 个；服务程序不够 |
| 挂载点 | 8 | `MAX_MOUNTS` | 容器/多盘场景不够 |
| CPU | 8 | `MAX_CPUS` | 大机器用不满 |
| 命令行参数 | 16 × 64 B | `EXEC_MAX_ARGS/ARG_LEN` | 长参数/多参数程序会失败 |
| 共享内存名 | 32 B | `LNXRM_SHM_NAME_MAX` | 名字受限 |
| 管道容量 | 4 KiB | `PIPE_SZ` | 吞吐受限（不影响语义） |
| 每凭据内存 | 配额 | `cred_mem_quota` | 普通用户有上限（设计如此） |

**判断**：这些常量是"演示内核"的合理取舍，但 `NR_FDS=16` 与 `EXEC_MAX_ARGS=16` 会直接挡住常见程序，建议先改。

---

## 3. "能跑什么"视角

| 程序类别 | 现在 | 卡在哪 |
|---|---|---|
| 命令行脚本（自有 `lsh`） | 能 | 无变量/引号/`&&`/脚本；无 `#!` |
| 管道与重定向 | 能 | `|`、`<`、`>` 已支持；无 `>>`、`2>` |
| coreutils 子集（`ls cat cp mv rm mkdir`） | 能（自有实现） | 依赖自有 libc；`/dev/null` 等缺失影响脚本 |
| 静态 Linux 程序 | 不能 | 需要另一套二进制兼容层，不在本文范围 |
| 交互式终端程序（编辑器、`more`、`top`） | 不能 | 无 tty/termios/`poll` |
| 多进程服务（守护进程、本地 RPC） | 不能 | 无 socket/事件通知 |
| 网络程序 | 不能 | 无网络栈 |
| 图形程序 | 部分 | 只能直接 `ioctl`/`mmap` 帧缓冲，无 DRM/窗口系统 |
| 容器/隔离 | 不能 | 无 namespace/cgroup |
| 调试/追踪 | 不能 | 无 `ptrace`/ftrace/perf |
| 用户态驱动（`.km`） | 能 | 自有模型，需内核代理 |
| 多核并行计算 | 基本 | 无迁移/亲和，负载可能不均 |

---

## 4. 功能路线图

### M1：单机日常可用（"这台机器能当终端用"）

- tty 层 + `termios` + 控制终端（2.7）
- 进程组/会话 + 作业控制信号（2.1/2.3）
- `SIGPIPE`、`SIGALRM`、`alarm`（2.3/2.10）
- `poll/select`（2.8）
- `/dev/null`、`/dev/zero`、`/dev/tty`（2.6/2.7）
- `tmpfs` 挂到 `/tmp`、`/dev/shm`（2.5）
- `fsync/ftruncate/statvfs`（2.5）
- `clock_gettime`（2.10）
- `NR_FDS`/`EXEC_MAX_ARGS` 扩容（2.15）

**验收（功能）**：交互式 `sh` 能跑 `a | b > f`、`Ctrl-C` 只杀前台组、`Ctrl-Z` + `fg` 恢复、`cat /dev/zero | head` 能停、编辑器类程序能关回显读单键。

### M2：多用户与安全

- `RLIMIT` + 资源计量（2.11）
- 登录会话、`/etc/passwd`（libc）
- 完整 capability 集、KPTI（canary、用户态 ASLR、内核镜像 KASLR 已落地）（2.11）
- `dmesg`/`/dev/kmsg`、`kallsyms`（2.12）
- `seccomp`（2.11）

**验收**：普通用户登录、`ulimit` 生效、内核地址随机化、`dmesg` 可读、回栈有符号。

### M3：本地服务与事件

- `AF_UNIX`（`socketpair` → `bind/connect/listen/accept`）（2.8）
- `epoll`/`eventfd`/`timerfd`/`signalfd`（2.8）
- `inotify`、文件锁（2.5）
- futex 超时/`robust`（2.8）

**验收**：一个本地 echo 服务 + 多客户端可跑；构建工具能监听文件变更；带超时的锁可用。

### M4：网络

- 一种网卡驱动（virtio-net）
- ARP/IPv4/ICMP/UDP/TCP 最小集
- netlink、`/proc/net`、`/sys/class/net`
- net namespace

**验收**：`ping`、`curl`（最小 HTTP 客户端）、TCP echo 服务在 QEMU 用户网络下工作。

### M5：设备生态与隔离

- sysfs 完整设备模型（bus/driver/class）、`uevent` + netlink 热插拔
- devtmpfs、`/sys/dev`、`/sys/module`
- USB HID、NVMe、virtio-blk/console
- namespace/cgroup、`ptrace`、内核模块（或 `.km` 代理扩展）

**验收**：udev 能枚举；插拔设备能被发现；容器运行时能启动；`strace` 能跟踪。

---

## 5. 与 `POSIX.md` 的分工

| 内容 | 本文 | `POSIX.md` |
|---|---|---|
| 某个功能是否存在（tty、socket、epoll、swap） | ✅ | 引用 |
| 接口语义（`wait` 状态、`errno`、`access` 用哪个 uid） | 不涉及 | ✅ |
| 信号集合与 `siginfo` | ✅ 功能面 | ✅ 语义面 |
| 容量常量（`NR_FDS` 等） | ✅ | 引用 |
| shell/工具 | ✅ "能跑什么" | ✅ POSIX 工具清单 |
| 设备模型、热插拔、模块 | ✅ | 不涉及 |
| 网络协议栈 | ✅ | 只列 socket 接口 |

原则：**本文回答"有没有这个能力"，`POSIX.md` 回答"这个能力是否符合标准语义"。** 两份文档都不讨论 ABI 编号与结构体布局。
