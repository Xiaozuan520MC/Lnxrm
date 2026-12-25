# §3 内存：物理页、地址空间与缺页

> 本文回答：物理页从哪里来、内核堆怎么分配、用户地址空间怎么建、一次缺页如何被补齐。常量值住 `include/mm/mm.h` 与 `include/mm/vma.h`，这里不抄。

## 3.1 职责边界

- **物理页**：把 E820 可用区变成可分配的 4 KiB 帧，支持 order 0..MAX_ORDER 的 buddy 分配与帧引用计数。
- **内核堆**：在内核虚拟窗口里提供 `kmalloc/kfree`，服务内核内部的小对象。
- **用户地址空间**：每进程一套 PML4、VMA 表和页表；处理缺页、COW、栈增长、文件映射。
- **页缓存与回收**：文件页按 `(dev, ino)` 进统一 page cache；文件/匿名双 LRU + 三级水位；直接回收、kswapd、flusher 三种上下文；**swap v1** 把独占匿名页换出到 `/swap.img`。
- **不负责**：大页、NUMA、多 swap 设备、swap cache（v1 的 swap entry 只有一份 PTE 引用）。

## 3.2 代码地图

| 文件 | 职责 | 关键入口 |
|---|---|---|
| `kernel/mm/pmm.c` | buddy、保留区、帧引用计数 | `pmm_init`、`pmm_reserve`、`pmm_alloc`、`pmm_free`、`pmm_ref` |
| `kernel/mm/kheap.c` | 分离空闲链内核堆 | `kheap_init`、`kmalloc`、`kfree`、`kheap_used_bytes`、`kheap_cached_bytes` |
| `kernel/mm/vmm.c` | 页表、三槽地址空间、W^X、映射/解映射 | `vmm_init`、`vmm_new_user_aspace`、`vmm_map_user`、`vmm_unmap_user`、`vmm_kernel_wx` |
| `kernel/mm/vma.c` | VMA 表、mmap/munmap/mprotect、fork 继承、写回 | `vma_insert`、`vma_erase`、`vma_protect`、`vma_dup`、`vma_writeback` |
| `kernel/mm/mmap_syscall.c` | `brk/mmap/munmap/mprotect` 系统调用入口 | `sys_brk`、`sys_mmap`、`sys_munmap`、`sys_mprotect` |
| `kernel/mm/pagefault.c` | #PF 四步分发 | `page_fault_try_fix`、`demand_page`、`stack_grow`、`cow_fault`、`page_cow_break`、`exec_grant` |
| `kernel/mm/pagecache.c` | 统一文件页缓存（按 inode 键控） | `pagecache_get`、`pagecache_drop_file`、`pagecache_evict`、`pagecache_i_mmap_add` |
| `kernel/mm/swapfile.c` | swap v1：`/swap.img` 块映射、slot 位图、换出/换入 | `swap_init(path)`、`sys_swapon`、`sys_swapoff`、`swap_out_page`、`swap_in_page`、`swap_in_all`、`swap_slot_free` |
| `kernel/mm/reclaim.c` | 文件/匿名 LRU、水位、直接回收、kswapd、flusher | `lru_add`、`lru_del`、`lru_reclaim`、`reclaim_pages`、`reclaim_threads_start`、`mm_available_pages` |
| `kernel/mm/rmap.c` | 反向映射（anon_vma / i_mmap） | `rmap_add`、`rmap_detach`、`rmap_unmap_page`、`vma_rmap_add` |
| `kernel/mm/filepage.c` | 旧文件页接口的适配层 | `filepage_get`/`filepage_reclaim`（转 `pagecache_*`） |
| `kernel/sched/kthread.c` | 内核线程（kswapd/flusher 的载体） | `kthread_run`、`kthread_stop`、`kthread_resources`、`kernel_mm_ptr` |
| `kernel/mm/oom.c` | 缺页取不到帧时的 OOM killer | `oom_kill_largest`、`oom_frame_granted` |

## 3.3 物理页：pmm

**初始化顺序**：`main.c` 先 `boot_collect_e820`，再把内核镜像、页表、LFB、双缓冲、ACPI 等固定窗用 `pmm_reserve(lo, hi)` 登记，最后 `pmm_init` 播种。

