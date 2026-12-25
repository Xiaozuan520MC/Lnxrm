# POSIX 兼容路线

> 本文回答：**以 POSIX.1-2017 为目标，内核、libc、shell/工具三层分别还缺什么、要先做什么。**
> 姊妹篇：`docs/COMPATIBLE/LINUX.md`（Linux 功能对照：同一类场景 Linux 提供什么、LNXRM 缺什么）。两份文档共享的若干工作项已在文中标注。
>
> 基线：73 个 syscall（`arch/lnxrm_syscalls.def`）、ktest 214 cases / 6080 checks、smoke 分段全绿（default 413/413；各形态数字见 `GAP_ANALYSIS.md`）。
> 本文只写"结论 + 缺口 + 落点 + 优先级"，不写实现细节；具体代码边界见 `docs/CODEBASE/`。

---

## 0. 结论

**当前内核能支撑"单终端、单进程组、自己写的小程序"，离 POSIX 兼容还差三层：**

1. **内核语义缺口**（本文第 3 节）：最要紧的是 `wait` 状态编码、`getpid` 的线程语义、`open/mkdir` 的 mode 参数、`NR_FDS=16`、`MAP_ANONYMOUS`、`SIGPIPE`、`stat` 的时间戳/`st_rdev`、`poll/select`、终端 `termios`、进程组/会话。没有这些，任何按 POSIX 写的程序都会在"第一屏"就出错。
2. **libc 缺口**（第 4 节）：`userland/lib/ulib.c` 只有 253 行，**没有 errno、malloc、stdio、string.h、ctype、stdlib、time 格式化、目录流**。POSIX 兼容首先是 libc 兼容；现在连 `strcmp` 都没有（`lsh.c` 里自己手写了一个）。
3. **shell/工具缺口**（第 5 节）：`lsh` 支持管道与 `< >` 重定向和 `cd/pwd` 两个内建，没有变量、引号、`&&/||`、脚本、作业控制；POSIX 的 Shell & Utilities 一卷还要求约 160 个工具。

**路线判断**：如果目标是"POSIX 源码能编译、常用程序能跑"，先做第 3 节的 P0 + 移植 musl（第 4 节），比自写 libc 便宜；如果目标是"POSIX 认证"，则需要第 3～5 节全部完成，并按第 8 节用 posixtestsuite/pjdfstest 验收。

---

## 1. 判定口径

POSIX.1-2017 分四卷，与内核直接相关的是前两卷：

| 卷 | 内容 | 本项目的对应层 |
|---|---|---|
| Base Definitions | 术语、头文件、错误码 | `include/uapi/` + libc 头 |
| System Interfaces | 约 1,100 个函数（文件、进程、信号、线程、IPC、时间…） | 内核 syscall + libc 包装 |
| Shell and Utilities | `sh` 命令语言 + 约 160 个工具 | `userland/bin/` |
| Rationale | 不具约束力 | — |

**"兼容"必须三层同时成立**：内核语义正确（第 3 节）→ libc 暴露标准名字与 `errno`（第 4 节）→ shell/工具可替换（第 5 节）。任何一层缺失，上层程序都会失败，且失败点往往不在缺的那一层（例如没有 `errno` 时，`fopen` 失败只会返回 NULL，调用方无法分辨原因）。

优先级定义：

- **P0**：不修则"任何 POSIX 程序都无法正确运行"。
- **P1**：常用程序（shell、coreutils、编辑器、服务）会踩到。
- **P2**：合规完整性/可选特性（realtime、aio、locale、pty）。

---

## 2. 现状能力矩阵

