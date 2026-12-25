# lnxrm 代码库导读

> 目标：读完这组文档，你能在仓库里找到任意一条执行路径的起点，并理解它为什么这样写。
>
> **维护契约：代码是唯一事实来源。** 文档只写职责、代码地图、执行路径、设计约束和阅读顺序；行号、常量值、ABI 编号、测试数量、历史战报一律不抄。改代码时，只有"职责/接口/约束"真的变了才需要动文档。

## 1. 先看哪里

| 你想做的事 | 从这里开始 |
|---|---|
| 把系统跑起来 | `../BUILD/BUILD.md` |
| 认目录、认产物 | `CODEBASE/CODEBASE_OVERVIEW.md`（§1） |
| 理解开机到 shell | `CODEBASE/CODEBASE_BOOT.md`（§2） |
| 理解一次缺页 / 内存分配 | `CODEBASE/CODEBASE_MEMORY.md`（§3） |
| 理解进程、fork/exec、调度 | `CODEBASE/CODEBASE_PROC.md`（§4） |
| 理解一次系统调用 | `CODEBASE/CODEBASE_SYSCALL.md`（§5） |
| 理解一次文件读写 | `CODEBASE/CODEBASE_FS.md`（§6） |
| 理解中断、驱动、AP 拉起 | `CODEBASE/CODEBASE_DRIVERS.md`（§7）、`CODEBASE/CODEBASE_SMP.md`（§8） |
| 跑/加测试 | `CODEBASE/CODEBASE_SELFTEST.md`（§9） |
| 改代码前对清单 | `CODEBASE/CODEBASE_INVARIANTS.md`（§10） |

## 2. 五条主线（按调用链读代码）

| 主线 | 入口 | 顺着读 |
|---|---|---|
| 启动 | `arch/x86_64/boot/setup.asm` / `arch/x86_64/boot/decompress_head.S` → `kernel/main.c:start_kernel` | `CODEBASE_BOOT.md` 的 `start_kernel` 顺序表 |
| 系统调用 | `arch/x86_64/boot/entry64.S:entry_SYSCALL_64` → `kernel/syscall/syscall.c:syscall_do` | `CODEBASE_SYSCALL.md` 的"两道门→分发" |
| 缺页 | `kernel/mm/pagefault.c:page_fault_try_fix` | `CODEBASE_MEMORY.md` 的四步分发 |
| 文件读 | `sys_read` → `vfs_read_file` → `fs_ops->read` | `CODEBASE_FS.md` 的 VFS 分层 |
| 进程创建 | `sys_fork` / `sys_execve` → `kernel/sched/{fork,exec}.c` | `CODEBASE_PROC.md` 的生命周期 |

## 3. 文档地图

| 文档 | 回答的问题 | 刻意不写 |
|---|---|---|
| §1 总览 | 目录、产物、构建链、常量住在哪 | 具体常量值 |
| §2 启动 | 从 bootloader 到 `idle_loop` 的每一段 | 每次改动的日期 |
| §3 内存 | 物理页怎么来、虚拟地址怎么建、缺页怎么补 | 页表项的具体数值 |
| §4 进程 | task 槽、fork/exec/exit、调度、信号、凭据 | 任务数量、槽位编号 |
| §5 系统调用 | 两道门、分发、ABI、加一个 syscall 的步骤 | 逐项 syscall 总表（在 `.def`） |
| §6 文件系统 | VFS 分层、ext2/FAT、journal、pipe/shm/dipc | 文件系统容量、inode 数 |
| §7 驱动 | 串口/控制台、PS/2、AHCI、帧缓冲 | 端口号大全 |
| §8 SMP | ACPI、AP 拉起、APIC、锁、中断 | 锁的数量、超时毫秒数 |
| §9 自测 | ktest/smoke 的框架与加测试的方法 | 测试计数（实测值在日志里） |
| §10 不变式 | 改代码前必须逐条确认的硬规则 | 实现细节 |

## 4. 维护契约（重要）

1. **值不抄**：常量、编号、容量、测试数、日期都不写进正文；需要时写"见 `include/...`"或"实测见 `build/smoke/serial.log`"。
2. **接口表只写一次**：文件/函数职责写在对应文档的"代码地图"里，其他文档只链接，不重复。
3. **行为变化改一处**：执行路径变了改对应小节的"调用链"；约束变了改 §10；纯重构不改文档。
4. **历史进别处**：修 bug 的来龙去脉写 `GAP_ANALYSIS_DONE.md`，本文档不写"2026-xx-xx 修了……"。
5. **代码引用用符号**：写 `函数名`/`文件名`，不写行号；行号会腐烂，符号不会。

---

子系统文档从 `CODEBASE/CODEBASE_OVERVIEW.md` 开始按 §1–§10 顺序读；每篇末尾的"阅读顺序"给出该子系统最短的代码路线。
