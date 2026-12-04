# §4 进程、调度与信号

> 本文回答：一个任务从创建到回收经历什么、`fork`/`execve` 具体改了哪些状态、调度器怎么选下一个、信号怎么落在用户栈上。任务表/描述符上限、量子等常量见 `include/sys/sched.h`。

## 4.1 职责边界

- 任务对象与槽位管理（分配、回收、父子关系、僵尸）。
- `fork` / `execve` / `exit` / `wait4`。
- 每 CPU 运行队列与上下文切换。
- 信号投递与用户态栈帧构造。
- 凭据与权限门（`CRED_USER/ROOT/KXLD` + 能力位）。

## 4.2 代码地图

| 文件 | 职责 | 关键入口 |
|---|---|---|
| `kernel/sched/task.c` | 任务生命周期、用户内存拷贝门 | `task_alloc_slot`、`sys_fork`、`sys_execve`、`sys_exit`、`sys_waitpid`、`kernel_spawn`、`user_ptr_ok`、`user_ptr_writable` |
| `kernel/sched/sched.c` | 每 CPU 队列、调度、切换、tick | `runqueue_add`、`runqueue_add_local`、`pick_next`、`schedule`、`switch_to`、`sched_tick`、`sched_maybe_preempt` |
| `kernel/sched/elf.c` | ELF 校验、放置、装载 | `elf_place`、`elf_interp_path`、`elf_load`、`elf_load_dyn`、`elf_get_phdrs` |
| `kernel/sched/signal.c` | 信号队列、处理器、restorer、sigreturn | `send_signal`、`do_signal_check`、`sys_sigaction`、`sys_sigprocmask`、`sys_sigreturn` |
| `kernel/core/protect.c` | 凭据与能力门 | `cred_*`、`cap_*`、`kxld_protect_kill` |

## 4.3 任务对象

- 任务表是静态数组，槽 0 是 BSP idle；槽位复用是常态。
- **父链接存 `(pid, generation)`，不是指针**：槽位复用后，旧的父链接不会认错人；`(0,0)` 是"无主僵尸"的标记。
- 状态机：`UNUSED → EMBRYO → RUNNABLE/RUNNING → SLEEPING/STOPPED → ZOMBIE`，回收回 `UNUSED`。
- 每个任务有独立内核栈；栈顶是中断帧，栈底保存切换上下文 `cpu_ctx`。内核栈大小见 `include/sys/sched.h`。
- 僵尸的回收是惰性的：`task_alloc_slot` 撞到空槽不足时才顺带收僵尸。

## 4.4 fork：复制一个可运行的孩子

```
sys_fork
  → task_alloc_slot（EMBRYO）
  → dup_user_aspace（共享帧，写页标 COW）
  → vma_dup（深拷 VMA 表，共享文件页引用）
  → fd 表 refcnt++
  → 伪造返回帧：孩子 rax=0，父进程 rax=pid
  → runqueue_add（RUNNABLE）
```

关键点：

- 子进程的地址空间一开始和父进程共享物理帧；只有写才复制（`page_cow_break`）。
- `vma_fork_shared` 专门处理 `MAP_SHARED`：父子必须指同一帧，不能走 COW。
- fd 表复制的是引用，不是文件对象；dup/fork 都靠 `refcnt` 决定何时真正关闭。

**阅读顺序**：`sys_fork` → `dup_user_aspace` → `vma_dup` → `vma_fork_shared`。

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
  → exec_commit（先赋 current->pml4，再销毁旧地址空间）
```

关键点：

- 接受 `ET_EXEC`（静态 `init`）与 `ET_DYN`（其余程序与 `.km` 模块）。
- 失败必须回滚到"调用方地址空间原封不动"；这是 `exec` 的硬契约。
- `exec_commit` 的顺序不能反：新 PML4 先发布，旧地址空间才能销毁。
- `execve` 清空 `user_fs`/`user_gs`：新镜像不该继承旧镜像的线程指针。
- auxv 至少包含 `AT_PHDR/AT_PHNUM/AT_ENTRY/AT_BASE/AT_PAGESZ/AT_RANDOM` 一类装载器需要的信息；新增字段时同时改内核与 `ld.so`。

**阅读顺序**：`exec_read_image` → `elf_interp_path` → `elf_place` → `elf_load_dyn` → `exec_build_stack` → `exec_commit`。

## 4.6 exit 与 wait4

- `sys_exit`：关 fd → `fb_disown`（画屏归属唯一释放点）→ 子进程挂到 pid 1 → 给父进程 `SIGCHLD` → 自己变 ZOMBIE。
- `sys_waitpid`：只收自己的直接子进程；`WNOHANG` 不阻塞；返回 `(pid, 状态)`。
- 僵尸的内核栈和任务对象不能提前释放：父进程还要读退出码。

## 4.7 调度：每 CPU 一条 FIFO

- 每个 CPU 一条队列，`runqueue_add` 尾插，`pick_next` 取头，持续争用下就是 FIFO/RR。
- 全局 `runq_lock`（irqsave）保护所有队列；`pick_next` 读队头也在锁内。
- **重新排队 current 必须走 `runqueue_add_local`**：current 的上下文只有在 `switch_to` 之后才对别的 CPU 有效。
- `switch_to` 只在目标 `pml4` 与当前 CR3 不同时切 CR3；idle 显式用 `master_pml4_phys()`。
- `swtch` 只保存调用约定要求的少量寄存器；其余状态都在中断帧/任务结构里。
- tick 唤醒睡眠者、扣量子；用户态返回前才真正抢占；idle 可在内核态被抢占。

**阅读顺序**：`runqueue_add` → `pick_next` → `schedule` → `switch_to` → `sched_tick`。

## 4.8 信号

- 信号表是固定槽位；`SIGKILL`/`SIGSTOP` 不可捕获、不可忽略。
- `send_signal` 只入队并唤醒；真正的处理在返回用户态前的 `do_signal_check`。
- 处理器调用走用户栈上的帧：内核把原中断帧、信号号、restorer 地址压进去；`sigreturn` 再恢复。
- restorer 是一小段用户态代码，负责在处理器返回后执行 `sigreturn` 系统调用。
- 嵌套信号一次只投一帧；`sigprocmask` 决定哪些信号此刻可见。

**阅读顺序**：`send_signal` → `do_signal_check` → `deliver_handler` → `sys_sigreturn`。

## 4.9 凭据

- 三级：`CRED_USER`（普通用户）、`CRED_ROOT`（root）、`CRED_KXLD`（内核保护层，idle/内核线程）。
- 能力位：`CAP_KILL`、`CAP_SYS_ADMIN`、`CAP_FB`；门是纯函数，拒绝时打印一行回执。
- `setuid` 只能单向降权；`kill` 的规则是"同 uid 或 `CAP_KILL`"，pid 1 与 KXLD 另有一层 `kxld_protect_kill`。

## 4.10 改代码前必须记住

1. 父链接永远用 `(pid, generation)`，不要存 `struct task *`。
2. `fork`/`execve` 的失败路径必须把地址空间、fd、配额恢复到进入前的状态。
3. `exec_commit` 先发布新 PML4，再销毁旧地址空间。
4. 任何写用户内存的内核路径先过 `user_ptr_writable`。
5. 调度的临界区里不要 `schedule()`；唤醒一律在锁外。

## 4.11 维护提示

- 生命周期/调用链变了改 4.4–4.8；状态机新增状态时同步 4.3。
- 不要在这里写任务槽数、量子、信号编号；它们住头文件。
- 历史 bug 的来龙去脉进 `GAP_ANALYSIS_DONE.md`。