| 领域 | 覆盖度 | 已有 | 关键证据 |
|---|---|---|---|
| 进程创建/终止 | 中 | `fork/clone/execve/exit/wait4/getpid/getppid` | `kernel/sched/{fork,exec,exit}.c`；`wait4` 只认 `WNOHANG` |
| 信号 | 低 | 13 个信号、`sigaction/sigprocmask/sigreturn/kill`、`SIGCHLD` 在子进程退出时投递 | `kernel/sched/signal.c`；无 `SIGPIPE/SIGALRM/SIGUSR2`，`sigaction` 无 `sa_flags`/`siginfo` |
| 进程组/会话 | 无 | — | `struct task` 无 `pgid/sid`，`kill(0/-pgid)` 返回 `EINVAL` |
| 线程 | 中 | `clone(CLONE_VM/FILES/FS/SIGHAND/THREAD/SETTLS/SETTID/CLEARTID)` | `kernel/sched/fork.c`；`tlib/pthread.h` 只有 create/join/mutex/cond |
| 同步 | 低 | futex `WAIT/WAKE/REQUEUE/CMP_REQUEUE` | `kernel/sched/futex.c`；无 `WAIT_BITSET/ROBUST/PI` |
| 内存 | 中 | `brk/mmap/munmap/mprotect`（匿名 fd=-1、文件、`MAP_FIXED`、`SHARED/PRIVATE`） | `kernel/mm/mmap_syscall.c`；无 `MAP_ANONYMOUS/msync/mlock/mremap` |
| 文件 I/O | 中 | `open/close/read/write/lseek/dup2`；`O_CREAT/EXCL/TRUNC/APPEND/CLOEXEC` | `kernel/fs/vfs/vfs_syscall.c`；`open/mkdir` 无 mode 参数，`NR_FDS=16` |
| 目录 | 中 | `mkdir/rmdir/getdent/chdir/getcwd`、符号链接/硬链接 | `openat/faccessat` 只认 `AT_FDCWD`；无 `*at` 其余成员 |
| 元数据 | 中 | `stat/lstat/fstat/chmod/fchmod/chown/fchown/lchown/umask/access` | `struct lnxrm_stat` 56 B，无时间戳、无 `st_rdev` |
| 终端 | 极低 | `/dev/console`（行缓冲、单 waiter） | `kernel/fs/vfs/vfs.c:console_read`；无 `termios`、无控制终端 |
| IPC | 低 | `pipe`（4 KiB）、命名 shm（`shm_open/shm_unlink` + `mmap`） | 无 `pipe2/mkfifo/AF_UNIX/mq/sem` |
| 时间 | 低 | `gettimeofday`、`nanosleep`（`EINTR` + rem） | 无 `clock_gettime`、无定时器、无 `alarm` |
| 资源限制 | 无 | — | 无 `getrlimit/getrusage/sysconf/times` |
| 凭据 | 中高 | 三元组 + 组列表 + `umask` + `access` | `kernel/cred.c` 的 `cred_set*` 规则基本 POSIX |
| 错误码 | 低 | 28 个（`EFAIL`…`ELOOP`） | 缺 `E2BIG/EISDIR/EROFS/EFBIG/ENOTSUP/EOVERFLOW/ETIMEDOUT/EDEADLK/ENFILE` |
| 错误报告 | 无 | 所有接口直接返回 `-errno` | libc 无 `errno/strerror/perror` |
| 环境/系统信息 | 低 | `uname` | 无 `sysconf/confstr/pathconf`；`utsname` 字段 64 B（POSIX 要求 ≥ 65 含 NUL 的语义需复核） |

---

## 3. 内核层：按 POSIX 章节补

每项格式：**要求 / 现状 / 要做什么 / 落点 / 优先级**。

### 3.1 进程创建与终止（POSIX §2.2.2、§2.2.3）

| # | POSIX 要求 | 现状 | 要做什么 | 落点 | 优先级 |
|---|---|---|---|---|---|
| 1 | `wait`/`waitpid` 状态必须是 16 位编码：正常退出 `code<<8`，信号终止为 `signo`，`WIF*` 可判别 | 内核把 `exit_code` 原样返回（`kernel/sched/exit.c:sys_waitpid`） | 在 `sys_exit` 里编码状态，或在 libc 层转换（建议内核编码，Linux 同构） | `kernel/sched/exit.c` | **P0** |
| 2 | `getpid()` 在线程中返回线程组 id | `h_getpid` 返回 `current->pid`，线程中是 tid | 改为 `current->tgid`；另加 `gettid()`（Linux 用） | `kernel/syscall/sys_proc.c` | **P0** |
| 3 | `execve` 支持 `#!` 脚本 | `kernel/sched/exec.c` 只认 ELF，脚本返回 `ENOEXEC` | 读首行 `#!`，改 exec 目标为解释器并把脚本路径并入 argv | `kernel/sched/exec.c` | **P0** |
| 4 | `ARG_MAX` 级别参数空间 | `EXEC_MAX_ARGS=16`、`EXEC_ARG_LEN=64`（`include/internal/task_internal.h`） | 参数改为 exec 时动态拷贝到新栈，取消 16×64 上限 | `kernel/sched/exec.c` | P1 |
| 5 | `waitpid` 的 `WUNTRACED/WCONTINUED`、`waitid` | 只有 `WNOHANG` | 随作业控制一起做（§3.3） | `kernel/sched/exit.c` | P1 |
| 6 | `_exit` 与 `exit` 区分（`exit` 运行 atexit/stdio 清理） | 内核 `exit` 即 `_exit` 语义（正确） | libc 实现 `exit` | libc | P1 |
| 7 | `exit_group`（多线程整体退出） | 无；`kexit` 只退当前线程 | 新增 `exit_group` syscall（也是 Linux 兼容项） | `kernel/sched/exit.c` | P1 |

### 3.2 信号（POSIX §2.4）

