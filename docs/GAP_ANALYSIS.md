# lnxrm 差距分析：现在缺什么、错什么、先修什么

> 对象：`lnxrm` —— x86-64 freestanding 单体内核（C + NASM），QEMU 为主目标。构建见 BUILD.md，代码结构见 `CODEBASE_*.md`。
>
> 当前基线（2026-12-23）：系统调用 **73 个（0..72）**；ktest **214 cases / 6080 checks [3 skipped]**；smoke 分段跑绿：default **413/413**、mem128 **409/409**、dual-disk **410/410**、iso **411/411**、mem2048 **409/409**（kvm 形态按沙箱/宿主规则 SKIP；`--smp 4` 全量矩阵未在本轮复跑）；普通与 KTEST 构建零警告。2026-12-23 的真机修复（E820 堆放置、只读取指页 NX 授权、启动卡死可观测性）见 `GAP_ANALYSIS_DONE.md`。

---

## 1. 成熟度一览

评级：0 缺失 · 1 骨架 · 2 部分可用 · 3 可用且语义正确 · 4 稳健 · 5 可投产。

| 维度 | 分 | 现状与主要缺口 |
|---|---|---|
| 引导与启动 | 4 | QEMU/GRUB 双路径、VBE、E820、C68 门控；**全部 E820 区参与分配（C69）**，loader 指针/固定页表/PMM 位图位置均启动校验（C66/C67/C70/C57） |
| 物理内存 | 4 | buddy + 按进程记账 + 64 MiB 配额 + OOM killer + **页面回收 v1**：文件/匿名双 LRU、三级水位、直接回收、kswapd 与 flusher（`kernel/mm/reclaim.c`）；**swap v1**（`/swap.img`，匿名页换出/换入全链路已实测） |
| 虚拟内存 | 3 | 三槽 PML4、NX、懒栈、栈保护页、mmap 三件套、COW fork、W^X、TLB shootdown、**rmap（anon_vma + address_space.i_mmap）**；**swap PTE entry + 缺页换入（v1，换入回读 ok=1）** |
| 进程与信号 | 3 | fork/execve/wait4/brk/kill + 信号三件套；clone/CLONE_* 线程组与组信号；无 CPU 时间限制 |
| 调度 | 3 | 每 CPU 队列、tick、FIFO/RR、futex WAIT/WAKE/REQUEUE、waitq/mutex、**内核态可抢占（`preempt_count` 门控）**；无优先级 |
| SMP | 3 | MADT、xAPIC/x2APIC、per-CPU、TLB shootdown（0xF3 + ack）；跨核唤醒靠 tick（无唤醒 IPI） |
| 系统调用 / ABI | 3 | **73 个（0..72）全实现**；指针一律 `copy_*_user`；缺单调钟 |
| 并发正确性 | 3 | C7/C62 收口、futex 桶锁、`switch_finish()` 栈握手、持锁调度断言、可睡眠 FS mutex；C4/C10 半修 |
| 设备驱动 | 3 | PS/2、AHCI 中断 + DMA、多盘挂载；PCI 扫描增加 host bridge 存在性与桥 `sec>pri` 校验（C56） |
| 文件系统 | 3 | ext2 根（读写/目录/改名/链接/属主 mode，`e2fsck -n` 判据）+ FAT32（journal、属主合成自挂载 cred）+ 块缓存；ext2 无 journal |
| 图形 / 显示 | 3 | 帧缓冲控制台 + 双缓冲 + `CAP_FB`/归属两道门；无图元 |
| 用户态 | 3 | 26 个程序（init 静态 + 25 动态）；ld.so（RELRO/BIND_NOW/GNU hash/TLS/dlopen）；测试/演示：`systest`、`fsstress`（并发 FS 慢路径）、`smpbench`/`smpchild`、`aslrtest`、`whoami`、`su`（uid 1000 会话） |
| 安全模型 | 3 | 完整 DAC：uid/gid 三元组、补充组、umask、属主/mode、单一 `cred_perm()`、set-id exec、**set-id 同步整个线程组**；3 能力位；NXE/WP/SMEP/SMAP + W^X；**canary + init_on_alloc + kheap 尾哨兵 + usercopy 内核侧校验 + 用户态 ASLR + 内核镜像 KASLR**；无 RLIMIT/会话隔离 |
| 测试 | 4 | ktest **214/6080 [3 skipped]**；smoke 2026-12-22 分段全绿：default **413/413**、mem128 **409/409**、dual-disk **410/410**、iso **411/411**、mem2048 **409/409**（kvm 按宿主规则 SKIP），12-23 四形态复跑绿；`--smp 4` 全量矩阵待复跑；控制台投递已加固（UART 读锁 + 回显收据 + 单次重试），CI + 唯一 `make smoke` |
| 可观测性 | 3 | 串口、分阶段启动、`ps` 内存列、loglevel + 崩溃环 + backtrace；**procfs/sysfs 已收口**（seq_file、kobject、`/proc` 全局+pid 树+sysctl、`/sys` 设备树）；无 loadavg 采样 |
| 可移植 / 启动安全 | 2 | q35+TCG/KVM、128/2048 MiB、双盘、ISO 门控；`swapgs`+TLS、`#DF` IST1；canary + 用户态 ASLR + 内核镜像 KASLR 已落地；无 KPTI |

