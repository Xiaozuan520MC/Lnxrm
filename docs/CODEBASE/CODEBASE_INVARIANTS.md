# §10 关键不变式：改代码前逐条对

> 这些是跨子系统的硬规则。每条都写明"为什么"和"哪里盯着"；破坏它们的行为通常在单核测试里看不出来，在多核/真机/重启后才炸。

## 10.1 ABI 与系统调用

- **`arch/lnxrm_syscalls.def` 是编号唯一来源，只追加不重排。** 编号是 ABI；未知编号回 `-ENOSYS`。唯一例外是 `/dev` 抽象（2026-12-06）退役 23 个私有号后的一次性压紧：现为 `0..72`（权限模型块 50..72，`faccessat=72`），之后恢复只追加。盯着：`lnxrm_abi.h` 的编译期断言。
- **参数是 Linux 六寄存器 `rdi/rsi/rdx/r10/r8/r9`。** `syscall` 门、`int 0x80` 门、用户态 stub、signal restorer 必须同改；第 4 参是 `r10`，不是 `rcx`。
- **ABI 结构体改字段 = 用户态全量重编。** 每个结构体都有 `_Static_assert` 锁布局。
- **门顺序：先能力门，后 `fb_owner_gate`，最后 DAC。** 拒绝一律 `-EACCES` 且打印回执。文件权限只有 `cred_perm()` 一个判定点（owner→group→other，root 绕过读写、执行仍需 x 位）；`O_TRUNC` 必须在权限门之后执行，否则被拒绝的 open 会先清空文件。

## 10.2 启动与地址布局

- **`console_init → gdt_init → GS → idt_init` 必须是头四步。** IDT 就位前的异常 = 三重故障，无痕复位。
- **`kernel.ld` / `entry64.S` / `vmm.c` 三处页表与段布局手工同步。** 改一处必须改另两处；W^X 跟着段边界符号走。
- **新地址空间只复制除用户槽外的 PML4 项。** 槽 0/511 永远共享；只有 `pml4` 不同才切 CR3；idle 用 `master_pml4_phys()`。
- **固定虚拟窗与 `pmm_reserve` 必须成对。** 双缓冲窗按整窗算；漏登记 = buddy 二次分配 = 随机踩内存。
- **`sti` 之前不得有可阻塞或长自旋的初始化。** jiffies 只在 BSP 递增，BSP 冻结 = 所有 `sleep_until` 永不唤醒；`sysfs_init()` 放在 `sti` 之后，慢 walk 只延迟 shell，不卡启动。

## 10.3 内存与缺页