| # | 要求 | 现状 | 要做什么 | 落点 | 优先级 |
|---|---|---|---|---|---|
| 8 | `SIGPIPE`：写无读端的 pipe/FIFO/socket 时必须产生 | `pipe_write` 只返回 `EPIPE`，无信号 | 加 `SIGPIPE` 编号并投递；默认动作终止 | `uapi/lnxrm_abi.h`、`kernel/fs/pipe.c`、`signal.c` | **P0** |
| 9 | `sigaction` 的 `sa_flags`：`SA_RESTART/SA_NODEFER/SA_RESETHAND/SA_SIGINFO` | `lnxrm_sigaction.sa_flags` 保留必须为 0；handler 只有 `int` 参数 | 实现 flags 与 `siginfo_t`/`ucontext`；`SA_RESTART` 需要"可重启 syscall"标记 | `kernel/sched/signal.c`、`uapi/lnxrm_abi.h` | P1 |
| 10 | `sigpending/sigsuspend/sigwait/sigtimedwait/sigqueue` | 均无 | 在 task 上加 pending 集查询与原子挂起 | `kernel/sched/signal.c` | P1 |
| 11 | `alarm/pause/setitimer` | 均无 | 依赖 §3.12 定时器 | `kernel/time.c`（新建） | P1 |
| 12 | 完整信号集（`SIGUSR2/SIGALRM/SIGPIPE/SIGTSTP/SIGTTIN/SIGTTOU/SIGWINCH/SIGTRAP/SIGSYS`…） | 13 个，缺上面这些 | 扩展编号与默认动作表；标准信号不排队（符合 POSIX） | `uapi/lnxrm_abi.h`、`signal.c` | P1 |
| 13 | `kill(0, sig)` / `kill(-pgid, sig)` | 返回 `EINVAL` | 依赖进程组（§3.3） | `kernel/sched/signal.c` | P1 |
| 14 | `sigaltstack` | 无 | 可选；栈溢出处理需要 | `kernel/sched/signal.c` | P2 |
| 15 | 实时信号（`SIGRTMIN..`、排队、`sigqueue` 带值） | 无 | Realtime 选项；先不做 | — | P2 |

### 3.3 进程组、会话与作业控制（POSIX §2.4.1、§2.4.2）

**要求**：`setpgid/getpgid/getsid/setsid`、`kill(-pgid)`、控制终端与前台进程组、`SIGTTIN/SIGTTOU/SIGTSTP`、`waitpid(WUNTRACED)`。

**现状**：`struct task` 只有 `pid/tgid/parent_pid`，没有 `pgid/sid`；`lsh` 用显式 pid 列表等待，`Ctrl-C` 只能杀单个进程。

**要做什么**：

1. `struct task` 增加 `pgid`、`sid`；`fork` 继承，`setpgid/setsid` 修改并做合法性检查。
2. `kill` 支持 `pid==0`（本组）与 `pid<0`（指定组）。
3. 终端层（§3.10）记录前台组；`read` 时后台组收到 `SIGTTIN`。
4. 停止/继续状态 `T_STOPPED` 已有，接上 `WUNTRACED` 与 `SIGCONT` 即可。

**落点**：`kernel/sched/{task,fork,exit,signal}.c`、`kernel/fs/vfs` 的 console 层。
**优先级**：P1（没有它，`sh -i` 的 `&`、`fg/bg`、`Ctrl-Z` 都做不了；但对非交互程序无影响）。

### 3.4 线程（POSIX Threads option）

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 16 | `pthread_create/join/detach/self/equal/once/atfork` | 只有 create/join（`tlib/pthread.h`） | 补其余；`detach` 需要内核侧"线程退出自回收" | P1 |
| 17 | 每线程 TLS | `pth_create` 未设 `CLONE_SETTLS`，子线程继承父 FS base → 多线程 `__thread` 共享 | 在 clone 时给每个线程建 TCB（含 DTV/模块表），或限制为"无线程 TLS" | **P0（若宣称支持线程）** |
| 18 | `pthread_exit` 只退当前线程 | `kexit` 已按"最后一个线程退出组"处理 | 语义已接近；补 `exit_group` 供 `exit()` 用 | P1 |
| 19 | 取消（`pthread_cancel/setcancelstate/cleanup_push`） | 无 | 需要取消点（read/write/nanosleep/cond_wait）与栈展开约定 | P2 |
| 20 | 线程属性（栈大小、detach state、调度） | 无 | `pthread_attr_*` 完整实现 | P2 |

### 3.5 同步原语（POSIX §2.9）

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 21 | `pthread_mutex_*`（含 `PTHREAD_MUTEX_ERRORCHECK/RECURSIVE`、`trylock`、`timedlock`） | 只有 lock/unlock（2 状态 futex） | 类型字段 + `trylock`（CAS）+ 超时（`clock_gettime`） | P1 |
| 22 | `pthread_cond_*`（含 `timedwait`、属性时钟） | wait/signal/broadcast，无超时；`futex` 的 `WAIT` 带非 0 timeout 直接返回 `EINVAL`（`kernel/sched/futex.c`） | 实现 futex 超时（或 `WAIT_BITSET`），再接 `clock_gettime` | P1 |
| 23 | 读写锁/屏障/自旋锁 | 无 | libc 层用 futex 构建，或内核补 `FUTEX_WAKE_OP` 优化 | P2 |
| 24 | `sem_*`（无名/命名信号量） | 无 | libc 用 futex 实现无名；命名走 `/dev/shm` 或新 syscall | P2 |
| 25 | `robust mutex`（持有者死亡自动释放） | 无 | 需要 `set_robust_list` + `FUTEX_ROBUST`（Linux 兼容项） | P2 |

