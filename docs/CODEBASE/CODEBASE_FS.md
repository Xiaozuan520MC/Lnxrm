# §6 文件系统：VFS、ext2/FAT32 与 IPC 对象

> 本文回答：一条路径怎么变成 `fs_ops` 调用、ext2/FAT32 各自怎么保证一致性、`pipe/shm/dipc` 为什么不需要 vnode、锁怎么排。容量/缓存槽数见 `include/fs/disk.h`、`include/sys/vfs.h`，这里不抄。

## 6.1 分层

```
sys_read/write/open/stat/...（kernel/syscall/sys_file.c、kernel/fs/vfs/vfs.c、kernel/fs/vfs/vfs_syscall.c）
        │
        ▼
VFS：vnode / file / fs_ops / 路径路由 / 挂载表
        │
        ├── ext2（挂根）     kernel/fs/ext2/：ext2.c + ext2_dir.c + ext2_file.c + block/ + inode/
        ├── FAT32（数据盘）  kernel/fs/fat32/：fat32*.c + journal
        └── 无 vnode 的 flavour：pipe / shm / dipc
        │
        ▼
blk_cache（只服务 FAT32；时间戳 LRU）或直读 blk_io_*（ext2 块层）
        │
        ▼
blk_io_read/write：每设备 io_lock + FIFO 队列
```

- **ext2 的块层直走 `blk_io_*`**：一个文件系统块发一次整块请求，写完即落盘；写回缓存只属于 FAT32。
- **FAT32 走 `blk_cache_*`**：目录/文件数据先进入缓存，journal 提交时按顺序写回。
- **块缓存锁只做元数据**：16 个分片各自的 `cache_shard->lock` 不跨设备 I/O；`blk_io_*` 由每设备 `io_lock` 串行化。

## 6.2 代码地图

