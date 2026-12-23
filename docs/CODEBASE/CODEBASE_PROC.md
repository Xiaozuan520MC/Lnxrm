# §4 进程、调度与信号

> 本文回答：一个任务从创建到回收经历什么、`fork`/`execve` 具体改了哪些状态、调度器怎么选下一个、信号怎么落在用户栈上。任务表/描述符上限、量子等常量见 `include/sys/sched.h`。

## 4.1 职责边界

- 任务对象与槽位管理（分配、回收、父子关系、僵尸）。
- 进程资源（地址空间、fd 表、cwd、信号处置）的引用计数与销毁时机。
- `fork` / `clone` / `execve` / `exit` / `wait4`。
- 每 CPU 运行队列与上下文切换。
- 信号投递与用户态栈帧构造。
- 凭据与权限门（`CRED_USER/ROOT/KXLD` + 能力位 + uid/gid 三元组 + 文件 mode 的单一 DAC 检查）。

## 4.2 代码地图

| 文件 | 职责 | 关键入口 |
|---|---|---|
| `kernel/sched/task.c` | `/bin/init` 的地址空间与入口帧 | `kernel_spawn` |
| `kernel/sched/fork.c` | fork/clone 的子任务构建与入口帧 | `sys_fork`、`sys_clone`、`user_stack_map` |
| `kernel/sched/exec.c` | execve 的参数、镜像装载、提交与初始栈 | `sys_execve`、`exec_load_images`、`exec_build_stack`、`exec_commit` |
| `kernel/sched/exit.c` | 退出、僵尸回收、wait 状态 | `sys_exit`、`sys_waitpid` |
| `kernel/sched/pid.c` | pid 计数与分配 | `next_pid` |
| `kernel/sched/task_table.c` | 任务表槽位分配/回收、pid/generation 查找 | `task_alloc_slot`、`task_free_slot`、`find_task(_gen)`、`task_iter` |
| `kernel/mm/uaccess.c` | 用户指针门、逐页物化、copy_*_user | `user_ptr_ok`、`user_ptr_writable`、`copy_from_user`、`copy_to_user`、`copy_user_str` |
| `kernel/sched/process.c` | kernel/mm/files/fs/sighand 的分配、复制与 put；内核栈 | `mm_alloc`/`mm_dup`/`mm_put`、`files_*`、`fs_*`、`sig_*`、`kstack_alloc`/`kstack_free` |
| `kernel/sched/sched.c` | 每 CPU 队列、调度、切换、tick | `runqueue_add`、`runqueue_add_local`、`pick_next`、`schedule`、`switch_to`、`sched_tick`、`sched_maybe_preempt` |
| `kernel/sched/idle.c` | 调度器初始化、idle 任务、idle 循环 | `sched_init`、`sched_create_idle`、`idle_loop` |
| `kernel/sched/sleep.c` | 睡眠系统调用 | `sys_nanosleep` |
| `kernel/sched/elf.c` | ELF 校验、放置、装载 | `elf_place`、`elf_interp_path`、`elf_load`、`elf_load_dyn`、`elf_get_phdrs` |
| `kernel/sched/signal.c` | 信号队列、处理器、restorer、sigreturn | `send_signal`、`send_signal_group`、`do_signal_check`、`sys_sigaction`、`sys_sigprocmask`、`sys_sigreturn` |
| `kernel/sched/futex.c` | futex 等待队列（WAIT/WAKE） | `sys_futex`、`futex_cleanup` |
| `kernel/cred.c` | 凭据与能力门 | `cred_*`、`cap_*`、`kxld_protect_kill` |

## 4.3 任务对象

- 任务表是静态数组，槽 0 是 BSP idle；槽位复用是常态。
- **父链接存 `(pid, generation)`，不是指针**：槽位复用后，旧的父链接不会认错人；`(0,0)` 是"无主僵尸"的标记。
- 状态机：`UNUSED → EMBRYO → RUNNABLE/RUNNING → SLEEPING/STOPPED → ZOMBIE`，回收回 `UNUSED`。
- 每个任务有独立内核栈；栈顶是中断帧，栈底保存切换上下文 `cpu_ctx`。内核栈大小见 `include/sys/sched.h`；栈底一页不映射（guard），溢出走 `#DF` 的 IST1，报 double fault 而不是 triple fault。
- `struct task` 只持有四个**引用计数对象**：`mm`（PML4/VMA/brk/内存账）、`files`（fd 表）、`fs`（cwd）、`sig`（进程级信号处置与 pending）。线程组共享它们，**最后一个 `*_put` 才销毁**（`kernel/sched/process.c`）；idle/内核上下文共用静态 `kernel_mm/kernel_files/kernel_fs/kernel_sig`，永不释放。
- `/proc` 记账字段：`cmdline[128]`（exec/spawn 写入的 NUL 分隔 argv 块）、`exe[128]`、`cmdline_len`、`start_jiffies`（槽位认领时刻）、`utime_ticks/stime_ticks`（pit 按中断帧 `cs` 归账）、`nvcsw`（每次被切出 +1）、`nivcsw`（其中被 tick 抢占的那部分，`/proc/<pid>/status` 里 `voluntary = nvcsw - nivcsw`）、`last_cpu`（`switch_to` 在 `cpu_id` 清 -1 前记下）。`mm->min_flt/maj_flt` 由缺页路径按匿名/文件页分别累加。
- 僵尸的回收是惰性的：`task_alloc_slot` 只在找不到空闲槽时才做**第二遍扫描**，认领一个 `(0,0)` 且 `cpu_id == -1` 的无主僵尸。两遍不能合并：先认领的僵尸槽会在后面找到空闲槽时被永久留在 `T_EMBRYO`（实测连续 `systest ptest` 会把 64 个槽耗尽）。