### 3.6 内存管理（POSIX §2.7）

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 26 | `mmap(MAP_ANONYMOUS)` | 未定义该 flag；匿名靠 `fd=-1` | 接受 `MAP_ANONYMOUS(0x20)` 并与"fd=-1"等价（也是 Linux 兼容的硬前提） | **P0** |
| 27 | `msync` | 无；`MAP_SHARED` 在 munmap/exit 时回写 | 新增 `msync`，支持 `MS_SYNC/MS_ASYNC` | P1 |
| 28 | `mlock/munlock/mlockall/munlockall` | 无 | 内核无 swap，语义上"已锁定"，但仍要返回成功并记账 | P1 |
| 29 | `mremap`（Linux）/`madvise`/`mincore` | 无 | 兼容项；`mremap` 对 malloc 扩容有用 | P2 |
| 30 | `shm_open` + `ftruncate` 调整大小 | 大小只能在 open 时给（`shm_open(name, flags, size)`） | 补 `ftruncate`（§3.7），shm 文件支持 resize | P1 |
| 31 | 栈自动增长 | 用户栈固定区，越界即 `SIGSEGV` | 可选：栈 VMA 上 `MAP_GROWSDOWN` 语义 | P2 |

### 3.7 文件描述符与 I/O（POSIX §2.5、§2.6）

| # | 要求 | 现状 | 要做什么 | 落点 | 优先级 |
|---|---|---|---|---|---|
| 32 | `open(path, flags, mode)` | 内核签名只有 2 参；内部固定 `0666&~umask` | 改为 3 参（`openat` 已带 mode）；`mkdir(path, mode)` 同理 | `kernel/fs/vfs/vfs_syscall.c` | **P0** |
| 33 | `dup`（不只是 `dup2`） | 只有 `dup2` | 加 `dup`；`dup3` 顺带 | 同上 | P1 |
| 34 | `fcntl`：`F_DUPFD/F_GETFD/F_SETFD/F_GETFL/F_SETFL/F_SETLK/F_GETLK` | 无 | 需要 fd 标志位与 OFD 锁表；`O_NONBLOCK` 也挂在这里 | 同上 + 各 `file_ops` | **P0（对程序移植）** |
| 35 | `O_NONBLOCK` 语义（read/write 返回 `EAGAIN`） | 无 | pipe/console/dev 增加非阻塞分支；文件不阻塞可忽略 | `kernel/fs/*` | P1 |
| 36 | `pread/pwrite/readv/writev` | 无 | 基于现有 `file_ops.read/write` 组合 | `kernel/fs/vfs/vfs_syscall.c` | P1 |
| 37 | `truncate/ftruncate` | 只有 `O_TRUNC` 打开时截断 | `file_ops` 增 `truncate`；ext2/fat32 实现 | `kernel/fs/{ext2,fat32,vfs}` | P1 |
| 38 | `fsync/fdatasync` | 只有全局 `sync` | `file_ops` 增 `flush`；ext2 落 inode/数据 | 同上 | P1 |
| 39 | `poll/select/pselect` | 无 | 需要"等待队列 + 就绪掩码"抽象，pipe/console/fd 都接入 | 新 `kernel/fs/poll.c` | **P1（POSIX 必需）** |
| 40 | fd 上限 | `NR_FDS=16`（`include/types.h`） | 改为按进程动态表或至少 256；`sysconf(_SC_OPEN_MAX)` 要报一致值 | `include/sys/sched.h`、vfs | **P0** |
| 41 | `O_NOFOLLOW/O_DIRECTORY/O_PATH/O_SYNC/O_NOCTTY` | 无 | 按需补；`O_NOFOLLOW` 与安全相关，优先 | vfs | P1 |
| 42 | `creat()` | 无 | libc 用 `open(O_CREAT|O_WRONLY|O_TRUNC)` 实现即可 | libc | — |

### 3.8 文件与目录操作（POSIX §2.5、§2.6）

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 43 | `*at` 家族：`openat/fstatat/unlinkat/renameat/mkdirat/linkat/symlinkat/readlinkat/fchmodat/fchownat/utimensat/faccessat` | 只有 `openat/faccessat`，且只认 `AT_FDCWD` | 让目录 fd 携带路径/树身份，按 `dirfd` 解析相对名 | P1 |
| 44 | `fchdir` | 无 | 目录 fd → cwd（需要 `fs_struct` 存 vnode 引用而非仅路径） | P1 |
| 45 | `mkfifo` | 无 | FIFO 是"有名字的 pipe`；需要 inode 类型 + 打开语义 | P1 |
| 46 | `mknod`（XSI） | 无 | devfs 是内核注册的，用户态建节点需要权限模型 | P2 |
| 47 | `statvfs/fstatvfs` | 无 | ext2/fat32 已有 freespace，补块数/inode 数/挂载标志 | P1 |
| 48 | `pathconf/fpathconf/confstr/sysconf` | 无 | 常量表 + 每挂载点覆盖 | P1 |
| 49 | `readdir` 语义 | 内核 `getdent` 自定义结构 | libc 用 `getdents` 风格封装（`d_off` 可用 cookie） | libc |
| 50 | 只读文件系统的 `EROFS` | 写只读挂载返回 `EACCES` | 区分 `EACCES`（权限）与 `EROFS`（挂载只读） | P1 |