| 文件 | 职责 | 关键入口 |
|---|---|---|
| `kernel/fs/vfs/vfs.c` | vnode/file、路径路由、权限门、设备节点 | `vfs_open_file`、`vfs_read_file`、`vfs_pread`、`vfs_lookup`、`vfs_init` |
| `kernel/fs/vfs/mount.c` | 挂载表、注册/卸载、启动探测与放置规则 | `vfs_mount_fs`、`vfs_umount`、`vfs_mount_dev`、`vfs_try_mount_disk`、`vfs_mount_iter` |
| `kernel/fs/vfs/vfs_syscall.c` | fd 表与全部 `sys_*` 包装（open..getdent） | `sys_open/openat/close/read/write/lseek/dup2/mkdir/stat/chmod/...` |
| `kernel/fs/devfs.c` | 内建 `/dev` 与设备表 | `dev_register`、`devfs_iter`、`devfs_ops` |
| `kernel/fs/procfs.c` | 内建 `/proc`：静态文件、pid 树、sysctl | `proc_lookup`、`proc_getdent`、`proc_open_node`、`procfs_ops` |
| `kernel/fs/sysfs.c` | kobject 模型与内建 `/sys` | `kobject_create/add/del/put/find`、`sysfs_init`、`sysfs_ops` |
| `kernel/fs/seq_file.c` | 迭代器到字节流的适配层 | `seq_open`、`seq_read`、`seq_printf`、`seq_close` |
| `kernel/fs/pipe.c` | 字节流管道 | `sys_pipe`、`pipe_read`、`pipe_write` |
| `kernel/ipc/shm.c` | 命名共享内存 | `sys_shm_open`、`sys_shm_unlink` |
| `kernel/ipc/dipc.c` | 驱动 IPC 通道 | `sys_dipc_open`、`sys_dipc_send`、`sys_dipc_recv` |
| `kernel/fs/blk_cache.c` | 块缓存与请求队列入口 | `blk_cache_read/write`、`blk_cache_flush`、`blk_io_read/write` |
| `kernel/fs/mbr.c` | MBR/GPT 解析 | `mbr_parse`、`gpt_parse`、`mbr_get_partition` |
| `kernel/fs/ext2/ext2.c` | 挂载、共享辅助、`fs_ops` 表 | `ext2_mount`、`ext2_fill_vnode`、`ext2_finish`、`ext2_ops` |
| `kernel/fs/ext2/ext2_dir.c` | 目录记录编辑与读取、lookup/getdent/readlink | `ext2_dir_add/del_at/find/is_empty`、`ext2_lookup(_nofollow)`、`ext2_getdent`、`ext2_readlink` |
| `kernel/fs/ext2/ext2_namei.c` | 名字操作：创建/删除/改名/链接 | `ext2_create/mkdir/unlink/rmdir/rename`、`ext2_symlink/link` |
| `kernel/fs/ext2/ext2_walk.c` | 唯一的路径解析器（含软链接重启与目录链） | `ext2_split_path`、`ext2_walk`、`ext2_resolve_dir`、`ext2_path_rest_is_slash` |
| `kernel/fs/ext2/ext2_file.c` | 文件读写、size/freespace、chmod/chown | `ext2_read`、`ext2_write`、`ext2_size`、`ext2_chmod/chown` |
| `kernel/fs/ext2/block.c` | 块层、bmap、组位图分配、截断 | `ext2_read_data_block`、`ext2_bmap`、`ext2_block_alloc`、`ext2_truncate_blocks` |
| `kernel/fs/ext2/inode.c` | inode 表读写与分配 | `ext2_read_inode`、`ext2_write_inode`、`ext2_inode_alloc` |
| `kernel/fs/fat32/fat32.c` | FAT 挂载、FAT 表、锁 wrapper | `fat_mount`、`fat_set_entry`、`fat32_ops` |
| `kernel/fs/fat32/fat32_dir.c` | 8.3/LFN 扫描、getdent | `fat_scan_dir`、`fat_resolve_path`、`fat_dir_iter` |
| `kernel/fs/fat32/fat32_file.c` | 文件读/写/扩链/截断 | `fat_read_impl`、`fat_write_impl`、`alloc_chain` |
| `kernel/fs/fat32/fat32_meta.c` | 创建/删除/改名 | `fat_create_impl`、`fat_unlink_impl`、`fat_rename_impl` |
| `kernel/fs/fat32/fat32_journal.c` | redo journal | `fat_journal_begin/commit/add/read` |

## 6.3 VFS 对象

- `struct vnode`：类型（`V_REG/V_DIR/V_CHR/V_LNK`）、大小、`fs_data`（fs 私有）、`ops`、`mnt_data`、`ino/dev/ro/nlink`，以及 `uid/gid/mode`（`mode` 是完整 `LNXRM_S_IF*` 字，DAC 检查靠它区分目录/普通文件）。open 时在栈上创建拷贝；**没有持久 inode 缓存**。
- `struct file`：`ops`、游标 `pos`、`priv`（vnode）、`drv`（无 vnode 的私有对象，如 pipe）、`refcnt`；`path[128]` 保存 open 时的**规范化绝对路径**（`abs_path()` 的产物，非调用方拼写；`/proc/<pid>/fd` 报它），`fs_ctx` 是 `fs_ops.open_node` 的 per-open 状态（磁盘文件系统恒 NULL）。
- `fs_ops`：lookup/getdent/read/write/size/close_node/create/mkdir/unlink/rmdir/rename/freespace，外加链接四件套 `lookup_nofollow/readlink/symlink/link`、`chmod/chown`（FAT32 留空 ⇒ `ENOSYS`）与合成文件系统的四个 per-open 门 `open_node/read_ctx/write_ctx/close_ctx`；`name` 供 `/proc/mounts` 报类型。`create/mkdir` 带 `mode` 参数，属主由 fs 从 `current->cred` 落盘。**新增文件系统只需实现这张表**。
- **权限门只有一处**：`cred_perm()`（include/sys/cred.h 声明、kernel/cred.c 实现）按 owner→group→other 判定，root 绕过读写、执行仍需 x 位；VFS 在 `vfs_open_file`（最终节点 R/W）、父目录检查（create/unlink/mkdir/rename/symlink/link 的 W|X）、sticky（unlink/rmdir）与 `chdir`（X）调用它。文件系统自己不做权限判断，只提供属主与 mode。
- 路径路由：`fs_for_path` 按最长前缀 + 组件边界选挂载项；`"/"` 不吞 `"/alt"`。跨挂载 rename 返回 `EXDEV`。
- 挂载：`vfs_try_mount_disk` 逐盘先整盘 ext2/FAT32，再分区表；带 `/bin/init` 的卷进 `/`，其余进 `/mnt`、`/mnt2`……；`mount/umount` 只改命名空间，不释放 priv。挂载项记录 `source`（块设备名）与 `ops->name`，`vfs_mount_iter` 供 `/proc/mounts` 枚举；块注册表用 `blkdev_count/blkdev_at` 暴露（`/proc/partitions`、`/sys/block`）。