- **释放已映射用户帧：先 `vmm_unmap_user`，再 `pmm_free`。** 反了就是同一帧还两次。
- **`PG_COW` 只与清 `PG_W` 成对出现。** `!W !COW` 的写保护必须落 SIGSEGV；撤写要把 `PG_COW` 一起清。
- **COW 破环顺序：先复制 → 再换 PTE → 最后放旧帧。** `user_ptr_writable` 是唯一写用户内存的门。
- **`PG_W ⇒ 帧引用计数 == 1`。** 共享帧授予写时标 COW，推迟到第一次写才复制。
- **#PF 的 `err` 逐位认。** demand 先按 VMA prot 拒绝再补帧；`stack_grow` 拒取指位；`cow_fault` 只认写位。
- **mmap 窗、brk 上限、栈、守护区两两不相交。** `STACK_GROW_WINDOW == STACK_GUARD` 有静态断言；守护区永不映射。
- **取指授权只放宽只读 XD 页。** `#PF` 的 `exec_grant` 仅当叶子为 `P|U|NX`（无 `W`/`COW`/`DEV`）且 `mm->active_cpus` 只有本核时就地清 `NX`；`#PF` 上下文不能 shootdown，跨核情况直接拒绝，W^X 对可写页不变。
- **`kmalloc` 返回 `NULL` 必须检查。** 只有启动期不可恢复路径能用 `kmalloc_or_panic`。
- **回收只碰"已经没人引用"的内存。** 堆页要求整页 chunk 全在空闲链上（`kheap_trim`）；文件页要求 `refcount == 1 + mapcount`、非脏、非回写（只剩缓存自己 + 每个 PTE 一份）。缺页失败时先 `mm_reclaim()` 重试一次，仍失败才 OOM。
- **`#PF` 里绝不撤 PTE。** 它 IF=0，`reclaim_can_unmap()` 只放行无人映射的页；撤映射（`rmap_unmap_page` → `tlb_shootdown_mm`）只在 kswapd/flusher 的任务上下文做。
- **`struct page` 固定 32 B**（`flags/refcount/mapcount/lru_prev/lru_next/mapping/index`），静态断言盯着；`page->mapping` 只由 page cache 或 `#PF` 的匿名记账写入，回收前必须"有主"。
- **`address_space` 的生命周期按绑定的 vnode 计。** 每个持有 `vnode->pc_as` 的节点一份引用，最后一个 close 才摘链、清页、`kfree`；`pagecache_drop_file()` 必须在 `ops->close()` 之前（后者释放 vnode）。
- **直接回收只在 `reclaim_threads_start()` 之后生效。** 引导期缺页不得触发回收，`mm_reclaim_active()` 是那道门。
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
- **运行队列尾插 FIFO/RR。** `enqueue_on` 追尾、`pick_next` 取头且在**该 CPU 自己的 `rq_lock`** 内（同时摘链并发布 `cpu_id`/`rq_cpu=-1`）；重排 current 走 `runqueue_add_local()`。
- **唤醒仍在 CPU 上的睡眠者只能置状态，不能入队。** 从 `state = T_SLEEPING` 到 `swtch()` 之间任务仍占着内核栈（`cpu_id != -1`）；`runqueue_add` 见到这种任务直接返回，由切入侧 `switch_finish()` 在本地队列锁内把 `T_RUNNABLE` 且未排队的任务补入。两边用一对全屏障 + `cpu_id` 的 release 存储串行（store-buffer 形状：只靠普通读写会两边都读到旧值而丢唤醒）。`runqueue_add_local` 不受此限——它服务的正是正在切出的 current。
- **`sched_wake_task` 不得持生产者锁调 `runqueue_add`。** 取的是目标 CPU 的 `rq_lock`，唤醒一律锁外。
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
- **合成文件系统的 per-open 状态只走 `open_node/read_ctx/write_ctx/close_ctx` 四件套。** `open_node` 在描述符发布前运行，失败按原 errno 回滚 vnode；`read_ctx/write_ctx` 是 `reg_read/reg_write` 的首选门（存在即优先于 `read/write`），`close_ctx` 与 `close_node` 同一次 close 内成对调用。磁盘文件系统四个门全 NULL。
- **`/proc` 与 `/sys` 是 builtin 挂载。** 它们不可 umount、不被 mount(2) 覆盖；`/sys` 树在 `sysfs_init()`（AP 起来后）一次性生成，之后只读；`/proc` 每次 lookup 分配节点、每次 open 生成内容，不缓存。

## 10.6 锁与中断