### 3.9 文件元数据（POSIX §2.6）

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 51 | `struct stat` 含 `st_rdev`、`st_atim/st_mtim/st_ctim` | 56 B，只有 dev/ino/mode/nlink/uid/gid/size/blksize/blocks | 扩字段（追加，保持前 56 B 兼容）；ext2 已存时间，只需读出 | **P0** |
| 52 | `utimensat/utime/futimens` | 无 | 依赖 #51 的字段与 inode 写回 | P1 |
| 53 | `chmod/chown` 的 POSIX 规则 | `cred_may_chmod/chown_check` 基本正确 | 补 `fchmodat(AT_SYMLINK_NOFOLLOW)`；补 `EACCES` 与 `EPERM` 的区分 | P2 |
| 54 | FAT32/合成节点的 uid/gid | 恒 0 | 挂载选项 `uid=/gid=/umask=`（Linux 惯例，POSIX 无要求） | P2 |

补充：**`access()` 必须按 real uid/gid 判定**（POSIX §2.6），当前 `sys_access` 用 `current->cred` 的 effective 身份（`kernel/fs/vfs/vfs_syscall.c`）→ P1；`faccessat` 同理。

### 3.10 设备与终端（POSIX §2.8、§2.11）

这是当前最薄的一块，也是"能不能跑交互式程序"的分水岭。

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 55 | `termios`：`tcgetattr/tcsetattr/tcflush/tcdrain/tcsendbreak/tcflow`、`cfgetispeed/cfsetispeed` | 无；console 固定行缓冲、回显由 shell 自己做 | 建 tty 层（line discipline：ICANON/ECHO/ISIG/IEXTEN），console 变成 tty 的一个实例 | **P1** |
| 56 | `isatty/ttyname/ctermid` | 无 | libc + tty 层（`/dev/tty`） | P1 |
| 57 | 控制终端、`/dev/tty`、前台进程组 | 无 | 与 §3.3 一起做：session 关联 tty、`TIOCSPGRP/TIOCGPGRP` | P1 |
| 58 | `TIOCGWINSZ`、`SIGWINCH` | 无 | 从 framebuffer 几何取行列，resize 时发信号 | P2 |
| 59 | pty：`/dev/ptmx`、`/dev/pts/N`、`openpty` | 无 | 终端模拟器/ssh 类程序的前提 | P2 |
| 60 | `/dev/null`、`/dev/zero`、`/dev/full`、`/dev/random`、`/dev/urandom` | **都没有**（devfs 只有 console/fb0/kbd0/mouse0/input0/ps2-*/dipc-*） | 4 个字符设备即可，成本很低但对脚本/程序意义大 | **P0** |

### 3.11 IPC（POSIX §2.6、§2.10）

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 61 | `pipe` 语义（`PIPE_BUF` 原子写、EOF、`EPIPE`+`SIGPIPE`） | 4 KiB，原子写满足；缺 `SIGPIPE` | 见 #8 | **P0** |
| 62 | `pipe2(O_CLOEXEC/O_NONBLOCK)`、`mkfifo` | 无 | 见 #33/#35/#45 | P1 |
| 63 | `AF_UNIX` socket 族（`socket/socketpair/bind/connect/listen/accept/send/recv/shutdown/getsockname/getpeername/setsockopt/getsockopt`） | 无 | 新 `kernel/ipc/unix.c` + fd 类型扩展；`socketpair` 可先做（本地进程间最常用） | P1（POSIX 必需） |
| 64 | 命名 shm 的完整语义（权限位、`ftruncate`、最后一个 close 才销毁） | 名字 32 B，大小 open 时给，销毁语义已对 | 补权限与 resize | P1 |
| 65 | POSIX 消息队列 `mq_*` | 无 | Realtime 选项 | P2 |
| 66 | POSIX 信号量 `sem_open/sem_wait/sem_post/...` | 无 | libc 可先用 futex 实现无名信号量 | P2 |
| 67 | `shmget/shmat/shmctl`（SysV） | 无 | XSI 选项；非 POSIX 必需 | P2 |

### 3.12 时间（POSIX §2.8）

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 68 | `clock_gettime/clock_getres/clock_settime`（`CLOCK_REALTIME/MONOTONIC/PROCESS_CPUTIME_ID/THREAD_CPUTIME_ID`） | 只有 `gettimeofday` | 新 `kernel/time.c`：`jiffies/HZ` 给 MONOTONIC，任务 `utime/stime` 给 CPU 时钟 | **P0** |
| 69 | `clock_nanosleep`（绝对/相对、`TIMER_ABSTIME`） | 只有相对 `nanosleep` | 基于 #68 | P1 |
| 70 | `timer_create/timer_settime/timer_delete/timer_gettime`、`alarm/setitimer/pause` | 无 | 定时器轮/红黑树；与 `SIGALRM` 一起 | P1 |
| 71 | `time()`、`times()`、`gettimeofday` 保留 | `time()` 是 libc；`times()` 无 | libc 包装 `clock_gettime`；`times` 用任务 ticks | P1 |
| 72 | 时间精度 | `HZ` 为时钟粒度（见 `arch/x86_64/include/cpu.h`） | 报告 `CLOCK_REALTIME` 的 `tv_nsec` 由 RTC 微秒补齐 | P1 |

