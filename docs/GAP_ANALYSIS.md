# lnxrm 差距分析：现在缺什么、错什么、先修什么

> 对象：`lnxrm` —— x86-64 freestanding 单体内核（C + NASM），QEMU 为主目标。构建见 BUILD.md，代码结构见 `CODEBASE_*.md`。
>
> 当前基线（2026-12-22）：系统调用 **73 个（0..72）**；ktest **214 cases / 6080 checks [3 skipped]**；smoke 分段跑绿：default **413/413**、mem128 **409/409**、dual-disk **410/410**、iso **411/411**、mem2048 **409/409**（kvm 形态按沙箱/宿主规则 SKIP；`--smp 4` 全量矩阵未在本轮复跑）；普通与 KTEST 构建零警告。已完成条目见 `GAP_ANALYSIS_DONE.md`。

---

## 1. 成熟度一览

评级：0 缺失 · 1 骨架 · 2 部分可用 · 3 可用且语义正确 · 4 稳健 · 5 可投产。

| 维度 | 分 | 现状与主要缺口 |
|---|---|---|
| 引导与启动 | 4 | QEMU/GRUB 双路径、VBE、E820、C68 门控；**全部 E820 区参与分配（C69）**，loader 指针/固定页表/PMM 位图位置均启动校验（C66/C67/C70/C57） |
| 物理内存 | 4 | buddy + 按进程记账 + 64 MiB 配额 + OOM killer + **页面回收 v1**：文件/匿名双 LRU、三级水位、直接回收、kswapd 与 flusher（`kernel/mm/reclaim.c`）；匿名页只记账不回收；无 swap |
| 虚拟内存 | 3 | 三槽 PML4、NX、懒栈、栈保护页、mmap 三件套、COW fork、W^X、TLB shootdown、**rmap（anon_vma + address_space.i_mmap）**；无 swap |
| 进程与信号 | 3 | fork/execve/wait4/brk/kill + 信号三件套；clone/CLONE_* 线程组与组信号；无 CPU 时间限制 |
| 调度 | 3 | 每 CPU 队列、tick、FIFO/RR、futex WAIT/WAKE/REQUEUE、waitq/mutex、**内核态可抢占（`preempt_count` 门控）**；无优先级 |
| SMP | 3 | MADT、xAPIC/x2APIC、per-CPU、TLB shootdown（0xF3 + ack）；跨核唤醒靠 tick（无唤醒 IPI） |
| 系统调用 / ABI | 3 | **73 个（0..72）全实现**；指针一律 `copy_*_user`；缺单调钟 |
| 并发正确性 | 3 | C7/C62 收口、futex 桶锁、`switch_finish()` 栈握手、持锁调度断言、可睡眠 FS mutex；C4/C10 半修 |
| 设备驱动 | 3 | PS/2、AHCI 中断 + DMA、多盘挂载；PCI 扫描增加 host bridge 存在性与桥 `sec>pri` 校验（C56） |
| 文件系统 | 3 | ext2 根（读写/目录/改名/链接/属主 mode，`e2fsck -n` 判据）+ FAT32（journal、属主合成自挂载 cred）+ 块缓存；ext2 无 journal |
| 图形 / 显示 | 3 | 帧缓冲控制台 + 双缓冲 + `CAP_FB`/归属两道门；无图元 |
| 用户态 | 3 | 23 个程序（init 静态 + 22 动态）；ld.so（RELRO/BIND_NOW/GNU hash/TLS/dlopen）；测试/演示：`systest`、`whoami`、`fsstress`（并发 FS 慢路径）、`su`（uid 1000 会话） |
| 安全模型 | 3 | 完整 DAC：uid/gid 三元组、补充组、umask、属主/mode、单一 `cred_perm()`、set-id exec、**set-id 同步整个线程组**；3 能力位；NXE/WP/SMEP/SMAP + W^X；**canary + init_on_alloc + kheap 尾哨兵 + usercopy 内核侧校验 + 用户态 ASLR + 内核镜像 KASLR**；无 RLIMIT/会话隔离 |
| 测试 | 4 | ktest **214/6080 [3 skipped]**；smoke 分段全绿：default **413/413**、mem128 **409/409**、dual-disk **410/410**、iso **411/411**、mem2048 **409/409**（kvm 按宿主规则 SKIP）；控制台投递已加固（UART 读锁 + 回显收据 + 单次重试），CI + 唯一 `make smoke` |
| 可观测性 | 3 | 串口、分阶段启动、`ps` 内存列、loglevel + 崩溃环 + backtrace；**procfs/sysfs 已收口**（seq_file、kobject、`/proc` 全局+pid 树+sysctl、`/sys` 设备树）；无 loadavg 采样 |
| 可移植 / 启动安全 | 2 | q35+TCG/KVM、128/2048 MiB、双盘、ISO 门控；`swapgs`+TLS、`#DF` IST1；canary + 用户态 ASLR + 内核镜像 KASLR 已落地；无 KPTI |

---

## 2. 开放缺陷

| 编号 | 位置 | 后果 | 修法与量级 |
|---|---|---|---|
| C10 | `include/sys/vfs.h` `blkdev`（**半修**） | 每设备 `io_lock` + FIFO 已落地；合并/取消仍缺，同 LBA 连续请求各发一趟 | 合并/取消，约 200 行 |
| C73 | `userland/lib/tlib/t_ptest.c` + `kernel/mm/mmap_syscall.c`（偶发） | 两线程共享 mm 的 `ptest concurrent munmap` 曾一次报 `rounds=240 err=21 kib=0`（无泄漏），同配置复跑 413/413 未复现；三个失败分支（MAP_FIXED 落址、munmap 返回、读回不一致）未分开计数 | 给三个分支各加计数器后复跑定位；若是读回不一致则查 TLB shootdown 与 #PF 竞态，约 1 天 |