## 4.4 fork：复制一个可运行的孩子

```
sys_fork
  → task_alloc_slot（EMBRYO）+ kstack_alloc
  → mm_dup（新根 + dup_user_aspace：共享帧，可写页清 W 标 COW）
  → files_dup / fs_dup / sig_dup（各自复制一份，不是共享）
  → vma_dup（深拷 VMA 表，每个节点各持一次文件引用）
  → 伪造返回帧：孩子 rax=0，父进程 rax=pid
  → runqueue_add（RUNNABLE）
```

关键点：

- 子进程的地址空间一开始和父进程共享物理帧；只有写才复制（`page_cow_break`）。
- `vma_fork_shared` 专门处理 `MAP_SHARED`：父子必须指同一帧，不能走 COW。
- fd 表复制的是引用，不是文件对象；dup/fork 都靠 `refcnt` 决定何时真正关闭。
- 失败路径按 `fail_fs → fail_files → fail_mm` 逆序 put，最后释放槽位与内核栈。

**clone：共享而不是复制**（`sys_clone`，参数 `(flags, stack, ptid, ctid, tls)`，flags 用 Linux 位值，见 `LNXRM_CLONE_*`）：

- 带 `CLONE_VM/FILES/FS/SIGHAND` 的对象**不再复制**，只是 `*_dup` 里加一个引用；没带的才走真正的复制。
- `CLONE_THREAD` 要求同时带 VM+SIGHAND（同 Linux）；子线程 `tgid` 继承、`parent_pid=0`（不可 wait）、`CLONE_SETTLS` 覆盖 FS base、`CLONE_CHILD_CLEARTID` 在 `sys_exit` 时清零 tid 字。

**线程的等待原语**：`futex` 有 WAIT/WAKE/REQUEUE/CMP_REQUEUE 四个操作，REQUEUE 把等待者从一个字搬到另一个字而不唤醒（条件变量的 broadcast 用它把等待者移到 mutex 字上）；`join` 睡在 `CLONE_CHILD_CLEARTID` 那个字上，`sys_exit` 先清零该字再 `futex_wake_word()`，所以等待者不会漏唤醒，也不需要轮询。用户态封装见 `userland/lib/tlib/pthread.h`。

**阅读顺序**：`sys_fork` → `mm_dup` → `dup_user_aspace` → `vma_dup` → `vma_fork_shared` → `sys_clone`。

## 4.5 execve：换掉地址空间

```
sys_execve
  → exec_copy_args（路径/argv/envp 拷进内核）
  → exec_read_image（读文件）
  → elf_interp_path（有 PT_INTERP 则再读解释器）
  → elf_place（program 先、interp 后；ET_EXEC bias=0，ET_DYN 由 bump 分配）
  → overlap 证明（两段映像不许相交）
  → elf_load / elf_load_dyn（把 PT_LOAD 映射进新 PML4）
  → exec_build_stack（argc/argv/envp/auxv）
  → exec_commit（复用同一个 mm：换 pml4，再销毁旧地址空间）
```

关键点：

- 接受 `ET_EXEC`（静态 `init`）与 `ET_DYN`（其余程序与 `.km` 模块）。
- 失败必须回滚到"调用方地址空间原封不动"；这是 `exec` 的硬契约。
- `exec_commit` 复用同一个 `mm`（引用计数不变），只换 `pml4`；顺序不能反：新根先发布并切 CR3，旧根才能销毁。
- 地址空间还被别的线程共享（`mm->refcnt > 1`）时 `execve` 直接返回 `EAGAIN`：换根会踩掉兄弟线程正在跑的地址空间。
- `execve` 清空 `user_fs`/`user_gs`：新镜像不该继承旧镜像的线程指针。
- auxv 至少包含 `AT_PHDR/AT_PHNUM/AT_ENTRY/AT_BASE/AT_PAGESZ/AT_RANDOM` 一类装载器需要的信息；新增字段时同时改内核与 `ld.so`。

