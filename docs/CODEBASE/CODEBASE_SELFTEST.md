# §9 自测：ktest、systest 与 smoke

> 本文回答：测试分几层、每层证明什么、怎么加一个用例、失败时看哪里。**测试数量不在文档里**——实测值以 `build/smoke/serial.log` 与 ktest 汇总行为准。

## 9.1 三层测试

| 层 | 跑在哪 | 证明什么 | 入口 |
|---|---|---|---|
| ktest | 内核里（`KTEST=1`） | 内部函数、数据结构、锁、错误路径 | `make smoke` 自动带 `KTEST=1` |
| systest | 用户态（`/bin/systest`） | syscall ABI、权限、信号、mmap、管道等从 ring 3 才能证明的行为 | 由 smoke 的 shell 阶段驱动 |
| smoke | 宿主 + QEMU | 构建链、启动、真实 shell、文件系统、矩阵机型 | `make smoke`（唯一测试入口） |

## 9.2 ktest：内核内自测

**框架**（`ktest/ktest.c`）：

- `KTEST(suite, stage, fn)` 把一个静态函数注册到某个套件/阶段。
- 三个阶段：`KTEST_EARLY`（CPU/启动前）、`KTEST_MM`（内存子系统之后）、`KTEST_LATE`（文件系统/驱动挂好之后）。阶段顺序就是依赖顺序，注册在错误的阶段会看到未初始化的世界。
- 断言：`K_ASSERT`（失败即停本用例）、`K_EXPECT`（记录并继续）、`K_ASSERT_EQ`/`K_EXPECT_EQ`、`ktest_skip(reason)`。
- 汇总：`ktest_summary()` 打印 `cases/checks/failed/skipped`；smoke 把 `0 failed` 与 `selftest PASS` 当红线。
- 可用命令行筛选（`ktest_parse_cmdline`）只跑某个 suite，调试时用；smoke 不依赖它。

**加一个用例**：

1. 在 `ktest/<drivers|fs|ipc|mm|sched|lib>/t_<主题>.c` 里写 `static void test_xxx(void)`。
2. 用 `K_EXPECT*` 记录预期；只有"后面继续没有意义"时才 `K_ASSERT`。
3. 文件末尾 `KTEST("<suite>", KTEST_<stage>, test_xxx);` 注册。源文件是自动发现的，不用改 Makefile。
4. 需要伪造块设备时用 `ktest/kblk.c`；需要伪造 ext2/FAT 卷时看 `t_ext2.c`/`t_fs.c` 的 `env_open/env_close` 模式。

**写用例的硬规则**：

- **LATE 阶段不能阻塞**：LAPIC timer 在该阶段之前可能还没起，`schedule()` 会挂死 boot。需要等待链的用例用假任务直接驱动（参照 `t_pipe.c`/`t_dipc.c`）。
- **拿到的资源必须自己还**：fork 的卷、`kmalloc` 的缓冲、页表；LATE 用例避免 `K_ASSERT` 早退导致泄漏，像 `t_ext2.c` 那样用 `goto done` 统一清理。
- **比较 buddy 总数要带上堆缓存**：`kmalloc` 的 bin 见底时会从 buddy 拉一整页，`kfree` 不还页（见 `CODEBASE_MEMORY.md` §3.4）。`pmm_free_bytes()` 前后相等的断言必须写成 `pmm_free_bytes() + kheap_cached_bytes()` 对照基线，再用 `kheap_used_bytes()` 查有没有 chunk 没还；照 `t_dipc.c` 的 `test_dipc_lifecycle` 抄。否则用例自己触发一次扩容就会被记成"泄漏一页"。
- **没有硬件就 `ktest_skip`**：AHCI/帧缓冲等用例在机型不支持时跳过，不要假装通过。
- **写完自己跑一次**：`make smoke` 的 boot 阶段会打印每个 case；失败行带文件与行号。

## 9.3 systest：ring 3 的全量自检