## 6.4 一次文件读

```
sys_read(fd)
  → 查 fd 表 → struct file
  → file->ops->read 或 vfs_read_file
  → 根挂载的 fs_ops->read
      ext2：ext2_read → ext2_read_inode → ext2_bmap → ext2_read_data_block
      FAT ：fat_read_impl → fat_chain_* → fat_read_sector → blk_cache_read
```

要点：

- ext2 的 node 只有 `{ino, is_dir}`，**每次操作重新读 inode**，所以两个 fd 对长度/内容一致。
- FAT 的 node 是 `struct resolve`（父目录簇 + dirent 位置），读的时候沿簇链走。
- 两者都对 I/O 错误返回负 errno；**读失败不是 EOF**。

## 6.5 一次创建/写入

- ext2：`ext2_create` 在父目录里找空槽 → `ext2_inode_alloc` → 写 inode → `ext2_dir_add`；所有变更以 `ext2_finish()` 收尾（同步空闲计数）。`i_mode` 的低 9 位来自 VFS 传入的 `mode`（已过 umask），`i_uid/i_gid` 来自 `current->cred`；boot 自测没有任务上下文时按 root 落盘。
- ext2 写：`ext2_write` 循环 `ext2_bmap_alloc` → 整块读/改/写 → 最后写 inode；`O_TRUNC` 走 `truncate_blocks` + `i_size=0`（由 `vfs_open_file` 在权限门之后触发，不在 lookup 里做——否则一个即将被拒绝的 open 会先把文件清空）。
- FAT：`fat_write` 开 journal → `fat_write_impl` 扩链/写数据/回写 dirent → `fat_journal_commit`；失败路径也 commit，避免半应用。
- FAT journal 的顺序：flush 数据 → 写记录 → 置 COMMIT（唯一提交点）→ apply → flush → CLEAR；**apply 失败必须保留 COMMIT**，下次 mount 幂等重放。

## 6.6 ext2 的关键规则