- 播种覆盖**全部可用 E820 区**并各自钳到 `PMM_WINDOW_TOP`；区之间的洞不置位，buddy 不会跨洞合并（C69 已收口）。位图紧跟在 `.bss` 之后，播种前断言不越过 2 MiB 安全边距（C57）。
- `init_on_alloc`：`pmm_alloc_order()` 交出帧之前整块清零（order 0 也覆盖页表/用户页），堆层 kmalloc 再清零调用方请求的长度。
- buddy 的空闲链是侵入式的，每个 order 有一张位图；`buddy_of(pa, order)` 用异或找伙伴。
- **每个 order-0 帧有一份 32 B 的 `struct page` 元数据**（`pmm_page(pa)`）：`flags`（`PG_lru/PG_dirty/PG_writeback/PG_referenced/PG_anon`）、`refcount`（COW/共享所有者）、`mapcount`（PTE 映射数）、`lru_prev/lru_next`（帧号链接，`PAGE_LRU_NONE` 为空）、`mapping`（文件页 = `address_space *`，匿名页 = `anon_vma *`，NULL = 不归属任何映射）、`index`（对象内页偏移）。静态断言锁死 32 B。
- `pmm_ref` 加、`pmm_free` 减，减到 0 才回空闲链。**共享帧（COW、文件页、fork）靠它活到最后一个用户退出。**
- **每 CPU 页框缓存（PCP）**：`cpu_info.pcache[]`（`PCACHE_N` 个帧）在 IRQ 关闭下由本 CPU 独占，`pmm_alloc` 先取、`pmm_free` 先放；批量排空走 `pmm_drain_stash()`，buddy 锁只在批量边界出现。
- `pmm_reserve` 只登记范围，真正生效在播种时；凡固定虚拟窗背后的物理帧都必须同时登记，否则会被 buddy 二次分配。
- 每次真正把帧交给调用者都会通知 `oom_frame_granted()`，这是 OOM 闩的开启点。

**阅读顺序**：`pmm_reserve` → `pmm_init` → `buddy_take_locked`/`buddy_put_locked` → `pmm_ref`/`pmm_free`。

## 3.4 内核堆：kheap

- 分离空闲链按 2 倍大小分箱（最小 16 B、最大一页，具体箱数见 `kheap.c`），每块 8 字节头带 magic；`kfree` 校验 magic，双重释放会当场炸而不是慢性毒化。
- 堆的虚拟窗口是固定的（`KHEAP_VMA`），物理帧按需从 pmm 取；`kheap_init` 只建链，不预占全部内存。
- **扩容页不归还**：某个 bin 的空闲链见底时，`kmalloc` 直接从 buddy 拉一整页切成该箱的 chunk；`kfree` 只把 chunk 挂回空闲链，**永不把腾空的页还给 buddy**。"分配再释放"因此不会让 `pmm_free_bytes()` 回到原值——任何比较前后帧数的代码（ktest 用例最典型）必须把这笔账记进去，见 §9.2。
- 对测试暴露的两个数：`kheap_used_bytes()` 是已发出去的字节，`kheap_cached_bytes()`（仅 `CONFIG_KTEST`）是躺在空闲链上的字节；两者相加就是堆当前从 buddy 占着的总量。
- **回收**：`kheap_trim()` 把"整页 chunk 全在空闲链上"的页还给 buddy（页地址经 `VIRT_TO_PHYS` 转换）。它只在缺页压力路径（`mm_reclaim`）里跑，**不在 `kfree` 里跑**——否则测试与普通操作中途的 buddy 总量都会变，遍地"前后相等"的断言无法成立。
- **`kmalloc` 失败返回 `NULL`，调用者必须检查**；只有启动期不可恢复的路径才用 `kmalloc_or_panic`。

**阅读顺序**：`kheap_init` → `bin_of` → `kmalloc` → `kfree`。

## 3.5 用户地址空间：vmm + vma

PML4 三槽布局：

| 槽 | 内容 | 说明 |
|---|---|---|
| 0 | 低半恒等映射 | 内核在低物理地址的代码/数据/MMIO 用；所有地址空间共享 |
| 255 | 用户空间窗口 | 每进程独立；`mmap`/栈/ELF 都在这里 |
| 511 | 高半内核别名 | 内核虚拟地址；所有地址空间共享 |

