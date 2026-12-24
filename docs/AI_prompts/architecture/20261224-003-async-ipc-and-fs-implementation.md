# 单线程异步 IPC（`AsyncCall`）与文件系统无阻塞化实现

- **日期**：2026-12-24
- **作者**：ffbecn
- **工具**：Antigravity
- **模型**：Gemini Neon (XHigh)

## 任务说明

按照 [单线程异步 IPC 与文件系统无阻塞化方案](../../architecture/async-ipc-and-fs-plan.md) 分阶段原子实现内核 `AsyncCall` 原语、用户态 `bcache` / `xv6fs_log` / `fs_server` 异步流水线化与 `vfsd` 后端异步解耦，并在双架构全量回归后提交 PR：
1. 实现零 `kalloc` 静态槽池的 `ipc_acall` / `ipc_areap` 内核原语，采用单端点严格锁序（`ep->lock -> async_lock -> p->lock`）与两阶段完成交付，补齐纯 `CAP_R` 回复端点保活、部分收割电平重装与 `ipc_close(reply_cap)` 即刻取消排空语义，在 `ipctest` 增加全套并发/COW/lazy-sbrk/exec/kill/崩溃/拓扑回归；
2. 实现双通道异步 `bcache`（`pipe_cap` 8 路写流水线 + `event_cap` 非阻塞读去重/前瞻预取/`B_ERROR` 状态）、WAL 阶段内并发写流水线以及 `fs_server` `FS_ERR_AGAIN` 延迟应答与写屏障队列，覆盖 `xv6fsd` / `ext2d` / `fat32d` 并在 `bcachetest` 中用反序批回复模拟盘验证真正并发度；
3. 拆分 `vfs_async.c` 将 `vfsd` 的读写、`getdents`、`EXEC_OP_READ`、`fstat`、`mount`/`umount` 与离线 `fsck` 全部异步化，维护共享 FD 与 `vnode` 写顺序及 `kill + umount` 排空重试，在 `fdtest` 中补充多卷并发读写、共享 FD 原子多块写与并发 `fsck` 回归验证。

## Prompt

```text
async-ipc-and-fs-plan.md，完成这个，不一定对哈，灵活调整即可
```

```text
完成后提pr
```

```text
原子提交
```