- 挂载校验：superblock magic、block size、inode size、组描述符范围、特性位（只认 FILETYPE，拒绝 journal/extents 等）。
- 目录记录逐字节照 Linux `ext2/dir.c`：认领时切分 `rec_len`、删除时并回前一条，链必须正好落在块尾；`e2fsck -n` 是裁判。
- 地址映射：12 直接 + 一级 + 二级；分配只碰有空闲位的组，位图位、组描述符、超级块三处计数一起改。
- 目录 vnode 的 size 恒 0；目录的 `O_APPEND` 不会追加。
- 权限位来自 inode mode；`0222` 为 0 的文件是只读。`i_uid/i_gid/i_mode` 原样进 vnode，`chmod` 只改低 12 位，`chown` 改 id 并清 SUID/SGID。stat 的 `st_uid/st_gid/st_mode` 就是这三个值。
- 没有 journal：靠每次回调落盘 + `ext2_finish` + 每轮 `e2fsck -n` 兜底。
- 硬链接：`link()` 先 `ext2_dir_add` 再 `++i_links_count`（Linux ext2 顺序）；`unlink` 只在计数归零时 truncate + free。`st_nlink` 因此是真实计数，`e2fsck` 用它对照目录项数。
- 软链接：独立 inode，mode `S_IFLNK|0777`、目录项 `FT_SYMLINK(7)`；目标 ≤60 字节存 `i_block[]`（`i_blocks==0`，fast），更长存一个数据块（slow）。两种都读，创建按长度选。
- 路径解析只有一个入口 `ext2_walk(path, follow_last)`：逐组件读 inode 判类型，遇软链接把目标拼回路径并从卷根重走（深度 8 → `ELOOP`，路径 512/目标 255 → `ENAMETOOLONG`）。`lookup` 跟随最后一项；`lookup_nofollow` 不跟；`unlink/rmdir/rename/link` 的最后一项天然不跟。绝对目标在**本卷根**解析，不跨 mount。

## 6.7 FAT32 的关键规则

- 挂载校验 BPB：`0x55AA`、`"FAT32"`、簇因子是 2 的幂、扇区大小匹配设备。
- 属主合成：FAT 不存属主，`fat_mount` 记录挂载时的 `current->cred`（`m_uid/m_gid`），mount 根与每个 vnode 都报告它；mode 仍由只读属性推导。
- FAT 表在挂载时整表读进内存（分页帧）；表项/扇区永不跨帧。
- 目录扫描：8.3 + LFN 重组（checksum + 序号递减）；0x00 是目录结束，0xE5 是删除，0x05 是活记录。
- 簇链走 `fat_chain_*`：起点/后继/步数预算，自环立即断，绝不走出卷。
- 写路径：数据经块缓存，元数据经 journal；FAT#2 同步，`fsck.fat` 才不报 "FATs differ"。
- getdent 的 cookie 是 `(簇 << 32) | 字内偏移`，恢复扫描不重读前面的簇。

## 6.8 pipe / shm / dipc：没有 vnode 的 file

- `pipe`：两端各一个 `file_ops`，共享 `struct pipe`（锁 + 环 + 等待链）；空读/满写 park，末端 close 产生 EOF/EPIPE；唤醒在锁外。
- `shm`：名字表项持**唯一一个 `struct file`**，所有 opener 同指针 ⇒ 文件页缓存天然一帧；entry 引用只由 unlink 放，`close_node` 在 unlink 之后无条件释放。
- `dipc`：与 shm 同构，但**不进 shm 名字表**；环在共享 frame 里，`recv` 空则 park，`send` 拷进内核缓冲后锁外调 sink。驱动模块用它把解码结果回传内核。

## 6.9 合成文件系统：procfs / sysfs / seq_file

