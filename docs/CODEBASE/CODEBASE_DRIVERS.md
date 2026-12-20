# §7 驱动：控制台、PS/2、AHCI 与帧缓冲

> 本文回答：字符输出怎么走、键鼠为什么一半在 ring0 一半在 `.km`、磁盘请求怎么发、帧缓冲怎么呈现。端口号/超时/环大小见 `kernel/drivers/` 与 `include/uapi/`，这里不抄。

## 7.1 代码地图

| 文件 | 职责 | 关键入口 |
|---|---|---|
| `kernel/drivers/uart.c` | 16550 串口、控制台输入 | `lnxrm_uart_init`、`lnxrm_uart_putc`、`lnxrm_uart_irq_enable` |
| `kernel/print.c` | `kprintf/kvprintf`、`console_putc`、控制台锁、panic 呈现 | `kprintf`、`kvprintf`、`console_putc`、`panic` |
| `kernel/klog.c` | 日志等级、崩溃环、dump | `klog_setlevel`、`klog_dump` |
| `kernel/backtrace.c` | 帧指针回溯 | `backtrace` |
| `kernel/drivers/ps2-bus.c` | i8042 总线代理、claim/释放、IRQ 路由 | `ps2_irq_pump`、`ps2_take_byte_locked`、`ps2_init_role` |
| `kernel/drivers/ps2-keyboard.c` | 键盘解码与内核 fallback | `kbd_process_sc`、`kbd_decode_init`、`kbd_sink` |
| `kernel/drivers/ps2-mouse.c` | 鼠标重组与 fallback | `ms_feed_byte`、`mouse_decode_init`、`mouse_sink` |
| `kernel/drivers/ahci/ahci.c` | AHCI 控制器、端口分配/探测/发布 | `ahci_init`、`ahciPortBringup`、`ahciPortPublish` |
| `kernel/drivers/ahci/ahci_cmd.c` | FIS/命令提交、DMA、端口探测步骤、blkdev 读写 | `issueCmd`、`ahciProbePort`、`ahciBlkRead/Write` |
| `kernel/drivers/ahci/ahci_irq.c` | 完成中断与 IOAPIC 路由 | `ahciIsr`、`ahciRouteIrq` |
| `kernel/drivers/framebuffer/framebuffer.c` | 帧缓冲、双缓冲、呈现时钟、归属 | `fb_init`、`fb_flip`、`fb_store_px`、`fb_disown` |
| `kernel/drivers/framebuffer/fb_console.c` | 文本控制台：ANSI、滚动、光标 | `fb_console_init/putc`、`fb_console_get` |
| `kernel/drivers/framebuffer/fb_ioctl.c` | `/dev/fb0` 的绘制门与 `FBIO_*` 请求 | `fb_dev_ioctl`、`fb_dev_mmap` |
| `kernel/drivers/input_event.c` | 统一输入队列 | `input_push*`、`input_pop`、`input_event_wait` |
| `kernel/drivers/pci.c` | PCI 配置空间扫描 | `pci_scan` |

## 7.2 控制台与日志

- `console_putc` 是唯一输出扇出点：帧缓冲 → VGA → 串口 → 环形缓冲。任何新输出通道接在这里，不要各自直接写端口。
- `kprintf` 持 `console_out_lock`（irqsave）；日志等级只过滤控制台，**崩溃环始终记录**。
- `panic` 的顺序：`LOG_ERR` 消息 → 崩溃环 tail → `backtrace` → `fb_flip_unlocked` → `cli;hlt`。panic 路径的锁一律 trylock，拿不到就丢，绝不为了锁到不了 `hlt`。
- 串口是 smoke 的主观察面：早期启动标记、ktest、shell 都走它。

## 7.3 PS/2：为什么一半在 ring0、一半在 `.km`

硬约束：i8042 只有 1 字节输出缓冲（OBF），IRQ 到来后必须立刻读走，否则控制器会丢/覆盖。因此：

- **ring0 保留**：IRQ1/IRQ12 的字节泵、0x60/0x64 端口读写、claim/释放的仲裁。
- **`.km` 拥有**：设备初始化命令序列（`0xF6/0xF3/0xF4`、鼠标 `0xFF`、IntelliMouse 探测、键盘 LED `0xED`）与解码。
- **syscall 60–65** 是 `.km` 与 ring0 之间的代理：`claim/release/cmd/write/read/irq`。全部 `GATE_ADMIN`；非 owner `EACCES`；进程退出自动 release。
- **没有模块也能用**：无 owner 时 IRQ 走内核 fallback 解码；owner 出现后字节转投 `dipc` 通道；owner 退出后下一个字节自动交还 fallback。
- 两个角色同一时刻只有一个能跑初始化序列；另一个 `EAGAIN` 重试。所有 0x60 读取统一走锁内 `ps2_take_byte_locked`，避免 OBF 双读。

**阅读顺序**：`ps2_irq_pump` → `ps2_take_byte_locked` → `ps2_init_role` → `kbd_process_sc`/`ms_feed_byte`。

## 7.4 键盘与鼠标