### 3.13 资源限制与统计（POSIX §2.5）

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 73 | `getrlimit/setrlimit`（`RLIMIT_NOFILE/CPU/AS/NPROC/STACK/CORE`） | 无；容量是编译期常量（`NR_TASKS=64/NR_FDS=16/MAX_MOUNTS=8`） | 每任务 rlimit + 分配路径检查；与 `sysconf` 对齐 | P1 |
| 74 | `getrusage` | 无 | 任务已有 `utime_ticks/stime_ticks/min_flt/maj_flt`，可直接汇总 | P1 |
| 75 | `sysconf(_SC_*)` | 无 | 常量表：OPEN_MAX、CLK_TCK、PAGESIZE、ARG_MAX、CHILD_MAX、NGROUPS_MAX… | P1 |
| 76 | `getpriority/setpriority/nice` | 无 | 调度器是 RR，无优先级；可先返回固定值并接受 `setpriority` 为 no-op（需在文档标注） | P2 |

### 3.14 环境与系统信息

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 77 | `uname` 字段与语义 | 5×64 B；`nodename` 恒 "lnxrm" | 与 `/proc/sys/kernel/hostname` 联动；字段长度按 POSIX 语义复核 | P1 |
| 78 | `gethostname/sethostname` | libc 层，读 sysctl | 补 libc 包装 | P1 |
| 79 | `getlogin/getpwnam/getgrnam` 等用户数据库 | 无 | 最小 `/etc/passwd` 解析放 libc；内核只需 uid/gid | P2 |

### 3.15 错误处理

| # | 要求 | 现状 | 要做什么 | 优先级 |
|---|---|---|---|---|
| 80 | errno 全集 | 28 个，缺 `E2BIG/EISDIR/EROFS/EFBIG/ENOTSUP/EOVERFLOW/ETIMEDOUT/EINPROGRESS/EDEADLK/ENFILE/ENOLCK/EILSEQ` | 补编号与使用点（尤其 `EISDIR/EROFS/E2BIG`） | **P0** |
| 81 | `errno/strerror/perror` | 无（接口直接返回负值） | libc 层：每个 wrapper 把 `-r` 转 `errno` 并返回 -1 | **P0** |

---

## 4. libc 层

`userland/lib/ulib.{h,c}` 现状：546 + 253 行，导出 `syscall1/2/sys_call3/5/6`、`k*` 包装、`xstrlen/xputs/xprinti/xphex/xprintf`、`kfb_*`、`dl*`、`kmod_meta_read`。**它不是 POSIX libc**。

POSIX 要求的头文件/函数族与现状：

| 头 | POSIX 要求 | 现状 |
|---|---|---|
| `<errno.h>` | `errno` + 全部宏 | 无 |
| `<stdlib.h>` | `malloc/calloc/realloc/free/aligned_alloc/posix_memalign/abort/exit/_Exit/atexit/getenv/setenv/unsetenv/putenv/system/strtol/strtoul/strtod/atoi/qsort/bsearch/abs/div/rand/srand` | 无（连 `malloc` 都没有；线程栈直接 `mmap`） |
| `<stdio.h>` | `FILE/fopen/fclose/fread/fwrite/fseek/ftell/fflush/printf/fprintf/sprintf/snprintf/v*/scanf/fgets/fputs/getchar/putchar/perror/remove/rename/tmpfile/setvbuf` | 只有 `xprintf`（支持 `%s %d %u %x %c %%`，无宽度/精度） |
| `<string.h>` | `strcpy/strncpy/strcat/strncat/strcmp/strncmp/strchr/strrchr/strstr/strlen/strdup/strtok/memcpy/memmove/memset/memcmp/strerror/strerror_r` | 只有 `xstrlen`；`lsh.c` 自己写了 `strcmp` |
| `<ctype.h>` | `isalnum/isalpha/isdigit/isspace/…/tolower/toupper` | 无 |
| `<time.h>` | `time/clock_gettime/localtime/gmtime/strftime/mktime/difftime/nanosleep` | 无 |
| `<signal.h>` | `sigaction/sigprocmask/sigpending/sigsuspend/sigwait/kill/raise/alarm/pause/signal` | 只有内核包装 `k*` |
| `<unistd.h>` | `read/write/open/close/lseek/fork/exec*/_exit/getpid/getppid/sleep/usleep/chdir/getcwd/dup/dup2/pipe/access/unlink/rmdir/fsync/truncate/isatty/ttyname/sysconf/confstr/pathconf/getopt` | 部分（只有 `k*` 名字） |
| `<fcntl.h>` | `open/fcntl/creat` + `O_*`/`F_*` | 无 `fcntl` |
| `<sys/stat.h>` | `stat/fstat/lstat/chmod/fchmod/mkdir/mkfifo/umask` + `struct stat` | 内核有子集，字段不全 |
| `<sys/statvfs.h>` | `statvfs/fstatvfs` | 无 |
| `<sys/mman.h>` | `mmap/munmap/mprotect/msync/mlock/munlock` | 子集（无 msync/mlock） |
| `<sys/wait.h>` | `wait/waitpid/waitid` + `W*` 宏 | 无宏；内核状态未编码 |
| `<dirent.h>` | `opendir/readdir/closedir/rewinddir/telldir/seekdir/scandir` | 无 |
| `<poll.h>` `<sys/select.h>` | `poll/select/pselect` | 无 |
| `<pthread.h>` | 全套 | `tlib/pthread.h` 仅 create/join/mutex/cond |
| `<semaphore.h>` | `sem_*` | 无 |
| `<sched.h>` | `sched_yield/sched_get_priority_*/sched_setscheduler` | 无 |
| `<setjmp.h>` `<locale.h>` `<regex.h>` `<fnmatch.h>` `<glob.h>` `<wordexp.h>` `<langinfo.h>` `<iconv.h>` `<math.h>` | 各自函数 | 全部无 |