**阅读顺序**：`exec_read_image` → `elf_interp_path` → `elf_place` → `elf_load_dyn` → `exec_build_stack` → `exec_commit`。

## 4.6 exit 与 wait4

- `sys_exit`：`futex_cleanup` → `fb_disown`（画屏归属唯一释放点）→ 判定线程组是否只剩自己 → `clear_child_tid` 清零 → 只有最后一个线程才 `vma_writeback` → `files_put`/`sig_put` 递减 → 子进程挂到 pid 1 → 给父进程 `SIGCHLD` → 变 ZOMBIE。
- `sys_waitpid`：只收自己的直接子进程；`WNOHANG` 不阻塞；返回 `(pid, 状态)`。
- kernel/mm/files/fs/sig 的真正销毁与内核栈释放都在最后一次 put（reap 或无主 corpse 回收）；僵尸的槽位和内核栈不能提前释放，父进程还要读退出码。
- 线程（`CLONE_THREAD`）不是子进程：`parent_pid=0` 不可 wait，退出只递减共享对象，不关兄弟线程还在用的 fd 表。

## 4.7 调度：每 CPU 一条 FIFO

- 每个 CPU 一条队列，`runqueue_add` 尾插，`pick_next` 取头，持续争用下就是 FIFO/RR。
- 每 CPU 一把 `rq_lock`（irqsave）保护自己的队列与 `nr_running`；`pick_next` 在自己的锁内摘头并发布 `cpu_id`/`rq_cpu=-1`。tick 在本地积压时向空闲 peer push，idle 从最忙 peer pull；跨队列搬任务按 CPU id 升序取两把锁，且只搬 `cpu_id == -1`（已停稳）的任务。
- **重新排队 current 必须走 `runqueue_add_local`**：current 的上下文只有在 `switch_to` 之后才对别的 CPU 有效。
- `switch_to` 只在目标任务的 `mm->pml4` 与当前 CR3 不同时切 CR3；idle 显式用 `master_pml4_phys()`。
- `swtch` 只保存调用约定要求的少量寄存器；其余状态都在中断帧/任务结构里。
- **`cpu_id` 的清除在切入侧完成**：`switch_to` 在 `swtch` 前只把 outgoing 任务发布到 `this_cpu_data()->switch_prev`，真正把 `prev->cpu_id` 置 `-1` 的是切入方调用的 `switch_finish()`（被唤醒的任务从 `swtch` 返回后，或新任务在 `glue_first` 的 `swapgs` 之前）。所以"变成僵尸"不等于"已离开 CPU"。
- **唤醒与切出的交接**：`runqueue_add` 只接收 `cpu_id == -1` 的任务。任务从 `state = T_SLEEPING/T_STOPPED` 到 `swtch()` 之间状态已变但栈还活着，此时的唤醒（tick、信号、pipe/futex/input）只把状态改成 `T_RUNNABLE`；`switch_finish()` 发布 `cpu_id = -1` 并把该任务补入本地队列。两边靠一对全屏障互相可见（不是同一把锁），所以唤醒不会丢，也不会出现两张 CPU 同跑一张栈。
- **回收内核栈一律 `kstack_free_off_cpu()`**：等 `cpu_id == -1` 再释放（有限自旋；超时宁可泄漏也不释放活栈）。无主 corpse 回收在选择 corpse 时同样要求 `cpu_id == -1`。
- tick 唤醒睡眠者、扣量子；**ring-3 帧与可抢占的 ring-0 帧都真切**：`preempt_count != 0` 时只记 `preempt_deferred`，真切走记 `preempt_kernel` 与该任务的 `nivcsw`（`/proc/lockstat` 汇总前两者）；idle 可在内核态被抢占。

**阅读顺序**：`runqueue_add` → `pick_next` → `schedule` → `switch_to` → `sched_tick`。

## 4.8 信号