- `/bin/systest` 是**主测试程序**：`userland/bin/systest.c` 是分发与主套件（按 syscall 分节，覆盖 read/write/open/close、fork/clone/exec/wait、信号、权限、mmap/mprotect/munmap、futex（含 REQUEUE）、pipe/shm/dipc、stat/gettimeofday、TLS/arch_prctl 等）；`systest ptest|relro|s4test|dltest` 按 `argv[1]` 选择 `userland/lib/tlib/` 里的测试套件（`t_ptest.c`、`t_relro.c`、`t_s4.c`、`t_dl.c`），不再有独立的 `/bin/ptest`、`/bin/relro`、`/bin/s4test`、`/bin/dltest`。`/bin/whoami`（`userland/bin/whoami.c`）只打印 uid/euid/gid/egid，是权限模型 set-user-ID exec 的唯一观察夹具：`t_perm()` 把它的属主改成 uid 1000、mode 04755，再由 root exec，输出里的 `whoami.euid=1000` 就是 SUID 位被应用的证据。
- 输出是 `tag=value` 的稳定格式，smoke 用 `SYSTEST_TAGS` 逐条匹配；最后一行 `systest.done=1` 表示跑完。
- 加检查时：先在 systest 里打印新 tag，再到 `scripts/smoke_test.py` 的 `SYSTEST_TAGS` 里加一条 `(说明, br"tag=期望")`。**不要**把程序名写进判据；判据只认输出。
- `tlib` 同时放着测试专用库：`pthread.h`（线程层）、`s4lib.c`/`libs4.map`（符号版本与 TLS 夹具）、`dl1lib.c`（dlopen 夹具）、`m2*.c`（M2 构造/依赖/RPATH 夹具）。它们只服务测试，不属于 ulib。
- 线程压测（`t_ptest.c`）：mutex 争用、cond signal/broadcast（broadcast 走 futex REQUEUE）、多轮 create/join，以及**两线程并发 munmap**：两个 worker 共享 mm，用双到达屏障把每轮 `mmap(2 页)→写模式→barrier→munmap` 对齐到同一瞬间，两个 CPU 同时进 `tlb_shootdown_mm`；回读模式抓陈旧 TLB，`ps` 的 mem_kib 前后对比抓 VMA 泄漏。它是行为测试而不是输出测试——丢一次唤醒、REQUEUE 搬错队列、shootdown 死锁或漏刷，对应的 `ptest.*` 会变成 0 或直接挂住。
- 权限矩阵（`t_perm`，在 systest 主套件里）：root 建固定夹具树（0600/0644/0666、0755/0777/01777/0000 目录、umask 022），fork 出的子进程 `setgid(1000)+setuid(1000)` 后逐项验证 open 读写、chmod/chown、unlink（含 sticky）、mkdir、chdir、O_CREAT mode；最后 root exec 一个 04755/uid 1000 的 `/bin/whoami` 验证 SUID 生效。
- `/bin/fsstress`：四个写线程 + 一个读线程并发压同一目录（create→write→回读→unlink），从用户态驱动 ext2 可睡眠 mutex 的 park/handoff 慢路径；`/bin/su` 从 root shell 进入 uid/gid 1000 会话（镜像里的 `/tmp` 是唯一的 01777 目录）。默认档 smoke 跑 root 与 user 两轮 fsstress，并验证 `/` 下创建被拒、`exit` 回 root。
- procfs/sysfs（`ktest/fs/t_proc.c`，KTEST_LATE）：`seq_file` 的小缓冲跨批读取、前向/回退 seek 与 EOF 重复读；kobject 的 add/find/del 与属性文件（`sysfs_ops` 直接驱动）；`/proc/meminfo`、`/proc/stat` 必须含真实字段；不存在的文件/pid 必须 ENOENT；`/proc/sys/kernel/hostname` 经 `write_ctx` 写入后读回，测试结束恢复 `lnxrm`。shell 侧由 smoke 覆盖 `cat /proc/*`、`cat /sys/block/sda/size` 与 hostname 写入。

## 9.4 smoke：唯一入口

`make smoke` 的固定顺序：

1. **host 构建脚本单测**：`scripts/bzimage.py` 的 `check`/`patch` 单元测试。
2. **toolchain/build/artifacts**：必需工具、构建、静态产物检查（bzImage 头、ELF 形态、`e2fsck -n`、镜像内文件）。
3. **默认档**：QEMU 无头启动，按序等串口 marker；驱动 shell 跑 `ls/cat`、`systest`、`systest relro|s4test|dltest|ptest`、fsstress（root 与 user 两轮）。
4. **伪造 ext2**：坏目录记录/越界数据块必须被驱动报告且 shell 仍返回。
5. **矩阵**：q35+KVM（可用时）、128/2048 MiB、双盘、GRUB/ISO，每个 flavour 跑完整 boot + shell + systest；缺宿主能力记 SKIP。

**判据的写法**：

- 有序 marker 用 `BOOT_MARKERS`，全局出现的行用 `LATE_REPORTS`；都要求是"可观察的事实"，不要依赖内部计数器。
- 错误面用负判据：无 `[PANIC]`、无 `[ktest] FAIL`、无 `command not found`、无全 1 容量。
- 设备相关检查允许 SKIP，但必须打印原因并进入最终 verdict。
- 失败轮保留转写：`serial.log`、`serial-<flavour>.log`、`serial-fail-<round>.log`。

## 9.5 失败时看哪里

| 现象 | 先看 |
|---|---|
| boot 没到 shell | `build/smoke/serial.log` 末尾；`[PANIC]`、`[ktest] FAIL`、`#GP/#PF` |
| 某个 flavour 失败 | `build/smoke/serial-<flavour>.log` |
| 文件系统不一致 | `e2fsck -n build/disk.img`；伪造镜像在 `build/smoke/forged.img` |
| 构建/镜像问题 | `../BUILD/ERROR.md` |
| 测试计数变了 | 先看是否新增/删除了用例；不要靠文档里的数字，靠日志 |

## 9.6 维护提示

- 加/删用例**不需要改文档**：数量不写在这里。
- 只有框架语义变了（阶段含义、断言行为、smoke 阶段顺序）才改本文。
- 测试里发现的 bug 与修复过程进 `GAP_ANALYSIS_DONE.md`。