- 解码器是**单源**：状态机与表在 `include/uapi/ps2-keyboard.h`/`ps2-mouse.h`，内核与 `.km` 各持自己的状态结构（模块的 shift/caps 不能反手清内核的位）。
- 键盘：扫描码 → ASCII + `KEYCODE` 事件（Linux 键号、0/1/2 释放/按下/连发、完整修饰位）；E1 Pause 前缀吞掉后两字节。
- 鼠标：3/4 字节包由 `lnxrm_mouse_decode` 重组；`dy = -dy` 是坐标系转换；`ms_feed_byte` 与模块解码逐字节等价。
- 统一队列：`KEY/REL/BTN/WHEEL/KEYCODE` 合成一条流，`input_info` 的计数按类型分列；`input_wait` 支持超时/EINTR。
- `kbd_inject` 直接推 ASCII，不进解码器；`kbd_sink`/`mouse_sink` 接收模块回传的已解码结果。

## 7.5 ring3 驱动模块

- `userland/mod/ps2-keyboard.c`、`ps2-mouse.c` 是 `-pie` 的 ET_DYN，只因住在 `/mod` 才是模块；init 扫目录、`fork+execve` 各自拉起。
- 模块通过 `/dev/dipc-kbd`、`/dev/dipc-mouse`（`open/read/write`，底层是同一对通道的 backing file）取原始字节，跑与内核相同的解码器，再把结果写回同一个描述符交给 sink。
- 成功路径不打印；失败只在拿不到通道时打印。模块被 kill 不会留下半初始化的控制器（`sys_exit` 自动 release）。
- 模块的发现规则：`/mod` 目录 + `.km` 后缀（大小写不敏感）；名字由链接期决定，安装原样搬运。

## 7.6 AHCI

```
pci_scan → 映射 ABAR → 复位控制器 → 逐端口探测 → blk_register
请求：blk_io_read/write → 设备 io_lock → FIFO → ahciBlkRead/Write
完成：中断（首选）或轮询超时兜底；先查 IS_TFES，再查 PxTFD.ERR
```

- 多盘：每个端口注册一个 `blkdev`；分区再注册子设备。**驱动没有全局锁**，跨盘并行由每设备 `io_lock` 保证。
- 写请求收尾发 `0xE7 FLUSH CACHE`；flush 失败只打印，不把已完成的写改成失败。
- 端口探测失败走统一释放路径 `ahciPortRelease`，不留半初始化端口。
- `make run`/`smoke` 默认 q35（ICH9 AHCI）；i440fx 没有 AHCI，不再支持挂根。

## 7.7 帧缓冲

- `fb_init` 映射 LFB，建立后缓冲；`fb_ptr` 指后缓冲，`fb_flip` 只把脏区域拷到前台。
- 逐行拷贝全程持 `console_out_lock` 防撕裂，拷贝尾 `mfence`；绕过 `fb_store_px` 的写必须自己补脏标记。
- 呈现节流：首 tick 前按写批次边界 present，之后 BSP 每若干 tick 一次；批次门随后永久关闭。
- 写合并：`fb_memtype_program` 每 CPU 配一次 PAT WC/MTRR；固件覆盖则退回 UC。
- 缓存属性只属于前端。后台面是 `pmm_alloc` 的普通 WB RAM，ring3 经 `/dev/fb0` mmap 的就是它：**不要加 PCD**——同一物理帧的多个可缓存映射由硬件保持一致，不存在"CPU 读到缓存里的旧像素"；加 PCD 只会让每次写像素都绕过缓存。`wbinvd` 是全系统缓存刷新，单次成本远大于一帧拷贝，**不进 `fb_flip` 路径**。需要缓存属性的是 LFB（`FB_VMA`），由 `fb_memtype_program` 定 WC/PAT（固件覆盖则 UC），呈现拷贝尾部已有 `mfence` 兜底。
- 归属：`fb_owner` 用 CAS 抢占；拒绝时打印持有者；释放只在 `sys_exit`。

## 7.8 改代码前必须记住

1. 新输出通道接 `console_putc`，不要直接写 UART/VGA。
2. PS/2 的 0x60 读取必须在锁内；IRQ 里不能做会睡眠的事。
3. 模块只通过 60–65 碰硬件；ring0 不替它做设备协议。
4. AHCI 完成判定先 `IS_TFES` 后 `PxTFD.ERR`；释放路径唯一。
5. 帧缓冲的"画"和"看"是两块内存；呈现只在 `fb_flip`。

## 7.9 阅读顺序

**控制台**：`console_putc` → `kvprintf` → `panic` → `klog_dump` → `backtrace`。
**PS/2**：`ps2_irq_pump` → `kbd_process_sc`/`ms_feed_byte` → 模块侧 `dipc_recv` → `dipc_send`。
**磁盘**：`ahci_init` → `ahciBlkWrite` → `blk_io_write`。
**显示**：`fb_init` → `fb_store_px` → `fb_flip`。

## 7.10 维护提示

- 端口/寄存器细节写在驱动头注释里，本文只写流向与约束。
- 设备协议下沉/上移时改 7.3/7.5，并同步 §10。
- 真机差异（q35 vs i440fx、GRUB 版本）进 `../BUILD/ERROR.md` 或 `GAP_ANALYSIS_DONE.md`。