- 处置表（handler 与该 handler 的 `sa_mask`）在 `struct sighand` 里，进程内线程共享（`CLONE_SIGHAND` 只是加引用）；每线程的屏蔽字 `sig_blocked` 与 `signal_pending` 仍在 `struct task` 里，clone 时复制。`SIGKILL`/`SIGSTOP` 不可捕获、不可忽略。
- 同步故障（SIGSEGV/BUS/ILL/FPE）用 `send_signal(current, sig)` 精确投递给肇事线程；`kill(pid)` 走 `send_signal_group`：任一未屏蔽线程接手，全组屏蔽则挂在 `sighand->pending`，由 `do_signal_check` 原子领取；SIGKILL/SIGSTOP 发给全组。
- 信号只入队并唤醒；真正的处理在返回用户态前的 `do_signal_check`。
- 处理器调用走用户栈上的帧：内核把原中断帧、信号号、restorer 地址压进去；`sigreturn` 再恢复。
- restorer 是一小段用户态代码，负责在处理器返回后执行 `sigreturn` 系统调用。
- 嵌套信号一次只投一帧；`sigprocmask` 决定哪些信号此刻可见。

**阅读顺序**：`send_signal`/`send_signal_group` → `do_signal_check` → `deliver_handler` → `sys_sigreturn`。

## 4.9 凭据与权限

- 三级：`CRED_USER`（普通用户）、`CRED_ROOT`（root）、`CRED_KXLD`（内核保护层，idle/内核线程）。`kind` 由有效 uid 派生：euid==0 → ROOT，否则 USER；每次成功的 set-id 都重新派生，`caps` 随 `kind` 清零——两处状态不会各自为政。
- `struct cred` 是完整 POSIX 三元组：`uid/ruid/suid`、`gid/rgid/sgid`、补充组 `groups[CRED_NGROUPS]`、`umask`。`uid` 是**有效** uid：ps、kill 门、VFS 检查都读它；`ruid` 是 getuid() 的答案。
- 能力位：`CAP_KILL`、`CAP_SYS_ADMIN`、`CAP_FB`；门是纯函数，拒绝时打印一行回执。
- set-id 语义按 POSIX：root 可以改整个三元组（`setresuid` 的完整形式）；非 root 只能在 ruid/euid/suid 已有的值之间移动，因此"降权后拿回 root"会被拒绝（`ksetuid(0)` → `EACCES`）。`setgid` 一族同构，但不改 `kind`。
- **单一 DAC 门**：`cred_perm()` 按 owner → group（含补充组）→ other 顺序判定；root 绕过读/写，执行仍要求普通文件至少有一个 x 位（目录对 root 直接可搜索）。`vfs_open_file` 查最终节点的 R/W，create/unlink/mkdir/rename/symlink/link 查父目录的 W|X，unlink/rmdir 另查 sticky（01777 里只有条目主、目录主或 root 能删），`chdir` 查目标目录 X。
- 属主来源：ext2 的 `i_uid/i_gid/i_mode` 原样进 vnode；FAT32 不存属主，挂载时记下 `current->cred` 作为整卷属主；`/dev` 合成 `0666`。
- exec：`exec_read_image` 先查 X；`exec_commit` 之后 `cred_exec()` 应用 set-user/group-ID 位（euid/egid 与 saved id 一起移动，SUID 到 0 即回到 ROOT tier）。
- `kill` 的规则是"同 [有效] uid 或 `CAP_KILL`"，pid 1 与 KXLD 另有一层 `kxld_protect_kill`。
- **进程级凭据**：每线程仍内嵌一份 `struct cred`，但 set-id 调用在 `cred_lock` 内改完自己后由 `cred_commit()` 复制给同 `tgid` 的所有线程；`cred_perm`/`cred_capable`/`cred_root`/`cred_mem_quota` 等判定读也取同一把锁，读者不会看到半份 cred。exec 仍要求单线程（`mm->refcnt == 1`），所以 SUID 只影响本线程。

## 4.10 改代码前必须记住

1. 父链接永远用 `(pid, generation)`，不要存 `struct task *`。
2. `fork`/`execve` 的失败路径必须把地址空间、fd、配额恢复到进入前的状态。
3. `exec_commit` 先发布新 PML4，再销毁旧地址空间。
4. 任何写用户内存的内核路径先过 `user_ptr_writable`。
5. 调度的临界区里不要 `schedule()`；唤醒一律在锁外。
6. 共享对象只在最后一个 `*_put` 销毁；`sys_exit` 只递减，不要顺手 `kfree`/销毁别人的 kernel/mm/files/fs/sig。
7. `mm->refcnt > 1` 时不要换地址空间（`execve` 返回 `EAGAIN`）；线程组共享同一份。
8. 释放别人的内核栈前确认 `cpu_id == -1`（`kstack_free_off_cpu`）；`switch_to` 里的 `swtch` 还没返回时，那块栈仍是活的。

## 4.11 维护提示

- 生命周期/调用链变了改 4.4–4.8；状态机新增状态时同步 4.3；资源对象增删时同步 4.3 与 §8.9。
- 不要在这里写任务槽数、量子、信号编号；它们住头文件。
- 历史 bug 的来龙去脉进 `GAP_ANALYSIS_DONE.md`。