- `vmm_new_user_aspace` 复制除用户槽以外的所有 PML4 项，所以内核映射在新进程里"零成本"存在。
- 用户窗口内部再分：ELF 映像、`mmap` 区、栈、守护区；边界写在 `include/mm/vma.h`，不要在代码里另造常量。
- **VMA 是唯一真相**：`vma_insert` 登记范围与权限，`mmap` **只登记不分配**，页在第一次访问时由缺页补。
- **反向映射**：VMA 第一次映射某文件页时加入 `address_space.i_mmap`，匿名页加入 mm 内嵌的 `anon_vma`（`kernel/mm/rmap.c`）；回收撤 PTE 时靠它反查 `(mm, va)`。`#PF` 里链入的是 `mm->lock` 下取到的真实节点，不是快照副本。
- `brk` 也走 VMA/配额，上限是 `MMAP_LO`；配额来自凭据（`cred_mem_quota`）。
- 内核 W^X 在 `vmm_init` 末尾由 `vmm_kernel_wx` 完成：把内核镜像所在的 2 MiB 大页拆成 4 KiB，按 `__text_end`/`__rodata_end`/`__bss_end` 分段赋 R-X/R--/RW-，恒等与高半两个别名一起改。

**阅读顺序**：`vmm_init` → `vmm_new_user_aspace` → `vmm_map_user` → `vmm_kernel_wx` → `vma_insert`。

## 3.6 一次缺页的完整路径

```
#PF（CPU 压 err/CR2）
  → isr_common（arch/x86_64/boot/entry64.S）→ page_fault_try_fix(f, cr2)
      → 读 err：写位？取指位？保护位？
      → demand_page：VMA 存在且权限允许 → 补帧 → 填 PTE
      → stack_grow：地址落在栈增长窗且靠近 RSP → 扩栈
      → cow_fault：写 + PG_COW → page_cow_break
      → exec_grant：present + 取指 + 只读 + XD → 就地清 NX 重试
  失败 → 用户态转 SIGSEGV；内核态 panic
```

四步顺序是硬约定：**先按 VMA 拒绝越权，再谈补页**。`err` 的每个位都要认：只判断"是不是写"会把 NX 取指误当成 COW，造成无限缺页循环。`exec_grant` 只放宽"只读且已 XD"的取指页，可写/COW/MMIO 一律拒绝；PCID 关闭时只要 `mm->active_cpus` 还有其他 CPU 就放弃（不能带锁等 IPI）。

并发上：`demand_page` 先在 `mm->lock` 里用 `vma_snapshot()` 复制 VMA 并给文件加引用，**出锁后**才分配帧、读文件；同样要取这把锁的 munmap 因此摘不走它脚下的节点。

**阅读顺序**：`page_fault_try_fix` → `demand_page` → `stack_grow` → `cow_fault` → `page_cow_break` → `exec_grant`。

## 3.7 COW、页缓存与回收

- `fork` 走 `dup_user_aspace`：共享物理帧，可写页清 `PG_W` 置 `PG_COW`，引用计数加一。
- `page_cow_break` 的顺序是**先复制 → 再换 PTE → 最后放旧引用**；反过来会在换页表前释放唯一副本。
- `user_ptr_writable` 是内核写用户内存前唯一的 COW 解析门；漏掉它就会直接改到共享帧。
- **文件页只有一个缓存对象**：`pagecache.c` 按 `(dev, ino)` 建 `address_space`（合成 inode 无号时退回 vnode 指针），对象内按页偏移哈希；`struct page` 的 `mapping/index` 指回该对象与偏移。`vnode.pc_as` 记住节点打开过的对象——`unlink(2)` 可能提前释放 inode 号，按号查找会找不到。
- **对象按打开共享，引用按节点计**：每个把 `pc_as` 指向该对象的 vnode 持一份引用（`as_bind_locked`），最后一次 close 才摘链、清页、`kfree`。`vfs_close_file()` 必须先 `filepage_drop_file()` 再 `ops->close()`，因为后者会释放 vnode。`vfs_file_is_regular()` 用形状（非目录、有 priv、无 drv）挡住设备/管道/共享内存对象，别让它们进缓存。
- **`MAP_SHARED` 与 `MAP_PRIVATE` 共用一帧**：私有读故障映射缓存帧但 PTE 只读，首次写走 COW 复制（`MM_PRIVATE_FILE_VIA_CACHE = 1`）；`mprotect(PROT_WRITE)` 对私有页按 `pmm_refcount(pa) > 1` 补 `PG_COW`，共享页直接给 `PG_W` 且永不 COW。写回只发生在 `sys_munmap`、`exec_commit`、`sys_exit` 三处；脏页由硬件 `PG_D` 认定，线程组只由最后一个线程执行。
- **匿名页进 LRU 记着 `mapping = &mm->anon_vma` 与页内偏移**：`#PF` 首次映射时写入并 `lru_add(pa, true)`；swap v1 的换出靠这对字段反查 `(mm, va)`。换出只挑 `refcount == 1 && mapcount == 1` 的独占页，没有 swap cache，一个 slot 只有一份 PTE 引用。
- **LRU 判据**：两条链表（文件/匿名），链接存帧号，`PG_referenced` 是二次机会位。可回收 = `refcount == 1 + mapcount`（只剩缓存自己 + 每个 PTE 一份）、非脏、非回写；先 `rmap_unmap_page()` 摘 PTE 再 `pagecache_evict()`，失败就放回链表尾。
- **三级水位**（由 managed 推导，不配置）：min = managed/64（≥64 页）、low = 1.25×min、high = 1.5×low。`MemAvailable = free + 可丢弃干净文件页`，`/proc/meminfo` 还给出 `WatermarkMin/Low/High`、`FilePages`、`AnonPages`。
- **回收有三种上下文**：① 直接回收——`pmm_alloc_order(0)` 在 buddy 干涸且 `mm_reclaim_active()` 时 `reclaim_pages(1)`（`reclaim_threads_start()` 之前不生效，引导期行为不变）；② kswapd——单实例，10 ms 轮询，free 低于 4×high 时按 2048 页的匿名预算扫描、384 页文件预算；③ flusher——1 s 周期回收一批。`#PF` 里 IF=0，`reclaim_can_unmap()` 只允许收无人映射页；撤 PTE 必须能收 TLB shootdown 的 IPI，所以换出只在 kswapd/flusher 里做。
- **v1 局限**：页缓存不持有可写句柄，脏页 I/O 仍由 `vma_writeback`（unmap/exec/exit）完成；匿名页只记账不回收。

