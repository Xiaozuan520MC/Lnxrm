# 已完成条目（原第 6 节）

> 只记结论、原因和实测数字，过程细节在 git 历史里。仍开放的条目见 `GAP_ANALYSIS.md`。

## 2026-12

- **12-25 swap 显式开关（swapon/swapoff）**：取消开机自动探测——swap 唯一启用路径是 `swapon(2)`（73 号，路径型 syscall），`swapoff(2)`（74 号）停止新换出并逐任务把所有换出页换回；槽位状态机即进度（换回即 FREE，重试不重复处理），PENDING/READING 跳过重扫、I/O 全在 `sw.lock` 外；内存不足返回 -ENOMEM 且区域保持启用，`used==0` 才关区。`swap.c`/`swap.h` 改名 `swapfile.c`/`swapfile.h`；`swap_in_page` 增加 `may_oom`（swapoff 不借 OOM 杀人）；用户态 `/bin/swapon`、`/bin/swapoff`。ktest `test_swap_on_off` 回环断言，219 cases/6149 checks/0 failed；smoke default 420/420（SwapTotal=0 基线）+ swap 档 smp2/smp4 各 117/117（swapon→46 MiB 往返→swapoff→归零）。
- **12-25 页表拆解/访问锁缺失（C76）**：页表写入者与释放者不同锁甚至无锁，exit 销毁与 kswapd 换出并发时表页 UAF + PENDING 槽位被第二页抢走。修法：`vmm_destroy_user_aspace` 全程持 `mm->pt_lock`（签名带 mm）、`rmap_find_one`/pagecache 收集器在收集锁内取 mm 引用 + `mm_put` 先摘 rmap 再复核计数、`swap_slot_free` 只放行 `SWP_VALID`（owner 专用 `swap_slot_abort`）、`vma_writeback`/`vma_fork_shared`/mprotect/demand_page/cow_fault/exec_grant/swap_in 九处无锁访问上锁（writeback 逐页锁 + 钉帧 + 锁外 ext2 写）。锁序 `mm->lock → pt_lock` 入 §8.7。ktest 218/6138/0；**已验证（12-25）**：修复后二进制 smp4 全量 smoke 全绿（含 swap 110/110）+ smp2/smp4 六场景取证全 0。
- **12-25 swap v1**：`/swap.img`（8 MiB=2048 页）slot→LBA 预缓存；swap entry = 非 present + bit8 + slot<<12，无 swap cache、独占页一槽一引用；`swap_out_page` 存 entry→解锁→有界 shootdown→写盘→`SWP_VALID`→释放帧，`swap_in_page` slot_pin→回读→CAS 安装→释放 slot；kswapd 匿名预算 2048 页 + 文件 384 页、门槛 8×high；`swaptest` 子/父双进程逐页回读工具。实测：46 MiB 逐页回读 ok=1、换出 3072 页、满盘 2048/2048；OOM 三形态取证（杀 8977/13610 页）；ktest 4 用例；smoke `swap` 档 110/110。
- **12-25 RELRO 回归根因**：TCG `qemu64` 无 PKU，异常 dump 的 `rdpkru` 即 `#UD`，嵌套异常重入 `print_lock` 死锁。修法：`CR4.PKE` 门控 `rdpkru`、删 `wbinvd` 自检、#PF dump 加 `current->mm` 空指针防护、`print_lock` 改可重入（owner CPU/depth，所有解锁路径必释放）。串口 `#UD rip=` 直接定位；smoke 全量恢复全绿。
- **12-25 C74-1 收口**：`swaptest num()` 把 `"0"` 当缺省，`swaptest 0 22` 实分 66 MiB 造成"22 MiB 就 OOM"误报；修后 22 MiB 场景 anon 正常回落（1 页）。
- **12-25 smoke 两处修复**：Guest 构造把 `-machine` 提取放最前（否则 `if=ide` 绑到默认 pc 机器，AHCI 不出现、根挂不上，全线伪失败）；`extra_disks` 循环变量遮蔽 `shlex` 结果导致 dual-disk 档必崩（`TypeError: list + str`）。

