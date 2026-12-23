# §5 系统调用与 ABI

> 本文回答：用户态怎么进内核、参数怎么传、权限门在哪、加一个 syscall 要改哪些文件。**编号与结构体的唯一事实来源是 `arch/lnxrm_syscalls.def` 与 `include/uapi/lnxrm_abi.h`**，本文不抄全表。

## 5.1 两道门，一份帧

| 门 | 入口 | 用在 |
|---|---|---|
| `syscall` | `arch/x86_64/boot/entry64.S:entry_SYSCALL_64` | 用户态实际使用的快路径 |
| `int 0x80` | `isr128` | 兼容门，保持可用 |

两道门压出的 `intr_frame` 逐字段同构，所以 `syscall_do` 不关心来源；只有出口指令不同：`syscall` 路径走 `sysretq`（目标 RIP 规范性检查失败时退回 `iretq`），`int 0x80` 始终 `iretq`。

- 编号：`rax`
- 参数：`rdi/rsi/rdx/r10/r8/r9`（Linux 六寄存器约定；第 4 参不是 `rcx`，因为 `syscall` 会用它存返回 RIP）
- 返回：`rax`
- 未知编号：`-ENOSYS`，并且**先按编号查表，不先问门**

## 5.2 分发与 ABI 源

- `arch/lnxrm_syscalls.def` 是 X-macro 的唯一列表：编号、名字、入口、门、门名。
- `include/uapi/lnxrm_abi.h` 用编译期断言校验编号与结构体布局；用户态与内核共用这份定义。
- `kernel/syscall/syscall.c` 的 `sysents[]` 由 `.def` 展开；新增编号只需改 `.def` + 实现函数 + `lnxrm_syscalls.def` 的末尾计数。
- **只追加不重排**：编号是 ABI，已发布的编号不能改。`/dev` 抽象（2026-12-06）一次性退役了 23 个私有编号（fb/kbd/mouse/input/dipc/ps2），把剩余项压紧重排——这是唯一一次重排，用户态与内核同批重建。此后恢复"只追加、删除留洞"的规则：`clone` 与 `futex` 就是这样追加的（编号见 `arch/lnxrm_syscalls.def`）。
- ABI 结构体（`lnxrm_stat`、`timespec`、`utsname`、`ps_entry`、`dirent`、`fb_info`、`sigaction` 等）都有 `_Static_assert` 锁布局；改字段必须全量重编用户态。

## 5.3 参数与指针

- 内核不信任任何用户指针：字符串走 `copy_user_str`，定长结构走 `copy_from_user`/`copy_to_user`。
- 写用户内存前必须过 `user_ptr_writable`（先解 COW）；只读路径用 `user_ptr_ok`。
- 没有"统一前置检查"：每个 syscall 自己校验参数范围/对齐/长度，错误码按 POSIX 习惯。
- `mmap` 是六参：`addr/len/prot/flags/fd/offset`，后三个从 trap frame 的 `r10/r8/r9` 取。
- `clone` 是五参：`flags/stack/ptid/ctid/tls`，flags 用 Linux 位值（`LNXRM_CLONE_*`）；第 4 参 `ctid` 在 `r10`（参数顺序照 Linux）。

## 5.4 权限门

| 门 | 语义 | 拒绝 |
|---|---|---|
| `GATE_ADMIN` | 需要 `CAP_SYS_ADMIN` | `-EACCES` + 一行回执 |
| 设备 open 门 | `/dev/fb0` 需 `CAP_FB`；`/dev/kbd0`、`/dev/mouse0`、`/dev/input0`、`/dev/ps2-*`、`/dev/dipc-*` 需 `CAP_SYS_ADMIN` | `-EACCES` + 一行回执 |
| `fb_owner_gate` | 同一时刻只允许一个画屏归属者（设备层，`kernel/fs/vfs/vfs.c`） | `-EACCES` + 回执 |
| DAC 门 | 文件属主/组/other 的 R/W/X（`cred_perm()`，`kernel/cred.c`；在 `kernel/fs/vfs/vfs.c` 的 open/父目录/sticky 与 `vfs_syscall.c` 的 chdir 处调用） | `-EACCES` |
| 无门 | 普通用户可用 | — |

顺序是硬的：**先能力门，后归属门，最后 DAC 门**。`/dev/fb0` 的 `FBIO_INFO` 只读几何信息，不过归属门；画屏请求先过 open 时的 `CAP_FB`，再过 `fb_owner_gate`，而 open 本身还要过 `/dev/fb0` 的 0666 DAC 检查。set-id 调用（50..72）不在分发器设门：每条自己按 `cred_*()` 的规则判定，chmod/chown 的属主规则在 VFS 里。

## 5.5 syscall 分类（找实现用）