**两条路线**：

- **A. 移植 musl**（推荐先评估）：MIT 许可、单库、体积小；它依赖的具体系统调用集属于二进制兼容层，本文不展开。需要内核补的最小集约 30 个调用（`set_tid_address/rt_sigaction/clock_gettime/getrandom/...`），补完即可编译出"POSIX 程序"，不必自写 stdio/malloc。
- **B. 自建 libc**：按上表逐族实现。好处是 ABI 可以保持自有编号；坏处是 stdio/malloc/locale/regex 的工作量远大于内核侧。

无论 A/B，**`errno` 语义必须改**：现在所有 `k*` 直接返回负 errno，POSIX 要求返回 -1 并设置 `errno`。

---

## 5. shell 与工具

`userland/bin/lsh.c`（337 行）现状：`|` 管道、`< >` 重定向、`cd/pwd` 两个内建、按 pid 等待子进程；**没有**变量、引号、`&&/||`、`;`、`*` 通配、`$?`、`for/while/if/case`、函数、`trap`、脚本文件、作业控制、内建 `test/printf/export/ulimit`。

POSIX Shell & Utilities 要求 `sh` 的完整命令语言 + 约 160 个工具（`cat chmod cp cut date dd diff dirname du echo env expr find grep head id kill ln ls mkdir mkfifo mv od paste printf ps pwd rm sed sleep sort tail tar tee test touch tr tty uname uniq wc xargs` 等）。

**建议**：不追 POSIX 工具全集。要么把 busybox 移植过来（需要先决定二进制兼容路线，不在本文范围），要么只补 shell 语言核心 + 10 个左右自用工具。POSIX 认证是另一量级的工程。

---

## 6. 内核明确不需要做的

以下属于 libc/用户态，不应下沉到内核：

- 格式化输出（`printf` 族）、`FILE` 缓冲、`scanf`
- `malloc` 族（用 `brk/mmap` 在 libc 实现）
- 目录流（`opendir/readdir` 在内核 `getdent` 之上实现）
- 环境变量表（`environ` 已由 `crt0.S` 从栈上发布，其余在 libc）
- locale/`iconv`/正则/`fnmatch`/`glob`/`wordexp`
- `math`、`setjmp`（纯用户态）
- `getopt`、`basename/dirname`

---

## 7. 路线图（按优先级，阶段可并行）

### P0：让"第一个 POSIX 程序"能跑（内核语义修复，约 15 项）

1. `wait` 状态编码（#1）
2. `getpid` 返回 tgid（#2）
3. `open/mkdir` 的 mode 参数（#32）
4. `NR_FDS` 扩到 ≥256 或动态（#40）
5. `MAP_ANONYMOUS`（#26）
6. `SIGPIPE` + `EPIPE` 联动（#8、#61）
7. `stat` 补 `st_rdev` 与时间戳（#51）
8. errno 补齐 `EISDIR/EROFS/E2BIG/ENOTSUP/ETIMEDOUT`（#80）
9. `/dev/null`、`/dev/zero`、`/dev/random`、`/dev/urandom`（#60）
10. `#!` 脚本（#3）
11. `clock_gettime(CLOCK_MONOTONIC)`（#68）
12. `fcntl` 最小集 + `O_NONBLOCK`（#34、#35）
13. `dup`（#33）
14. 线程 TLS（#17，若宣称支持线程）
15. libc `errno` 语义（#81）

**验收**：一个静态链接的 POSIX 风格 hello（含 `write/exit`）、`cat`、`ls`（用自建 libc）能跑；`ktest` 增加"状态编码/`getpid`/`MAP_ANON`/`SIGPIPE`"用例。

### P1：常用程序

- 进程组/会话（§3.3）
- termios + 控制终端（#55–#57）
- `poll/select`（#39）
- `*at` 家族、`fchdir`（#43、#44）
- `truncate/fsync/statvfs`（#37、#38、#47）
- 定时器/`alarm`（#11、#70）
- `getrlimit/sysconf/getrusage`（#73–#75）
- `pread/pwrite/readv/writev`（#36）
- `msync/mlock`（#27、#28）
- `mkfifo`、`pipe2`（#45、#62）
- `AF_UNIX`（#63），先做 `socketpair`