- **12-23 真机旧 userland 全进程 SIGSEGV（err=0x15）**：旧镜像的代码段被映射成「只读 + XD」，内核按 NX 严格判定后首条指令即取指保护错。修法：`exec_grant()` 对「present + 取指 + 只读 + XD」的页面就地清 NX 授权（可写/COW/MMIO 仍拒绝，W^X 不变），`vmm_map_user()` 每次映射顺带修正三层表项的 U/NX，异常 dump 改为单次持锁输出并逐级打印 U/W/N 位。真机验证：旧 userland 完整跑起来、shell 提示符出现、心跳证明系统存活。
- **12-23 启动与卡死可观测性**：`boot_stage` 阶段标记；`[stall]`（某核停止 tick）与 `[lock]`（自旋锁等待超时）两条绕开 print_lock、直写串口与 VGA 底行；默认关闭的 `diag` 开关带前 48 条系统调用轨迹、5 秒心跳与 `exec grant` 日志。`sysfs_init()` 移到 `sti` 之后，不再可能阻塞启动。真机据此定位到「BSP 停在 sysfs_init → jiffies 冻结 → 所有 sleep 永不唤醒」。
- **12-23 真机 BIOS 黑屏**：panic 发生在 `fb_init()` 之前，图形模式下不可见。根因是 E820 低端碎片使 16 MiB 堆窗口整段落在 reserved 区；改为遍历 usable 条目、在最高可容纳条目的尾部放置堆窗口。同轮注释瘦身 147 文件 -9502 行（35.4% → 7.22%）。KTEST 6080/6080，smoke 四形态全绿。
- **12-22 页面回收 v1（P1–P8）**：kthread、rmap、LRU/水位、统一 page cache、直接回收、kswapd、flusher。修出两个真问题：`address_space` 无引用计数导致 pagecache 双重释放；AHCI deadline 由可被拉大的 TSC rate 推出导致端口永久自旋（rate 越界退回 2 GHz + 有界失败）。KTEST 6080/6080，smoke 五形态全绿；遗留 **C73**（`ptest concurrent munmap` 偶发一次，未复现）。
- **12-21 smoke「步骤无输出」偶发**：两个根因——串口 FIFO 的中断/轮询两个读者抢字节，QEMU 空 FIFO 返回 0 让整行命令变空串；`phase_iso` 从环境取 `KTEST` 默认 0，静默换掉启动镜像。修法：`lnxrm_uart_trygetc()` 原子化；脚本改用 `nm` 直接问镜像、把回显当收据、单步限次重试。压测 120/120，全量矩阵 1765/1765。
- **12-21 内核抢占**：syscall 入口建帧后 `sti`；`preempt_count` 把抢占点显式化；`schedule()` 拆出返回「是否真切换」的 `__schedule()`；reschedule IPI 对所有帧生效。观测项：`nivcsw`、`/proc/lockstat` 的 `preempt_kernel/preempt_deferred`。KTEST 6079/6079。
- **12-20 KASLR（物理 + 虚拟基址）**：镜像仍链接在固定地址，靠 `.krelocs`（按「解析值落在镜像区间」选点）在 E820 槽位里搬移；物理与虚拟滑移耦合，`PHYS_TO_VIRT` 继续成立，PMM/VMM 零改动。附带收益：滑移不吃 managed 窗口（128 MiB 下可用 94.4 MiB，旧做法 38.4 MiB）。KTEST 6066/6066。
- **12-20 两处门禁稳定性**：ext2 inode 表整块回写与 inode stripe 锁粒度不匹配，同块邻居互相回滚（`fsstress` 短读），改为按表块号取可睡眠互斥后 `err=0`；smoke 的 shell 提示符不是有序启动标记（init 早于 `[boot] ready` 打印），移出有序表、改为整份转录判定。
- **12-20 SMP P0–P5**：每 CPU 运行队列、PCP/kheap magazine、块缓存分片与 ext2 细粒度锁、IRQ affinity + TLB 全接入、设备表与 per-CPU 统计。修掉「fork 写保护 vs 另一线程破裂 COW」的帧引用复活（4 线程 fork 挂死）。TCG 下 syscall/pipe 约 2.5×，fork/create 因全范围 shootdown 回落（性能以 KVM 为准）。KTEST 6061/6061。
- **12-19 硬化 v1**：启动校验 C56/C57/C61/C66/C67/C69/C70 收口；内核数据 NX、stack protector/clash/auto-init、init_on_alloc、kheap 尾哨兵、usercopy 三门、RDRAND/RDSEED、用户态 ASLR v1、`/dev/{u,}random`。KTEST 6059/6059。
- **12-19 syscall 家族拆分**：`syscall.c` 759→251，`h_*` 按家族拆到 `sys_file/sys_proc/sys_cred/sys_misc`；ext2 名字层拆出 `ext2_namei.c`。纯移动。
- **12-19 ktest 分类 + 用例隔离**：用例按 `drivers/fs/ipc/mm/sched/lib` 归目录；链接顺序变化暴露 usercopy 依赖邻页的隐含假设，用例入口加 `isolate_test_window()`。KTEST 6039/6039。
- **12-19 第二轮拆分**：`include/internal/` 七个接缝头；`syscall.c` 1388→759、`task.c` 1340→200、`sched.c` 948→445，`vfs`/`ext2_dir`/`framebuffer`/`ahci` 各自拆分。纯移动。KTEST 6038/6038。
- **12-19 目录拆分**：`vfs`、`ext2`、`framebuffer`、`ahci` 四个大文件按职责拆目录。纯移动。KTEST 6039/6039。
- **12-19 procfs/sysfs 完整版**：per-open 四件套、路径快照、`seq_file`、kobject 与 `/sys` 树、`/proc` 全量（meminfo/stat/interrupts/buddyinfo、`<pid>/*`、`<pid>/task/*`）。KTEST 6038/6038。
- **12-19 慢路径小样 + user 降权**：`/bin/fsstress`（并发 create/write/回读/unlink 压可睡眠 mutex 的 park/handoff）、`/bin/su`（setuid 1000 后 exec lsh）、`/tmp` 01777。smoke 390/390。
- **12-19 权限边界**：set-id 变更同步整个线程组（`cred_lock` + `cred_commit()`）；FAT32 属主改为挂载时的 `cred`，不再恒 0。KTEST 5982/5982。
- **12-18 权限模型 + 并发 munmap**：POSIX 三元组 cred、单一 `cred_perm()` DAC 门、SUID/SGID exec、syscall 扩到 72；`t_ptest` 两线程 240 轮压 mmap/munmap。KTEST 5973，smoke 374/374。
- **12-18 基座收口**：lockdep-lite、TLB shootdown、每帧 `struct page` + PCP、waitq/mutex（FS 锁改可睡眠）；修 `runqueue_add` 僵尸双跑与任务槽泄漏。KTEST 5846，smoke 355/355。
- **12-17 整理**：注释清理；`drivers/fs/ipc/lib/mm` 收回 `kernel/`，`image/` 移入 `docs/`。
- **12-15 线程后续**：futex REQUEUE/CMP_REQUEUE、`kheap_trim`/`pmm_drain_stash`/`filepage_reclaim`、`switch_finish()` 发布 `cpu_id`。smoke 355/355。
- **12-14 线程/进程模型 M1–M6**：`struct task` 拆出 `mm/files/fs/sig` 引用计数对象，clone 按 `CLONE_*` 共享、组信号、每线程 32 KiB 内核栈 + `#DF` 走 IST1。smoke 1488/1488。
- **12-06 `/dev` 抽象**：字符设备从私有 syscall 搬到 `/dev` + `ioctl(47)`，编号 70→47。smoke 1446/1446。
- **12-05 M2/M3**：ld.so RUNPATH/RPATH、符号介入、INIT/FINI 顺序、BSS 尾清零；ext2 硬/软链接与真实 `nlink`。smoke 1506/1506。
- **12-04 锁、矩阵与 CI**：只读 `fs_ops` 放锁、FAT `tx_seq` seqlock、tick 回写移出 IRQ；C68 矩阵 + CI。smoke 1249/1249。