- 挂载：`vfs_init` 把 `/dev`、`/proc`、`/sys` 以 `register_builtin` 发布（无卷、不可 umount），路由规则与磁盘 fs 完全相同。
- `procfs`（`kernel/fs/procfs.c`）：lookup 把路径解析成 `struct proc_node{kind,file,pid,fd}` 并分配；目录 `getdent` 枚举静态文件表与活任务（根目录列出 `pid`，`<pid>/task` 列出同 `tgid` 的线程），文件内容由 `seq_file` 在 read 时生成。覆盖：`meminfo/stat/uptime/version/cmdline/mounts/filesystems/devices/partitions/interrupts/buddyinfo`、`<pid>/{status,stat,cmdline,maps,cwd}`、`<pid>/fd/<n>`、`<pid>/task/<tid>/...`、`sys/kernel/{hostname,osrelease}`。不在范围内：`kallsyms/kcore/sysrq/kmsg`（无符号表/裸内存/日志设备）与 `loadavg`（没有滑动平均采样，瞬时 runqueue 长度会造假）。
- `<pid>/stat` 按 Linux 的 52 字段顺序输出：能测的字段来自真实计数（`utime/stime/starttime/min_flt/maj_flt/num_threads/vsize/rss/brk/processor/exit_code`），调度器相关字段照本内核行为填（`policy=SCHED_OTHER(0)`、`nice=0`、`priority=20`），本内核不维护的统计（子进程时间/缺页、swap、地址程序边界）显式 0。
- `sysfs`（`kernel/fs/sysfs.c`）：`kobject` 是目录、`kobj_type->attrs` 是文件；`kobject_create/add/del/put/find` 构成最小模型。树：`/sys/block/<dev>/{size,dev}`、`/sys/class/mem/<name>/dev`、`/sys/devices/system/cpu/{online,cpuN/online}`、`/sys/kernel/osrelease`；全部由 `sysfs_init()` 在 AP 起来后从块/字符设备注册表生成，目录就是真目录（不做符号链接）。
- `seq_file`（`kernel/fs/seq_file.c`）：每个 open 一个 4 KiB 缓冲；`start/next/stop/show` 按 index 迭代，`seq_read` 支持跨批交付、前向 seek（生成并丢弃）与回退（从 index 0 重启）。一次 refill 在剩余空间不足 `SEQ_SHOW_RESERVE` 时停下，单条记录不会被截半。

## 6.10 锁与只读路径

- **变更** `fs_ops` 回调持自己的可睡眠锁（`kernel/sched/wait.c` 的 `struct mutex`）：FAT32 用 `fat_fs_lock`，ext2 用每 inode stripe（64 条）+ 每组位图 mutex + `gd_lock`（空闲计数/回写），多 inode 命名操作另用 `ns_lock` 串行。竞争方睡眠等待，不再关中断自旋。
- **只读**回调（lookup/getdent/read/size/freespace/close_node）**不取 FS 锁**：它们只碰每 fd 的 node、挂载后不变的几何和块缓存。
- FAT 的打开事务被只读路径查询时用 `tx_seq` seqlock；读者输掉就退回 cache/disk 的稳定副本。
- 锁序：变更路径 `inode → group → gd → cache_shard → io_lock`；只读路径只有 `cache_shard → io_lock`；顺序不得颠倒。
- procfs/sysfs 不加新锁：任务表经 `task_iter`/`find_task`，`/proc/<pid>/maps` 持 `mm->lock` 复制一条 VMA 快照后打印，`<pid>/fd/<n>` 持 `files->lock` 复制 `file.path`（close 摘表也在同一把锁内，因此非 NULL 槽位必是活 file），kobject 树在 boot 生成后只读。

## 6.11 阅读顺序

**VFS**：`vfs_open_file` → `fs_for_path` → `ops->lookup` → `vfs_read_file` → `ops->read`。
**ext2**：`ext2_mount` → `ext2_lookup` → `ext2_read` → `ext2_bmap` → `ext2_write` → `ext2_create`。
**FAT**：`fat_mount` → `fat_resolve_path` → `fat_read_impl` → `fat_write_impl` → `fat_journal_commit`。
**procfs**：`proc_lookup` → `proc_getdent` → `proc_open_node`（`seq_open`）→ `seq_read` → `proc_seq_show`。
**sysfs**：`sysfs_lookup` → `sysfs_getdent` → `sysfs_open_node`（`attr->show`）→ `sysfs_read_ctx`。

## 6.12 维护提示

- 新增文件系统：实现 `fs_ops` 并在 `vfs_try_mount_disk` 的探测顺序里注册；本文只加一行代码地图。
- 接口变化（`fs_ops`/`file_ops`）改 6.2/6.3；具体容量、槽数不抄。
- 修复过程与根因进 `GAP_ANALYSIS_DONE.md`。