- **自旋锁默认 irqsave。** 只有能睡眠的 FS 变更序列例外：`fat_fs_lock` 与 ext2 的 inode/group mutex 是 `struct mutex`（`include/sys/wait.h`），竞争方睡眠而不是关中断自旋；mutex 可嵌套自旋锁，反向不行。ext2 锁序 **inode → group → gd**，`ns_lock` 只包多 inode 命名操作。
- **mutex 等待不可被信号打断。** `waitq_park_locked` 期间置 `no_signal_wake`：握手可能已把所有权交给该任务，提前唤醒会让它带着"无人持有"的锁返回。信号位仍记录，等它拿到锁返回用户态再投递。
- **持自旋锁不得调度。** 每 CPU 的 `spin_depth` 在 `spin_lock_irqsave`/成功 `trylock` 加、释放减；`schedule()` 与 `mutex_lock()` 断言为 0（panic 消息同时打印 `preempt_count`/`spin_depth`）。mutex 可以嵌套自旋锁，反向禁止。
- **内核态可抢占，闸门是 `preempt_count`。** syscall 入口在帧完整后 `sti`，任务上下文 IF=1；每个 irqsave 自旋锁与每次 `preempt_disable()` 都使 `preempt_count > 0`，tick 只在它为 0 时切走 ring-0 帧（`sched_maybe_preempt` → `__schedule()`）。tick/IPI handler 自身 IF=0，抢占路径不会嵌套，因此不需要在切换前后临时加计数——`preempt_count` 是每 CPU 的，跨任务带入会让下一个任务断言失败。中断处理程序仍然 IF=0。
- **跨核改 PTE 必须 shootdown 并等到 ack。** 释放页表/帧之前调用 `tlb_shootdown_mm()`；COW 破裂（`page_cow_break`）与 fork 的写保护（`dup_user_aspace`）也算改 PTE，必须补一次范围 shootdown。`mm->active_cpus` 由 `switch_to` 在 CR3 切换前后原子维护——离开的 CPU 写 CR3 已刷新自己的 TLB，只有仍活跃的 CPU 需要 IPI。发送锁只包住“发布序列号 + 发 IPI”，等待必须在锁外并开中断；ack 判定用 `ack >= seq`，容忍后来者已推进序列号。把锁带进等待会在 -smp 2 下两核互射时死锁。唯一例外是 `exec_grant`（只读 XD 取指页的就地授权，见 §10.3）。
- **copy_to_user 的"检查后失效"由 #PF 兜底。** `user_ptr_writable` 检查/破裂 COW 之后，同进程另一线程的 fork 可能再次写保护该页；ring-0 写用户只读页且 PTE 带 `PG_COW` 时，`isr_common` 就地 `page_cow_break` 并返回重试，其余 supervisor 写仍按内核 bug 处理。
- **struct page 的 refcount 0 仍必须可回收。** 0 表示"未跟踪"（播种帧/初始帧），不是"永久占用"；`pmm_ref`/`pmm_free` 的 CAS 语义由 `t_page` 钉住。
- **只有变更 `fs_ops` 持 inode/group 锁；只读回调不取。** 锁序：变更 `inode → group → gd → cache_shard → io_lock`；只读只有 `cache_shard → io_lock`。
- **`cache_shard->lock` 不跨 `blk_io_*`。** `busy` 槽不可被 victim/purge 选中；一个 sector 只属一片，跨片操作逐片取放。
- **tick 不在 IRQ 里做 I/O。** 只置 `sync_armed`，由 idle 的 `blk_cache_kick()` 执行。
- **EOI 在 handler 之前写；IPI 向量必须显式覆盖 catch-all。**
- **AP 的 `ready` 必须先于任何控制台输出；trampoline 传 `ap_main` 的虚拟地址。**
- **`swapgs` 入口/出口必须成对。** 新增 ISR 桩照抄 `SWAPGS_IN/OUT`。
- **`kbd_decode_init`/`mouse_decode_init` 排在 ktest 之后。** 通道容量是固定表，预建会把测试用满。

## 10.7 驱动与显示

- **AHCI 写以 `0xE7` FLUSH 收尾；flush 失败不改写的结果。** 完成判定先 `IS_TFES` 后 `PxTFD.ERR`。
- **PS/2 的 0x60 读取必须在锁内；IRQ 只做字节泵。** 设备协议归 `.km`，内核保留 fallback。
- **解码器单源：`include/uapi/ps2-*.h`。** 内核与模块各持自己的状态，不共享可变位。
- **`init` 是 `/mod` 唯一发现者与 reaper。** 成功路径静默，失败逐条打印，pid 1 不因模块失败退出。
- **`/mod` 文件名必须带 `.km`，安装只做 `basename` 搬运。** 后缀由链接期 `MOD_ELFS` 加。
- **双缓冲呈现只拷脏区域、先写后标。** 逐行拷贝持 `console_out_lock`，拷贝尾 `mfence`；绕过 `fb_store_px` 的写自己补标。
- **画屏归属释放只在 `sys_exit` 一处。**

## 10.8 维护

- 新增规则时写进本节，并注明"哪里盯着"（静态断言/ktest/编译期检查）。
- 规则变化才改本节；实现重构不改。
- 违反规则的修复过程进 `GAP_ANALYSIS_DONE.md`，不要在本节写历史。