## 2026-11

- **11-25~30 S3/S3.1/S4**：动态链接、`syscall/sysretq` 出入口、`swapgs`+TLS、gzip 启动解压、shutdown、全分区枚举/GPT、显式 mount/umount、UEFI GRUB、PS/2 下沉 r3。KTEST 5339。
- **11-22~24 S2 ext2 换根**：`disk.img` 换 ext2 并接管 `/`，块层走 `blk_io_*`，`e2fsck -n` 作硬判据。smoke 270/270。
- **11-08~19 设备与 shell**：信号表压紧、表驱动 `syscall_do`、六参文件映射、OOM killer、内核 W^X、pipe、shell `|<>`、PS/2 ring3 模块、删 initramfs、smoke 切 q35。smoke 270/270。
- **11-04~13 调度与缓存**：尾插 FIFO/RR、队头读入锁、每设备 `io_lock` + FIFO、元数据锁 + 锁外 I/O、LLVM 工具链。

## 2026-10

- **10-25~30 FAT32 边界**：写超卷 `ENOSPC`、LFN 校验和/序号、静默损坏三件、目录扩链、三道同步门、BPB/簇链/MBR 边界。

## 早期

- 引导链、buddy/分页、中断、PS/2、AHCI、帧缓冲控制台等从零搭建的条目不再逐条记录；当前状态见 `CODEBASE_*.md`。