## 3.8 OOM killer

- 触发面只有"用户缺页取不到帧"（以及共享文件页取不到帧）。`brk`/`kmalloc` 能回答 `ENOMEM`/`NULL` 的失败照旧回答，不杀进程。
- **杀之前先回收**：缺页分配失败时先 `mm_reclaim()`（`kheap_trim` → `pmm_drain_stash` → `pagecache_reclaim`），再重试一次；仍失败才 `oom_kill_largest()`。所以"只是占着可回收内存"的机器不会掉进程。内核线程（`mm == kernel_mm`）与 kxld 不在可杀集合里。
- 受害者是 `mem_pages` 最大的可杀任务，排除 idle、pid 1、kxld、半初始化/zombie、已带 SIGKILL 的任务。
- 一次短缺只杀一个；`oom_frame_granted` 在帧真的被交出时重新开闩。被杀任务的帧要等 exit + reap 才回池。

## 3.9 改代码前必须记住

1. **`vmm_destroy_user_aspace` 必须先 `vmm_unmap_user` 再 `pmm_free`**：反了就是同一帧还两次，空闲链毒化。
2. 固定虚拟窗（VGA/DEV/ACPI/LFB/双缓冲/内核栈窗口）与 `pmm_reserve` 必须成对增加或删除。
3. 任何"写用户内存"的新路径都要过 `user_ptr_writable`（写侧先解 COW）。
4. VMA 表、`brk`、内存账只经 `mm->lock` 改；缺页路径持锁只取快照，分配与文件 I/O 出锁做。
5. 用户页默认 NX；只有信号 restorer 与 `PROT_EXEC` 的 mmap 允许可执行。
6. 栈守护区永远不映射；`STACK_GROW_WINDOW == STACK_GUARD` 有静态断言盯着。
7. **回收只碰"没人引用"的帧**：LRU 判据 `refcount == 1 + mapcount` 且非脏非回写；`#PF`（IF=0）不得撤 PTE；`page->mapping` 有主才可回收。
8. **`address_space` 的引用按绑定的 vnode 计**：`pc_as` 绑定一次计一份，最后一个 close 才摘链、清页、释放；`pagecache_drop_file()` 必须在 `ops->close()` 之前。
9. **直接回收只在 `reclaim_threads_start()` 之后生效**：引导期不得让缺页路径触发回收，否则启动期的帧数假设（"前后相等"）不再成立。

## 3.10 维护提示

- 改常量只改头文件；本文不抄值。
- 改 VMA/页表接口时，只更新 3.2 的入口表和 3.6 的调用链，不要把每个字段重抄一遍。
- 历史修复（C7、C10、C61……）进 `GAP_ANALYSIS_DONE.md`，本文只写现在的规则。