C56/C57/C61/C66/C67/C69/C70 已于硬化 v1 收口，条目见 `GAP_ANALYSIS_DONE.md`。

---

## 3. 能力差距

| 主题 | 缺口 | 影响 | 量级 |
|---|---|---|---|
| IPC | unix domain socket | 服务/客户端模型前提 | 约 1 周 |
| IPC | pthread 余项：取消、读写锁、优先级继承、`cond_timedwait` | 当前只有 create/join/mutex/cond | 各 100–300 行 |
| IPC | `alarm` / 定时信号 | 无超时唤醒，只有 `nanosleep` | 0.5 天 |
| 内存 | swap；匿名页回收；`kmalloc`/`brk` 失败归因 | 回收 v1 只回收干净文件页，匿名页仅记账进 LRU；OOM 杀掉的帧要等 exit + reap 回池 | 1 周起 |
| 权限 | CPU 时间限制、RLIMIT | 可无限占 CPU；`NR_FDS 16` 等编译期常量 | 80 / 100 行 |
| 权限 | 登录会话、文件系统沙箱 | 无"天生的普通用户"，冒烟程序都以 root 跑 | 约 1 周 |
| 加固 | 链接期固化 | 内核镜像已 KASLR，但物理窗口受 `PD_HI` 的 64 MiB 平坦映射限制（256 MiB 档 23 槽） | 扩窗口需改页表 |
| 加固 | KPTI | 用户页表仍带完整内核映射 | 先量代价 |
| 可观测 | loadavg 滑动平均采样、debug syscall | `/proc` 与 `/sys` 已收口；loadavg 需要采样器，不能用瞬时 runqueue 冒充 | 0.5 天 |
| syscall | `clock_gettime`、`fcntl`/`poll`/`select`、`mkdirat`/`renameat` | 73 个已收口（含 50..72 权限块）；`openat`/`faccessat` 只认 `AT_FDCWD` | 各半天–3 天 |
| syscall | 固定容量 `NR_TASKS 64`/`NR_FDS 16`/`MAX_MOUNTS 8` | 用满即失败且诊断有限 | 约 1 天 |
| 存储 | 块请求合并/取消、用户可见 umount | 同 C10；内核侧挂载 API 齐但无 syscall | 约 1 天 |

---

## 4. 安全定性

| 场景 | 结论 | 依据 |
|---|---|---|
| 跑自己写的 `userland/` 程序 | 安全 | `sigreturn` 恢复内核帧；ELF 七项校验；指针一律 `copy_*_user`；表外编号 `ENOSYS`；用户态异常只杀进程 |
| 跑不完全信任的程序 | 不安全 | DAC 完整（属主/mode/sticky/umask/SUID、**进程级 cred**），但无 RLIMIT/会话隔离；内核态可抢占（原子区靠 irqsave 自旋锁的 `preempt_count`）+ FS 变更序列走可睡眠 mutex；线程组共享 kernel/mm/files/fs 是设计使然；已 W^X + canary + 内核镜像 KASLR |
| 挂载可信磁盘 | 基本安全 | ext2 无 journal，靠 `ext2_finish` + 每轮 `e2fsck -n`；FAT redo journal + replay + 故障注入；三道同步门；写路径 FLUSH 检查 |
| 挂载不可信磁盘 | 不安全 | FAT/ext2 边界与损坏路径均已收口，但两者都**无 checksum**，目录内容逐块信任读回 |
| 硬件缓解 | 已开但不完整 | NXE/WP/SMEP/SMAP、内核 W^X、`#DF` IST1、canary、内核镜像 KASLR；缺 KPTI |
| 横向定位 | 与 `xv6` 同档 | 同为简单内核；W^X/canary/用户态 ASLR/内核镜像 KASLR 已补，`sigreturn`、ELF 解析、`copy_user` 更严谨 |

---

## 5. 优先级清单

1. 锁与抢占：**内核态抢占与 syscall 开中断已收口（2026-12-21）**；余 C7 已收口 → C10 余项（合并/取消）。
2. 页面回收：**回收 v1（kthread / rmap / LRU + 水位 / 统一 page cache / 直接回收 / kswapd / flusher）已收口（2026-12-22）**；余 swap 与匿名页回收、C73 偶发复跑定位。
3. 验证面：`make smoke` + CI 已收口；本轮按分段（default/mem128/dual-disk/iso/mem2048）全绿，**`--smp 4` 全量矩阵待复跑一轮**。
4. 可观测性：loglevel + 崩溃环 + backtrace、**procfs/sysfs 已收口（2026-12-19）**；余 loadavg 采样与 debug syscall。
5. 内核加固：**canary / init_on_alloc / kheap 尾哨兵 / usercopy 内核侧校验 / 用户态 ASLR 已收口（2026-12-19）；内核镜像 KASLR 已收口（2026-12-20）**；余 KPTI（先量代价）。
6. 文件权限与限额：**文件权限已收口（2026-12-19，含线程组同步与 FAT 属主）**；余 CPU 时间限制/RLIMIT 与登录会话。
7. 驱动：**PCI 扫描校验已收口（C56）**；AHCI 已收口（含 tsc rate 不可信时的 deadline 兜底）。
8. 能力面：pipe/动态链接/线程/futex 已收口；余 unix socket、pthread 取消/读写锁、`alarm`。
9. 暂不做：新子系统、POSIX 全覆盖、网络栈。

---

已关闭条目见 `GAP_ANALYSIS_DONE.md`；编号 C1–C73 只在这两份账目里使用。