**验收**：`sh` 能跑通 `a | b > f`、`Ctrl-C` 只杀前台组、`more` 能按键翻页、`cat /dev/zero | head` 能停。

### P2：合规完整性

- `siginfo` + `SA_*`、实时信号（#9、#15）
- `pthread` 取消/读写锁/屏障/`cond_timedwait`（#19–#25）
- `pty`（#59）
- `mq_*`/`sem_*`（#65、#66）
- `aio_*`（可选）
- locale（至少 `C`/`POSIX`，POSIX 允许）
- `statvfs` 的完整字段、`pathconf` 每挂载点

---

## 8. 验收方法

| 工具 | 覆盖 | 接入方式 |
|---|---|---|
| **Open POSIX Test Suite**（posixtestsuite） | 线程、信号、IPC、定时器语义 | 交叉编译到 LNXRM，作为 `systest` 的新套件 |
| **pjdfstest** | 文件系统语义（`rename/unlink/link/chmod` 边界） | 移植到自有 libc 或 busybox |
| **LTP** | Linux 语义（与功能路线共享） | 决定二进制兼容路线之后才能接入 |
| **现有 ktest** | 内核内部契约 | 每个 P0 项加至少 1 个用例；保持 `211 cases` 基线只增不减 |
| **smoke** | 端到端 | 每个 P0 项加 shell 判据（现有 403 条） |

建议把"POSIX 兼容"的进度用**通过的测试用例数**表示，而不是"实现了多少函数"——前者可验收，后者不可。

---

## 附录 A：73 个 syscall 支撑的 POSIX 接口

| syscall | 支撑的 POSIX 函数/语义 |
|---|---|
| `read/write` | `read/write/pread?/writev?`（后者未实现） |
| `open/close` | `open/close/fopen/creat?` |
| `lseek` | `lseek/fseek/ftell` |
| `brk` | `malloc`（后端）、`sbrk?` |
| `getdent` | `opendir/readdir/closedir`（需 libc 封装） |
| `dup2` | `dup2/fcntl(F_DUPFD)?` |
| `nanosleep` | `nanosleep/clock_nanosleep?/sleep/usleep` |
| `getpid/getppid` | `getpid/getppid/getpgrp?`（进程组未实现） |
| `fork/execve/exit/wait4` | `fork/execve/exec*/_exit/wait/waitpid/system` |
| `kill` | `kill/raise/killpg?` |
| `uname` | `uname` |
| `sigaction/sigprocmask/sigreturn` | `sigaction/sigprocmask/signal`（`sigreturn` 是内部） |
| `ps/diskinfo` | 非 POSIX（本项目扩展） |
| `mkdir/unlink/rmdir/rename` | `mkdir?/unlink?/rmdir/rename`（缺 mode 与 `*at`） |
| `setuid` 族、`getuid` 族、`getgroups/setgroups`、`umask` | 凭据函数 |
| `sync` | `sync/fsync?`（后者未实现） |
| `mmap/munmap/mprotect` | `mmap/munmap/mprotect` |
| `stat/lstat/fstat` | `stat/lstat/fstat`（字段不全） |
| `gettimeofday` | `gettimeofday/time?` |
| `pipe` | `pipe/popen?`（缺 `pipe2`） |
| `reboot/shutdown` | 非 POSIX |
| `chdir/getcwd` | `chdir/getcwd`（缺 `fchdir`） |
| `shm_open/shm_unlink` | POSIX 共享内存对象（缺 `ftruncate`） |
| `arch_prctl` | 非 POSIX（TLS） |
| `mount/umount` | 非 POSIX（Linux 扩展） |
| `symlink/link/readlink` | `symlink/link/readlink`（缺 `*at`） |
| `ioctl` | `ioctl`（设备自定义） |
| `clone` | `pthread_create`（后端） |
| `futex` | `pthread_mutex/cond`（后端） |
| `chmod/fchmod/chown/fchown/lchown/access` | 文件权限函数（缺 `*at`/时间戳） |
| `openat/faccessat` | `openat/faccessat`（只认 `AT_FDCWD`） |

---

## 附录 B：缺口速查（P0）

- [ ] `wait` 状态编码
- [ ] `getpid` = tgid；`gettid` 新增
- [ ] `open(path, flags, mode)`、`mkdir(path, mode)`
- [ ] `NR_FDS ≥ 256`
- [ ] `MAP_ANONYMOUS`
- [ ] `SIGPIPE` + `EPIPE`
- [ ] `struct stat` 的 `st_rdev` 与 `st_atim/st_mtim/st_ctim`
- [ ] errno：`EISDIR/EROFS/E2BIG/ENOTSUP/ETIMEDOUT`
- [ ] `/dev/null`、`/dev/zero`、`/dev/random`、`/dev/urandom`
- [ ] `#!` 脚本
- [ ] `clock_gettime(CLOCK_MONOTONIC)`
- [ ] `fcntl`（最小集）+ `O_NONBLOCK`
- [ ] `dup`
- [ ] 线程 TLS（`clone(CLONE_SETTLS)`）
- [ ] libc `errno` 语义
