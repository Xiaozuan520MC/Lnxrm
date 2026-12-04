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

1. 在 `ktest/t_<主题>.c` 里写 `static void test_xxx(void)`。
2. 用 `K_EXPECT*` 记录预期；只有"后面继续没有意义"时才 `K_ASSERT`。
3. 文件末尾 `KTEST("<suite>", KTEST_<stage>, test_xxx);` 注册。源文件是自动发现的，不用改 Makefile。
4. 需要伪造块设备时用 `ktest/kblk.c`；需要伪造 ext2/FAT 卷时看 `t_ext2.c`/`t_fs.c` 的 `env_open/env_close` 模式。

**写用例的硬规则**：

- **LATE 阶段不能阻塞**：LAPIC timer 在该阶段之前可能还没起，`schedule()` 会挂死 boot。需要等待链的用例用假任务直接驱动（参照 `t_pipe.c`/`t_dipc.c`）。
- **拿到的资源必须自己还**：fork 的卷、`kmalloc` 的缓冲、页表；LATE 用例避免 `K_ASSERT` 早退导致泄漏，像 `t_ext2.c` 那样用 `goto done` 统一清理。
- **没有硬件就 `ktest_skip`**：AHCI/帧缓冲等用例在机型不支持时跳过，不要假装通过。
- **写完自己跑一次**：`make smoke` 的 boot 阶段会打印每个 case；失败行带文件与行号。

## 9.3 systest：ring 3 的全量自检

- `userland/bin/systest.c` 按 syscall 分节，覆盖 read/write/open/close、fork/exec/wait、信号、权限、mmap/mprotect/munmap、pipe/shm/dipc、stat/gettimeofday、TLS/arch_prctl 等。
- 输出是 `tag=value` 的稳定格式，smoke 用 `SYSTEST_TAGS` 逐条匹配；最后一行 `systest.done=1` 表示跑完。
- 加检查时：先在 systest 里打印新 tag，再到 `scripts/smoke_test.py` 的 `SYSTEST_TAGS` 里加一条 `(说明, br"tag=期望")`。**不要**把程序名写进判据；判据只认输出。

## 9.4 smoke：唯一入口

`make smoke` 的固定顺序：

1. **host 构建脚本单测**：`scripts/bzimage.py` 的 `check`/`patch` 单元测试。
2. **toolchain/build/artifacts**：必需工具、构建、静态产物检查（bzImage 头、ELF 形态、`e2fsck -n`、镜像内文件）。
3. **默认档**：QEMU 无头启动，按序等串口 marker；驱动 shell 跑 `ls/cat/relro/s4test/dltest` 与 `systest`。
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
