# §6 文件系统：VFS、ext2/FAT32 与 IPC 对象

> 本文回答：一条路径怎么变成 `fs_ops` 调用、ext2/FAT32 各自怎么保证一致性、`pipe/shm/dipc` 为什么不需要 vnode、锁怎么排。容量/缓存槽数见 `include/fs/disk.h`、`include/sys/vfs.h`，这里不抄。

## 6.1 分层

```
sys_read/write/open/stat/...（core/syscall.c、kernel/fs/vfs.c）
        │
        ▼
VFS：vnode / file / fs_ops / 路径路由 / 挂载表
        │
        ├── ext2（挂根）     kernel/fs/ext2/：ext2.c + block/ + inode/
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
- **块缓存锁只做元数据**：`cache_lock` 不跨设备 I/O；`blk_io_*` 由每设备 `io_lock` 串行化。

## 6.2 代码地图

| 文件 | 职责 | 关键入口 |
|---|---|---|
| `kernel/fs/vfs.c` | vnode/file、路径路由、挂载表、fd 表 | `vfs_open_file`、`vfs_read_file`、`vfs_pread`、`vfs_mount_fs`、`vfs_try_mount_disk` |
| `kernel/fs/pipe.c` | 字节流管道 | `sys_pipe`、`pipe_read`、`pipe_write` |
| `kernel/fs/shm.c` | 命名共享内存 | `sys_shm_open`、`sys_shm_unlink` |
| `kernel/ipc/dipc.c` | 驱动 IPC 通道 | `sys_dipc_open`、`sys_dipc_send`、`sys_dipc_recv` |
| `kernel/fs/blk_cache.c` | 块缓存与请求队列入口 | `blk_cache_read/write`、`blk_cache_flush`、`blk_io_read/write` |
| `kernel/fs/mbr.c` | MBR/GPT 解析 | `mbr_parse`、`gpt_parse`、`mbr_get_partition` |
| `kernel/fs/ext2/ext2.c` | 挂载、路径、目录记录、`fs_ops` | `ext2_mount`、`ext2_walk`、`ext2_lookup(_nofollow)`、`ext2_read/write`、`ext2_create/mkdir/unlink/rmdir/rename`、`ext2_symlink/link/readlink` |
| `kernel/fs/ext2/block.c` | 块层、bmap、组位图分配、截断 | `ext2_read_data_block`、`ext2_bmap`、`ext2_block_alloc`、`ext2_truncate_blocks` |
| `kernel/fs/ext2/inode.c` | inode 表读写与分配 | `ext2_read_inode`、`ext2_write_inode`、`ext2_inode_alloc` |
| `kernel/fs/fat32/fat32.c` | FAT 挂载、FAT 表、锁 wrapper | `fat_mount`、`fat_set_entry`、`fat32_ops` |
| `kernel/fs/fat32/fat32_dir.c` | 8.3/LFN 扫描、getdent | `fat_scan_dir`、`fat_resolve_path`、`fat_dir_iter` |
| `kernel/fs/fat32/fat32_file.c` | 文件读/写/扩链/截断 | `fat_read_impl`、`fat_write_impl`、`alloc_chain` |
| `kernel/fs/fat32/fat32_meta.c` | 创建/删除/改名 | `fat_create_impl`、`fat_unlink_impl`、`fat_rename_impl` |
| `kernel/fs/fat32/fat32_journal.c` | redo journal | `fat_journal_begin/commit/add/read` |

## 6.3 VFS 对象

- `struct vnode`：类型（`V_REG/V_DIR/V_CHR/V_LNK`）、大小、`fs_data`（fs 私有）、`ops`、`mnt_data`、`ino/dev/ro/nlink`。open 时在栈上创建拷贝；**没有持久 inode 缓存**。
- `struct file`：`ops`、游标 `pos`、`priv`（vnode）、`drv`（无 vnode 的私有对象，如 pipe）、`refcnt`。read/write/getdent/close 是 `file_ops`。
- `fs_ops`：lookup/getdent/read/write/size/close_node/create/mkdir/unlink/rmdir/rename/freespace，外加链接四件套 `lookup_nofollow/readlink/symlink/link`（FAT32 留空 ⇒ `ENOSYS`）。**新增文件系统只需实现这张表**。
- 路径路由：`fs_for_path` 按最长前缀 + 组件边界选挂载项；`"/"` 不吞 `"/alt"`。跨挂载 rename 返回 `EXDEV`。
- 挂载：`vfs_try_mount_disk` 逐盘先整盘 ext2/FAT32，再分区表；带 `/bin/init` 的卷进 `/`，其余进 `/mnt`、`/mnt2`……；`mount/umount` 只改命名空间，不释放 priv。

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

- ext2：`ext2_create` 在父目录里找空槽 → `ext2_inode_alloc` → 写 inode → `ext2_dir_add`；所有变更以 `ext2_finish()` 收尾（同步空闲计数）。
- ext2 写：`ext2_write` 循环 `ext2_bmap_alloc` → 整块读/改/写 → 最后写 inode；`O_TRUNC` 走 `truncate_blocks` + `i_size=0`。
- FAT：`fat_write` 开 journal → `fat_write_impl` 扩链/写数据/回写 dirent → `fat_journal_commit`；失败路径也 commit，避免半应用。
- FAT journal 的顺序：flush 数据 → 写记录 → 置 COMMIT（唯一提交点）→ apply → flush → CLEAR；**apply 失败必须保留 COMMIT**，下次 mount 幂等重放。

## 6.6 ext2 的关键规则

- 挂载校验：superblock magic、block size、inode size、组描述符范围、特性位（只认 FILETYPE，拒绝 journal/extents 等）。
- 目录记录逐字节照 Linux `ext2/dir.c`：认领时切分 `rec_len`、删除时并回前一条，链必须正好落在块尾；`e2fsck -n` 是裁判。
- 地址映射：12 直接 + 一级 + 二级；分配只碰有空闲位的组，位图位、组描述符、超级块三处计数一起改。
- 目录 vnode 的 size 恒 0；目录的 `O_APPEND` 不会追加。
- 权限位来自 inode mode；`0222` 为 0 的文件是只读。
- 没有 journal：靠每次回调落盘 + `ext2_finish` + 每轮 `e2fsck -n` 兜底。
- 硬链接：`link()` 先 `ext2_dir_add` 再 `++i_links_count`（Linux ext2 顺序）；`unlink` 只在计数归零时 truncate + free。`st_nlink` 因此是真实计数，`e2fsck` 用它对照目录项数。
- 软链接：独立 inode，mode `S_IFLNK|0777`、目录项 `FT_SYMLINK(7)`；目标 ≤60 字节存 `i_block[]`（`i_blocks==0`，fast），更长存一个数据块（slow）。两种都读，创建按长度选。
- 路径解析只有一个入口 `ext2_walk(path, follow_last)`：逐组件读 inode 判类型，遇软链接把目标拼回路径并从卷根重走（深度 8 → `ELOOP`，路径 512/目标 255 → `ENAMETOOLONG`）。`lookup` 跟随最后一项；`lookup_nofollow` 不跟；`unlink/rmdir/rename/link` 的最后一项天然不跟。绝对目标在**本卷根**解析，不跨 mount。

## 6.7 FAT32 的关键规则

- 挂载校验 BPB：`0x55AA`、`"FAT32"`、簇因子是 2 的幂、扇区大小匹配设备。
- FAT 表在挂载时整表读进内存（分页帧）；表项/扇区永不跨帧。
- 目录扫描：8.3 + LFN 重组（checksum + 序号递减）；0x00 是目录结束，0xE5 是删除，0x05 是活记录。
- 簇链走 `fat_chain_*`：起点/后继/步数预算，自环立即断，绝不走出卷。
- 写路径：数据经块缓存，元数据经 journal；FAT#2 同步，`fsck.fat` 才不报 "FATs differ"。
- getdent 的 cookie 是 `(簇 << 32) | 字内偏移`，恢复扫描不重读前面的簇。

## 6.8 pipe / shm / dipc：没有 vnode 的 file

- `pipe`：两端各一个 `file_ops`，共享 `struct pipe`（锁 + 环 + 等待链）；空读/满写 park，末端 close 产生 EOF/EPIPE；唤醒在锁外。
- `shm`：名字表项持**唯一一个 `struct file`**，所有 opener 同指针 ⇒ 文件页缓存天然一帧；entry 引用只由 unlink 放，`close_node` 在 unlink 之后无条件释放。
- `dipc`：与 shm 同构，但**不进 shm 名字表**；环在共享 frame 里，`recv` 空则 park，`send` 拷进内核缓冲后锁外调 sink。驱动模块用它把解码结果回传内核。

## 6.9 锁与只读路径

- **变更** `fs_ops` 回调持 `ext2_fs_lock`/`fat_fs_lock`（`spin_lock_irqon`，不接管中断状态），覆盖整个读-改-写序列。
- **只读**回调（lookup/getdent/read/size/freespace/close_node）**不取 FS 锁**：它们只碰每 fd 的 node、挂载后不变的几何和块缓存。
- FAT 的打开事务被只读路径查询时用 `tx_seq` seqlock；读者输掉就退回 cache/disk 的稳定副本。
- 锁序：变更路径 `FS 锁 → cache_lock → io_lock`；只读路径只有 `cache_lock → io_lock`；顺序不得颠倒。

## 6.10 阅读顺序

**VFS**：`vfs_open_file` → `fs_for_path` → `ops->lookup` → `vfs_read_file` → `ops->read`。
**ext2**：`ext2_mount` → `ext2_lookup` → `ext2_read` → `ext2_bmap` → `ext2_write` → `ext2_create`。
**FAT**：`fat_mount` → `fat_resolve_path` → `fat_read_impl` → `fat_write_impl` → `fat_journal_commit`。

## 6.11 维护提示

- 新增文件系统：实现 `fs_ops` 并在 `vfs_try_mount_disk` 的探测顺序里注册；本文只加一行代码地图。
- 接口变化（`fs_ops`/`file_ops`）改 6.2/6.3；具体容量、槽数不抄。
- 修复过程与根因进 `GAP_ANALYSIS_DONE.md`。