---

## 2. 开放缺陷

| 编号 | 位置 | 后果 | 修法与量级 |
|---|---|---|---|
| C10 | `include/sys/vfs.h` `blkdev`（**半修**） | 每设备 `io_lock` + FIFO 已落地；合并/取消仍缺，同 LBA 连续请求各发一趟 | 合并/取消，约 200 行 |
| C73 | `userland/lib/tlib/t_ptest.c` + `kernel/mm/mmap_syscall.c`（偶发） | 两线程共享 mm 的 `ptest concurrent munmap` 曾一次报 `rounds=240 err=21 kib=0`（无泄漏）；已把失败拆成四类计数（mmap 落址 / MAP_FIXED 复核 / 读回不一致 / munmap 返回）并输出首错轮次；2026-12-23 KVM 4 核连续 13 轮（3120 次并发 munmap）err=0，当前树已无法复现 | 多轮复跑已无果，暂降级为观测项：仪器保留，等 `make smoke` 全量或真机再撞上时按分类计数定位。尾注里的「`sys_munmap` 拆解与 `vmm_reclaim_empty_tables` 未持锁」已过时（munmap 现整段持 `pt_lock`，reclaim 由其唯一调用点持锁调用）；页表拆解/访问锁缺失同类洞已全部并入 C76 修复 |
| C74 | `kernel/mm/swapfile.c`、`kernel/mm/reclaim.c`、`kernel/mm/vmm.c`（destroy） | **换出与换入都已实测**：`swaptest 0 46` 在 `-m 96` 下换出 2304+ 页（`[swap] out`），slot `used` 随后回落到 13，46 MiB 逐页回读 `swaptest.ok=1`；smoke 单列 `--flavours swap` 档 **117/117 PASS**（显式 swapon→46 MiB 往返→swapoff→SwapTotal 归零）。C74-1：anon 在测试结束后回落（1 页）；此前的“22 MiB 就 OOM”是 `swaptest` 参数解析把 `0` 当缺省、实际分配了 66 MiB，已修。C74-2（12-25 取证收口）：旧的“锁序根因”假设不成立——`swap_out_page` 存好 swap entry 后**先释放 `mm->pt_lock` 再等 ack**，等待期间零持锁，“持锁等 ack ⇄ peer IF=0 自旋”的死结不存在。有界放弃（恢复 PTE→补 flush→释放 slot→`PG_deferred` 退避）保留为防御。取证三轮（`-m 96 -smp 2` TCG，diag 全开）：`swaptest 60 20`（OOM 杀 8977 页、换出 2944、峰值 1990/2048）、`swaptest 30 20`（ok=1、换出 3072、满 2048/2048）、`swaptest 0 90`（OOM 杀 13610 页=最重 teardown）——**0 次 no-ack、0 次 deferred、0 次 [stall]**，超时路径从未触发。diag 已加 `[tlb] no ack` 的 `w=` 域（peer wait_lock）与逐次 deferred 行（mm/pt/held），命中即可解出持有者身份。**4 核复测（12-25，修复后二进制）**：ktest 全量 smp4 **218 cases/6138 checks/0 failed**；smp4 全量 smoke 矩阵全绿（含 swap 档 110/110 真实换出/换入）；smp4 三场景取证（60+20 OOM 杀 8666 页、30+20 满盘 ok=1、0+90 OOM 杀 13452 页）与 smp2 三场景（OOM 杀 8871、ok=1、杀 13609 页）——**全部 0 次 no-ack、0 次 deferred、0 次 [stall]**，心跳全程健康。唯一一次 [stall]（smoke swap 档，`c1 st=1 d=0 w=0 me=5/3`）w=0/d=0 即不持锁不自旋、任务在睡眠，为 4 核 host TCG 的 vCPU 定时器饥饿环境现象（见环境备注），非锁问题。环境备注：4 核 host 上 TCG `-smp 4` 偶发 guest 定时器/调度饥饿（boot 79.5s 正常 vs 偶发 10-20x 爬行），A/B+二分归因环境而非内核改动（HEAD smp4 45.5s；关 reclaim 线程 110.6s、flusher 单开 99s、kswapd 单开 110s、双线程复测 79.5s），与 C74-2 语义无关。临界段事实：`sys_munmap` 拆解与 `mm_put` 销毁仍全程持 `pt_lock`（IF=0），是全核最长临界段（实测远低于 ~1.8s `[stall]` 窗口，见 `CODEBASE_SMP.md` §8.7）；destroy 无锁走表与 PENDING 槽位竞态已修入 **C76**。kswapd 预回收门槛已从 4×high 提到 8×high，避免临界 OOM | 余项：`PG_deferred` 降级策略（当前 0 命中，留观测） |
| C75 | `kernel/sched/exit.c`、`kernel/mm/vmm.c`、`kernel/mm/pmm.c` | 12-25 三轮取证未复现（`-m 96 -smp 2` TCG）：`60+20`（OOM 杀 8977 页）、`0+90`（OOM 杀 13610 页=最重 teardown）、`30+20`（满盘 ok=1）全程 **0 次 `[stall]`**，OOM 均如期触发（free≈380 KiB 时杀最大任务），5 s 心跳双核 tick 正常。旧证据（`c0 d=0 w=<lock>`）出自修复前代码，判定已被 print_lock 重入 / CR4.PKE 门控 / munmap-pmm-LRU 系列修复吸收。RELRO 回归与 C75 无关：根因是异常 dump 的 `rdpkru` 在无 PKU 的 CPU 上 `#UD`（TCG `qemu64`），嵌套异常重入 `print_lock`；`wbinvd` 自检与 `current->mm` 空指针也已修，`print_lock` 改为可重入作为防御。取证方法就位：`[stall]` 的 `w=` 仅慢路径自旋期非零（CAS 成功即清 0：`d>0 w=0`=持锁干活、`w≠0`=正在自旋等锁；`d=0 w≠0` 即旧证据 `c0 st=1 d=0 w=<lock>` 的形态——裸自旋、尚未持任何锁），配合开机 `[kaslr] slide=` 行可解出锁符号（运行时地址 = 链接地址 + slide） | 降级为观测项：保留 `[stall]` 仪器，smoke/真机再撞上时按 `w=` 解锁身份 |
| C76 | `kernel/mm/vmm.c`（destroy）、`sched/process.c`（mm_put）、`mm/rmap.c`、`mm/pagecache.c`、`mm/mmap_syscall.c`、`mm/pagefault.c`、`sched/exec.c`、`sched/exit.c`、`mm/vma.c`、`mm/swapfile.c` | **页表拆解/访问锁缺失（已修已验证，2026-12-25）**：页表写入者（kswapd 存 entry、#PF 安装/COW、munmap/brk/mprotect 拆改）与释放者（exit 销毁）此前不同锁甚至无锁——OOM 杀进程时 exit 销毁与换出并发会释放 kswapd 正在写入的表页（确定 UAF），并可能在写盘途中把 `SWP_PENDING` 槽位交给第二页。已修：① `vmm_destroy_user_aspace` 全程持 `mm->pt_lock`（签名带 mm，5 个内核调用点同步）；② `rmap_find_one`/`pagecache_i_mmap_collect` 在收集锁内取 mm 引用、`swap_out_page`/`rmap_unmap_page` 用毕 `mm_put`，`mm_put` 先摘 rmap→复核 refcnt→销毁（销毁不可能与在途换出重叠）；③ `swap_slot_free` 只放行 `SWP_VALID`，owner 专用 `swap_slot_abort`；④ 同类无锁访问全部上锁：`vma_writeback`（逐页锁+`pmm_ref` 钉帧+锁外 ext2 写+复验清 PG_D，不再嵌套睡眠 mutex）、`vma_fork_shared`、`sys_mprotect` 尾段（嵌套锁+扫描兼容 swap entry）、`demand_page` 安装窗口、`cow_fault`（kswapd 中途换出→回退 swap_in）、`exec_grant`、`swap_in` 三处重读、brk 嵌套持锁、munmap 重计数入窗。**验证（12-25，修复后二进制）**：ktest smp2 218/6136/0 与 smp4 218/6138/0；smp4 全量 smoke default 416/mem128 412/mem2048 412/dual-disk 413/iso 414/**swap 110** 全绿；smp2+smp4 各三场景取证（60+20 OOM、30+20 满盘 ok=1、0+90 最重 teardown）**全部 0 no-ack / 0 deferred / 0 stall**，心跳全程健康。锁序与 #PF 等锁最坏延迟（<1.8s）入 `CODEBASE_SMP.md` §8.7 | 判定：已修复并验证；记录保留作回归对照 |

