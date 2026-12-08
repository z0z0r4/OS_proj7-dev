# 三大文件系统、块缓存与 VFS 全栈迁出内核及抽象 ELF 流加载架构实现

- **日期**：2026-12-08
- **作者**：z0z0r4
- **工具**：Antigravity CLI
- **模型**：Gemini 4

## 任务说明

基于 `refactor/vnode-split`（PR #19）完成存储与虚拟文件系统栈彻底迁出微内核的四阶段堆叠分支演进（`feat/xv6fsd` -> `feat/ext2d` -> `feat/fat32d` -> `feat/user-vfs`）：
1. **三大文件系统独立守护进程化与硬件级分区隔离**：定义统一的 `src/abi/fs_abi.h`（含 `nlookup` 契约消除分布式 vnode 引用计数抖动），在 `virtio_diskd` 中按内核盖戳 capability `badge` 隔离 `BLK_VOL_XV6`、`BLK_VOL_EXT2`、`BLK_VOL_FAT32` 三个逻辑分区，将 `xv6fs`（含 WAL redo log）、`ext2`、`fat32` 依次迁为独立用户态服务 `xv6fsd`、`ext2d`、`fat32d`，并彻底移除内核块缓存层 `bio.c`、`block.c`、`block.h`、`buf.h`；
2. **VFS、挂载表与命名空间操作整体迁入用户态 `vfsd`**：将挂载表、`vnode` 缓存、每进程 `cwd` 以及 `chdir`/`mkdir`/`mknod`/`unlink`/`link`/`mount`/`umount` 全部迁入 `vfsd` + `ulib.c` 直连 IPC，删除内核 `vfs.c`、`vnode.c`、`vfs.h`、`sysfile.c`、`kfs_tmp.{c,h}`、`sleeplock.{c,h}` 及 8 个文件相关系统调用，并通过基于 `close_gen` 的有界卸载排空门限（`VFS_EAGAIN`）消除单队列并发 `open/read/close` 对 `umount` 的写者饥饿；
3. **内核零文件概念的抽象 ELF 字节流加载与目录分层**：引入 `src/abi/exec_abi.h`（`EXEC_OP_OPEN/READ/CLOSE`）与受 `PFLAG_SERVICE` 保护的 `SYS_exec_bind`，使 `exec.c` 对 `/boot/*` 走只读 `initramfs`、对其他程序按 4 KiB 页粒度经 IPC 流式构建新页表；将共享协议与用户态文件系统头文件分别归位至 `src/abi/` 与 `src/include/`，达成 `src/kernel/` 下文件/VFS/块层代码与头文件清零及 `check_repo.py` 8/8 类内核 ELF 禁用符号门禁零违规。

## Prompt

~~~text
你看看 refactor/vnode-split 里面原来 exec 包围的 log 去哪了，不需要了吗

我现在希望你开始 fs 改为 xv6fsd 转移到用户态，去规划

我搞不清楚现在的依赖关系了，你整理一下

走路线A吧，你来完成第一步

这一步你要分出一个commit，总之可以细粒度提交

完成之后去继续开分支处理 ext2 和 fat32 的，你要记录你对除了文件系统本身以外其他系统部分的修改并让我 review

当你实现完了三个文件系统之后就应该将其上下的 bio 和 vfs 也移走，同样要求

最终在 kernel 内尽量不留下文件相关的，注意你要说明你的计划

非必要的测例如果在微内核里面是不合理的就直接去掉或者搬运到内核态，它测试的是什么。exec 就这样处理，走 IPC 读取程序文件
~~~
