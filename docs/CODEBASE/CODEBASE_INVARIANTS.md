# §10 关键不变式：改代码前逐条对

> 这些是跨子系统的硬规则。每条都写明"为什么"和"哪里盯着"；破坏它们的行为通常在单核测试里看不出来，在多核/真机/重启后才炸。

## 10.1 ABI 与系统调用

- **`include/abi/lnxrm_syscalls.def` 是编号唯一来源，只追加不重排。** 编号是 ABI；未知编号回 `-ENOSYS`。唯一例外是 `/dev` 抽象（2026-12-06）退役 23 个私有号后的一次性压紧：现为 `0..47`（`ioctl=47`），之后恢复只追加。盯着：`lnxrm_abi.h` 的编译期断言。
- **参数是 Linux 六寄存器 `rdi/rsi/rdx/r10/r8/r9`。** `syscall` 门、`int 0x80` 门、用户态 stub、signal restorer 必须同改；第 4 参是 `r10`，不是 `rcx`。
- **ABI 结构体改字段 = 用户态全量重编。** 每个结构体都有 `_Static_assert` 锁布局。
- **门顺序：先能力门，后 `fb_owner_gate`。** 拒绝一律 `-EACCES` 且打印回执。

## 10.2 启动与地址布局

- **`console_init → gdt_init → GS → idt_init` 必须是头四步。** IDT 就位前的异常 = 三重故障，无痕复位。
- **`kernel.ld` / `entry64.S` / `vmm.c` 三处页表与段布局手工同步。** 改一处必须改另两处；W^X 跟着段边界符号走。
- **新地址空间只复制除用户槽外的 PML4 项。** 槽 0/511 永远共享；只有 `pml4` 不同才切 CR3；idle 用 `master_pml4_phys()`。
- **固定虚拟窗与 `pmm_reserve` 必须成对。** 双缓冲窗按整窗算；漏登记 = buddy 二次分配 = 随机踩内存。

## 10.3 内存与缺页

- **释放已映射用户帧：先 `vmm_unmap_user`，再 `pmm_free`。** 反了就是同一帧还两次。
- **`PG_COW` 只与清 `PG_W` 成对出现。** `!W !COW` 的写保护必须落 SIGSEGV；撤写要把 `PG_COW` 一起清。
- **COW 破环顺序：先复制 → 再换 PTE → 最后放旧帧。** `user_ptr_writable` 是唯一写用户内存的门。
- **`PG_W ⇒ 帧引用计数 == 1`。** 共享帧授予写时标 COW，推迟到第一次写才复制。
- **#PF 的 `err` 逐位认。** demand 先按 VMA prot 拒绝再补帧；`stack_grow` 拒取指位；`cow_fault` 只认写位。
- **mmap 窗、brk 上限、栈、守护区两两不相交。** `STACK_GROW_WINDOW == STACK_GUARD` 有静态断言；守护区永不映射。
- **`kmalloc` 返回 `NULL` 必须检查。** 只有启动期不可恢复路径能用 `kmalloc_or_panic`。
- **回收只碰"已经没人引用"的内存。** 堆页要求整页 chunk 全在空闲链上（`kheap_trim`）；文件页要求 `pmm_refcount(pa) == 1`（只剩缓存自己）。缺页失败时先 `mm_reclaim()` 重试一次，仍失败才 OOM。
- **OOM killer 只在用户缺页取不到帧时触发。** 能回答 `ENOMEM`/`NULL` 的失败照旧回答；一次短缺只杀一个。

## 10.4 进程、调度与信号

- **父链接是 `(pid, generation)`，不是指针。** 槽位复用后不能认错人。
- **`fork`/`execve` 失败必须回滚。** 地址空间、fd、配额都要恢复到进入前。
- **`exec_commit` 先发布新 PML4，再销毁旧地址空间。**
- **共享资源只由最后一个 `*_put` 销毁。** `sys_exit` 只递减 kernel/mm/files/fs/sig 的引用，销毁在 reap 或无主 corpse 回收；线程组死一个线程不等于拆地址空间。
- **`execve` 在共享地址空间上必须拒绝。** `mm->refcnt > 1` 返回 `EAGAIN`——换根会踩掉兄弟线程正在跑的地址空间。
- **同步故障精确投递，异步信号交给组。** 同步用 `send_signal(current, sig)`；`kill` 走 `send_signal_group`，全组屏蔽时挂 `sighand->pending`，由 `do_signal_check` 原子领取。
- **futex 等待节点属于 task，退出先摘。** `sys_exit` 先 `futex_cleanup` 再放槽位；唤醒在桶锁外做。
- **futex 等待必须把 `sleep_until` 置 `~0ULL`（无期限）。** 否则 `sched_tick` 的 `jiffies >= sleep_until` 每个 tick 假唤醒全部等待者：WAKE(1) 退化成广播，REQUEUE 变成与定时器赛跑。盯着：`futex_wait` 与 pipe/input 用同一个"永不"值。
- **`cpu_id == -1` 是"已离开 CPU"的唯一凭据，由切入侧 `switch_finish()` 发布。** `switch_to` 在 `swtch` 前只写 `switch_prev`；释放内核栈（`kstack_free_off_cpu`）与无主 corpse 回收都必须等 `cpu_id == -1`——提前清会让回收方释放仍在 `swtch`/`sys_exit` 里使用的栈（实测 #DF，rsp 落在已回收栈上）。
- **CLEARTID 先清零再唤醒。** `sys_exit` 清零 `clear_child_tid` 后调 `futex_wake_word()`；等待者若在这之前重读就会拿到 `EAGAIN`，之后才睡就会被这次唤醒接住，两条路都不漏。
- **运行队列尾插 FIFO/RR。** `enqueue_on` 追尾、`pick_next` 取头且在 `runq_lock` 内；重排 current 走 `runqueue_add_local()`。
- **`sched_wake_task` 不得持 `runq_lock` 调 `runqueue_add`。** 唤醒一律锁外。
- **信号只在 iretq 前的 ring-3 守卫处投递，一次一帧。** `current->tf` 只发布 ring-3 帧；restorer 页是唯一 `exec=true` 的用户页。
- **启动构造函数由 ld.so 在返回程序入口前运行。** 依赖先、`DT_INIT` 先于 `DT_INIT_ARRAY` 正序；`dlclose` 反序（依赖者先、`FINI_ARRAY` 逆序后 `DT_FINI`）。crt0 只负责 `main`，不碰构造/析构。
- **dlopen 映射的 BSS 尾必须显式清零。** 最后一页仍是文件映射，`p_filesz` 之后可能是节头/节名；"越过 EOF 读零"只覆盖尾页整页在 EOF 之后的情况。
- **改 `struct task` 必须全量重编。** `cpu_info` 按值内嵌 `runq_head`。