C56/C57/C61/C66/C67/C69/C70 已于硬化 v1 收口，条目见 `GAP_ANALYSIS_DONE.md`。

---

## 3. 能力差距

| 主题 | 缺口 | 影响 | 量级 |
|---|---|---|---|
| IPC | unix domain socket | 服务/客户端模型前提 | 约 1 周 |
| IPC | pthread 余项：取消、读写锁、优先级继承、`cond_timedwait` | 当前只有 create/join/mutex/cond | 各 100–300 行 |
| IPC | `alarm` / 定时信号 | 无超时唤醒，只有 `nanosleep` | 0.5 天 |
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
2. 页面回收：**回收 v1（kthread / rmap / LRU + 水位 / 统一 page cache / 直接回收 / kswapd / flusher）已收口（2026-12-22）**；**swap v1 已收口（2026-12-25，换出/换入/OOM 全链路实测 + smoke swap 档）**；余 C73 偶发复跑定位、C76 4 核验证收尾。
3. 验证面：`make smoke` + CI 已收口；本轮按分段（default/mem128/dual-disk/iso/mem2048）全绿，**`--smp 4` 全量矩阵待复跑一轮**。
4. 可观测性：loglevel + 崩溃环 + backtrace、**procfs/sysfs 已收口（2026-12-19）**；余 loadavg 采样与 debug syscall。
5. 内核加固：**canary / init_on_alloc / kheap 尾哨兵 / usercopy 内核侧校验 / 用户态 ASLR 已收口（2026-12-19）；内核镜像 KASLR 已收口（2026-12-20）**；余 KPTI（先量代价）。
6. 文件权限与限额：**文件权限已收口（2026-12-19，含线程组同步与 FAT 属主）**；余 CPU 时间限制/RLIMIT 与登录会话。
7. 驱动：**PCI 扫描校验已收口（C56）**；AHCI 已收口（含 tsc rate 不可信时的 deadline 兜底）。
8. 能力面：pipe/动态链接/线程/futex 已收口；余 unix socket、pthread 取消/读写锁、`alarm`。
9. 暂不做：新子系统、POSIX 全覆盖、网络栈。

---

已关闭条目见 `GAP_ANALYSIS_DONE.md`；编号 C1–C76 只在这两份账目里使用。