| 类别 | 代表 | 主要实现 |
|---|---|---|
| fd 读写 | `read/write/open/close/lseek/getdent/dup2` | `kernel/fs/vfs/vfs_syscall.c` |
| 进程 | `fork/clone/execve/exit/wait4/getpid/getppid/ps` | `kernel/sched/{fork,exec,exit,task}.c`、`kernel/syscall/sys.c`、`kernel/syscall/sys_proc.c` |
| 同步 | `futex`（仅 WAIT/WAKE） | `kernel/sched/futex.c` |
| 信号 | `kill/sigaction/sigprocmask/sigreturn` | `kernel/sched/signal.c` |
| 内存 | `brk/mmap/munmap/mprotect` | `kernel/mm/mmap_syscall.c`、`kernel/mm/vma.c` |
| 文件系统 | `mkdir/unlink/rmdir/rename/stat/lstat/symlink/link/readlink/sync/mount/umount/chdir/getcwd` | `kernel/syscall/sys_file.c`（壳）、`kernel/syscall/sys_misc.c`（mount/umount）、`kernel/fs/vfs/vfs_syscall.c` + 根 fs 的 `fs_ops` |
| 时间 | `nanosleep/gettimeofday` | `kernel/sched/sleep.c`、`kernel/syscall/sys.c`、`kernel/rtc.c` |
| IPC | `pipe/shm_open/shm_unlink`（驱动通道走 `/dev/dipc-*`） | `kernel/fs/pipe.c`、`kernel/ipc/shm.c`、`kernel/ipc/dipc.c` |
| 图形 | `ioctl(/dev/fb0)`：`FBIO_INFO/CLEAR/FILL/CHAR/PUTS/FLIP` | `kernel/fs/vfs/vfs_syscall.c`、`kernel/drivers/framebuffer/framebuffer.c` |
| 输入 | `open/read/write/ioctl(/dev/kbd0,mouse0,input0,ps2-*)` | `kernel/fs/vfs/vfs_syscall.c`、`kernel/drivers/` |
| 系统 | `uname/reboot/shutdown/arch_prctl` | `kernel/syscall/sys.c`、`kernel/syscall/sys_misc.c`、`arch/x86_64/acpi/acpi.c` |
| 凭据 / 权限 | `getuid..setresgid/getgroups/setgroups/umask`(50..63)、`chmod/fchmod/chown/fchown/lchown/access/fstat/openat/faccessat`(64..72) | `kernel/syscall/sys_cred.c`、`kernel/syscall/sys_file.c`（文件权限壳）、`kernel/cred.c`（三元组与 `cred_perm`）、`kernel/fs/vfs/vfs_syscall.c`（包装）、`kernel/fs/vfs/vfs.c`（属主/sticky/创建 mode） |

`kernel/syscall/` 内部的分工：`syscall.c` 只留表与分发（外加 ktest 探针），`sys_file.c`/`sys_proc.c`/`sys_cred.c`/`sys_misc.c` 按家族放 `h_*` 壳，`sys.c` 放 `uname/gettimeofday/ps` 与 reboot/shutdown 一族；跨文件共用的小工具（`cap_gate`、`path_syscall`、`path2_syscall`）声明在 `include/internal/syscall_internal.h`。

**`h_*` 壳归谁**：没有独立子系统归属的调用（文件/进程/凭据/杂项）把壳放 `kernel/syscall/`；有明确子系统的（`h_brk/h_mmap/h_munmap/h_mprotect` 在 `kernel/mm/mmap_syscall.c`，`h_kill` 在 `kernel/sched/signal.c`）壳跟着实现走。`sys_*` 实现一律留在子系统里，`syscall/` 不 include 任何 `*_internal.h`。

## 5.6 加一个 syscall 的步骤

1. 在 `arch/lnxrm_syscalls.def` 末尾追加一行（编号、名字、入口、门）。
2. 在对应子系统实现 `long sys_xxx(...)`；参数已由分发层从 trap frame 取出。
3. 在 `kernel/syscall/syscall.c` 的表里确认新入口被 `.def` 展开（通常不用手写）。
4. 用户态在 `userland/lib/ulib.c`/`ulib.h` 加包装（如果需要）。
5. 在 `userland/bin/systest.c` 加 `tag=value` 检查，并在 `scripts/smoke_test.py` 的 `SYSTEST_TAGS` 里加一条判据。
6. 跑 `make smoke`：boot 阶段会验证编号连续/门行为，shell 阶段验证实调用。

**编号不重排**（`/dev` 抽象那一次压紧除外）；如果新 syscall 需要新结构体，先加 `_Static_assert` 再写实现。

## 5.7 swapgs 与 TLS（入口/出口必须成对）

- 入口：`syscall` 与每个 ISR 桩用帧里的 `cs & 3` 判断是否来自 ring 3，是则 `swapgs`。
- 出口：在 `iretq/sysretq` 前换回；中间任何 `this_cpu_data()` 都依赖内核 GS。
- TLS 用 FS：`arch_prctl(ARCH_SET_FS/GET_FS)` 直接读写 `IA32_FS_BASE`；用户 GS 存 `IA32_KERNEL_GS_BASE`（swapgs 的影子），`switch_to` 按任务保存/恢复。
- `fork` 继承两段；`execve` 两段清零；首次进 ring 3 由 `glue_first` 装好。

## 5.8 阅读顺序

`arch/x86_64/boot/entry64.S:entry_SYSCALL_64` → `kernel/syscall/syscall.c:syscall_do` → `sysents[]` 的一行 → 对应 `sys_xxx` 实现 → `arch/lnxrm_syscalls.def`。

## 5.9 维护提示

- 加/删 syscall **不需要改本文**，除非分类表需要新类别；全表在 `.def`。
- 门/ABI 结构变化时改 5.4/5.2 与 §10。
- 具体 errno 数值、编号不抄；写"见 `lnxrm_abi.h`"。