## 10.5 文件系统与块层

- **`blk_io_read/write` 是唯一调 `dev->read/write` 的地方。** 驱动只在 `blk_drain_locked()` 持该设备 `io_lock` 时执行；分区嵌套"分区 → 父盘"。
- **FAT 区永不进块缓存；ext2 块层直走 `blk_io_*`，一块一请求。** 一个扇区只走一条读写路。
- **路径路由只认最长前缀 + 组件边界；`ops`/`priv` 成对取自它。** `vfs_umount` 只改命名空间，不 free priv；`/` 不可被覆盖或弹出。
- **`vfs_close_file` 只减真有的引用。** `blk_register` 满槽大声拒绝且表不变。
- **ext2 是 `e2fsck -n` 的。** 位图/描述符/超级块三处计数同一次改；目录 `rec_len` 链恒落块尾；每个变更回调以 `ext2_finish()` 收尾（失败路径也走）。
- **链接名与 inode 计数同生共死。** 硬链接的 `i_links_count` 必须等于指向该 inode 的目录项数（目录另计 "." 与子目录的 ".."）；软链接是独立 inode（`S_IFLNK`、`FT_SYMLINK`），fast/slow 两种形态的 `i_blocks` 必须与 `i_size` 相符。
- **路径解析的唯一入口是 `ext2_walk()`。** 任何新的按路径操作都必须经过它（或 `ext2_split_path` + `ext2_resolve_dir`），否则路径中间/末尾的软链接语义会分叉；`lookup_nofollow` 是唯一的"最后一项不跟随"出口。
- **FAT journal 的 COMMIT 是唯一提交点。** apply 失败必须保留 COMMIT；失败路径也必须 commit。
- **shm 两条线一扇门。** 表项 file 引用只由 `shm_unlink` 放；`close_node` 恒在其后并无条件释放；`shm_unlink` 锁内摘表 → 解锁 → close。
- **dipc 同一扇门。** `dipc_destroy` 只摘表 + 解锁后放引用；`dipc_close_node` 先 `pmm_free(ring_pa)` 再 `kfree`；wake 恒在锁外且先取 `next`；`EFAULT` 不消耗数据。

## 10.6 锁与中断

- **自旋锁默认 irqsave。** 唯一例外 `spin_lock_irqon` 只给 `fat_fs_lock`/`ext2_fs_lock`：它们永不进中断路径。
- **只有变更 `fs_ops` 持 FS 锁；只读回调不取。** 锁序：变更 `FS 锁 → cache_lock → io_lock`；只读只有 `cache_lock → io_lock`。
- **`cache_lock` 不跨 `blk_io_*`。** `busy` 槽不可被 victim/purge 选中。
- **tick 不在 IRQ 里做 I/O。** 只置 `sync_armed`，由 idle 的 `blk_cache_kick()` 执行。
- **EOI 在 handler 之前写；IPI 向量必须显式覆盖 catch-all。**
- **AP 的 `ready` 必须先于任何控制台输出；trampoline 传 `ap_main` 的虚拟地址。**
- **`swapgs` 入口/出口必须成对。** 新增 ISR 桩照抄 `SWAPGS_IN/OUT`。
- **`kbd_decode_init`/`mouse_decode_init` 排在 ktest 之后。** 通道容量是固定表，预建会把测试用满。

## 10.7 驱动与显示

- **AHCI 写以 `0xE7` FLUSH 收尾；flush 失败不改写的结果。** 完成判定先 `IS_TFES` 后 `PxTFD.ERR`。
- **PS/2 的 0x60 读取必须在锁内；IRQ 只做字节泵。** 设备协议归 `.km`，内核保留 fallback。
- **解码器单源：`include/abi/ps2-*.h`。** 内核与模块各持自己的状态，不共享可变位。
- **`init` 是 `/mod` 唯一发现者与 reaper。** 成功路径静默，失败逐条打印，pid 1 不因模块失败退出。
- **`/mod` 文件名必须带 `.km`，安装只做 `basename` 搬运。** 后缀由链接期 `MOD_ELFS` 加。
- **双缓冲呈现只拷脏区域、先写后标。** 逐行拷贝持 `console_out_lock`，拷贝尾 `mfence`；绕过 `fb_store_px` 的写自己补标。
- **画屏归属释放只在 `sys_exit` 一处。**

## 10.8 维护

- 新增规则时写进本节，并注明"哪里盯着"（静态断言/ktest/编译期检查）。
- 规则变化才改本节；实现重构不改。
- 违反规则的修复过程进 `GAP_ANALYSIS_DONE.md`，不要在本节写历史。
