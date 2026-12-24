# 单线程异步 IPC（`AsyncCall`）与文件系统无阻塞化方案与落地记录

本文档记录全链路文件与 I/O 子系统的阻塞审计结论、前置基础改造，以及已落地实现的 **`AsyncCall` 内核原语 + 文件系统与 VFS 单线程异步化** 完整技术规范与关键实现调整。

---

## 一、总体目标与硬性架构红线

### 1. 目标
在 **不引入多线程、不使用用户态有栈协程** 的前提下，参考 **seL4** 单线程事件驱动服务模型，消除文件系统与 I/O 服务链路中的跨服务同步阻塞（队头阻塞 / Head-of-Line Blocking），使：
1. 单个慢速外设、慢卷或长耗时操作（如大块串口输出、磁盘未命中、`bcache_flush`、WAL 提交、全盘 `fsck`）绝不冻结 `vfsd` 或无关服务；
2. 文件系统服务（`xv6fsd` / `ext2d` / `fat32d`）可向底层块驱动（`virtio_diskd`）并发流水线提交多笔块 I/O，真正喂满 `virtio_diskd` 已有的 `MAX_INFLIGHT = 8` VirtQueue 硬件槽位，同时允许缓存命中请求插队响应。

### 2. 必须遵守的仓库红线（见 [AGENTS.md](../../AGENTS.md) 与 [架构说明](README.md)）
- **单线程事件循环**：所有常驻服务保持单线程、单监听端点 `ipc_reply_recv` 主循环，通过显式轻量状态机（Continuation + `rcvid` 延迟应答）推进异步请求。
- **`ipc_cap` 严格仅限 Endpoint 通信能力**：严禁向 `CAP_*` 引入通用内核对象类型（如 `CAP_SHM`、`CAP_ASYNC` 等）。
- **IPC 热路径与清理路径零 `kalloc()`**：发送、接收、应答、异步提交、关闭与崩溃清理必须在物理空闲页为 `0`（OOM）时仍可推进，所有内核异步槽位必须采用静态定长池。
- **严格单向依赖 DAG（`EIPC_TOPO`）**：`vfsd (110) -> {consoled, *fsd} (120) -> {uartd, virtio_diskd} (130)`；任何请求提交（含异步调用）只能向更高 `topo_tier` 的下游发起，下游仅以非阻塞通知/内核完成事件上行唤醒上游。
- **诚实故障隔离（1:1 完结保证）**：绝不静默重放半截非幂等写操作，也绝不因下游崩溃静默丢失已提交的异步请求导致上游缓冲区泄漏。

---

## 二、当前阻塞现状与已完成的前置改造

### 1. 已完成的前置工作

| 阶段 | 分支 | 已解决问题 | 核心机制 |
| :--- | :--- | :--- | :--- |
| **前置 1：控制台 TX 单线程异步化** | `feat/async-console-tx` | 消除 > 4 KiB 控制台写导致 `uartd` 扣包、`consoled` 与 `vfsd` 串联挂死在 `BLOCKED_REPLY` 的全局冻结问题 | `uartd` / `consoled` 改为永不阻塞写（满时立即回 `UART_AGAIN` / `CONSOLE_AGAIN`），TX 中断排空至低水位 `TX_LOW_WM` 后通过 `CAP_N` 级联触发 `CONSOLE_NOTIFY_UART_TX -> VFS_NOTIFY_CONSOLE_TX`，驱动 `vfsd` 的 `WAIT_CONSOLE_WRITE` 延迟应答队列 |
| **前置 2：每进程地址空间锁 `mm_lock`** | `feat/proc-mm-lock` | 为 `AsyncCall` 在途期间“调用方继续运行 + 服务端跨核并发执行 `ipc_grant_copy`”提供 SMP 页表并发安全 | 在 [proc.h](../../src/kernel/include/proc.h) 引入 `proc::mm_lock`（锁序：`ep->lock -> p->lock -> p->mm_lock -> pmem_q_lock / kmem.lock`），收敛 [uvm.c](../../src/kernel/mm/uvm.c) 至 `uvm_resolve_kva_locked()`，按单页（`<= 4 KiB`）持锁原子完成页表解析/缺页/COW 拆分与直映 RAM 拷贝，覆盖 `sbrk`、`fork`、`exec`、`exit`、`pmem`、`dvmmap` 与双架构 Stale-TLB 刷新 |

### 2. 仍待解决的两处同步阻塞链路

1. **`*fsd`（`bcache`）$\leftrightarrow$ `virtio_diskd` 阻塞**：
   - [virtio_diskd.c](../../src/user/srv/virtio_diskd.c) 本身已是单线程异步驱动（`MAX_INFLIGHT = 8` + `waiters[80]` + `VIRTIO0_IRQ` 驱动 `rcvid` 延迟应答）。
   - 但 [bcache.c](../../src/user/lib/bcache.c) 的 `bcache_ipc_io_batch()` 使用同步 `ipc_call_grant()`，导致每个 FS 守护进程同一时刻队列深度恒为 `1`：`bcache_flush()`、WAL 多批落盘、连续大文件读无法流水线化，且磁盘未命中期间整个 `*fsd` 睡眠，缓存命中的请求无法进入 [fs_server.c](../../src/user/srv/fs_server.c)。
2. **`vfsd` $\leftrightarrow$ `*fsd` 阻塞**：
   - [vfs_fs.c](../../src/user/srv/vfs_fs.c) 所有 `FS_OP_*` 调用以及 [vfsd.c](../../src/user/srv/vfsd.c) 的 `handle_read` / `handle_write` / `handle_getdents` 分块循环均为同步 `ipc_call*`。
   - 任一后端执行慢读写或全盘 `FS_OP_FSCK` 时，整个 `vfsd` 挂在 `BLOCKED_REPLY`，连带阻塞其他健康挂载卷、内存管道、控制台以及内核代发的 `PROC_HOOK_FORK` / `PROC_HOOK_EXIT` / `EXEC_OP_*`。

---

## 三、下一步任务 1：内核 `AsyncCall` 原语设计与实现规范

### 1. 为什么选择 `AsyncCall`（而非仅用 1-bit `ipc_notify`）？
`ipc_notify` 是按位或（`|=`）的 64 位粘性位图，多次触发会自动折叠，无法携带多路并发请求所需的 `{ cookie/req_id, ipc_ret, reply.status, reply.data[] }`。通过内核 `AsyncCall` 将调用方从“单槽阻塞 `Call`”扩展为“多槽非阻塞异步 `Call`”，可以**无需共享内存、且让被调服务端（`virtio_diskd`、`*fsd`）保持 100% 零代码改动**。

### 2. 内核数据结构与 `rcvid` 编码（[ipc.h](../../src/kernel/include/ipc.h) / [ipc.c](../../src/kernel/ipc/ipc.c)）

1. **静态异步请求槽池（零 `kalloc`）**：
   - 定义全局静态数组 `static struct ipc_async_slot async_pool[NIPC_ASYNC]`（例如 `64` 或 `128` 槽），并限制单进程最大并发在途槽数（例如 `NIPC_ASYNC_PER_PROC = 16`），防止单进程耗尽全局池。
   - 每槽独立持有：
     - 状态：`ASYNC_FREE` / `ASYNC_QUEUED`（在目标 `ep->sendq` 中）/ `ASYNC_IN_SERVICE`（已被 Server `recv` 领走）/ `ASYNC_COMPLETED`（已挂入 `reply_ep` 完成队列）/ `ASYNC_CANCELLED`（调用方已 `exec`/`exit`）
     - 身份与路由：`struct proc *caller`、`struct ipc_endpoint *target_ep`、`struct ipc_endpoint *reply_ep`、`uint64 reply_ep_epoch`、`struct proc *replier`、`uint64 caller_gen`、`uint64 cookie`
     - 独立授权窗口：`struct ipc_grant grants[NIPC_GRANTS]`、`int ngrants`、`int grant_in_use`
     - 消息载荷：`struct ipc_request_msg req_buf`、`struct ipc_reply_msg reply_buf`、`int ipc_ret`
     - 侵入式队列指针：用于串联进 `target_ep->sendq`（与同步 `struct proc` 节点统一排队或双链按序出队）以及 `reply_ep` 的完成链表 `compq_head/tail`。
2. **`rcvid` 低 1-bit 区分编码（Server 端完全透明）**：
   - 升级 `bind_reply_*` 与 `decode_rcvid()`：
     - `bit 0 == 0`：同步调用 `(gen << 8) | (proc_idx << 1) | 0`
     - `bit 0 == 1`：异步槽 `(gen << 9) | (async_idx << 1) | 1`（保留 55 位 Server 单调递增 `ipc_reply_gen` 防 ABA）
   - Server 依然通过 `ipc_reply_recv` 收到普通 `ipc_request_msg` 和 `rcvid`，照常调用 `ipc_grant_read(rcvid, ...)`、`ipc_grant_write(rcvid, ...)`、`ipc_reply(rcvid, &rep)`，无需区分调用方是同步还是异步（仅 `ipc_grant_cap` 对异步 `rcvid` 直接返回 `EIPC_INVAL`）。

### 3. `grant` 跨核安全与生命周期契约（基于已落地的 `mm_lock`）

1. **`do_ipc_grant_copy()` 异步分支**：
   - 当 `rcvid` 解码为异步槽 `slot` 时，加锁校验：`slot->state == ASYNC_IN_SERVICE && slot->replier == self && slot->caller_gen == gen && !READ_ONCE(slot->caller->killed)`，校验 `gslot < slot->ngrants`、读写权限与偏移边界。
   - 置 `slot->grant_in_use++` 后释放槽锁，调用 `uvm_copy_between(dst_p, dst_va, src_p, src_va, len)`（内部已由 `lock_two_mm` 逐页保护）。
   - 拷贝返回后 `slot->grant_in_use--`；若降为 `0` 且 `slot->caller` 正在等待排空则 `wakeup`。
2. **`exec()` / `exit()` 图像清理排空（`ipc_proc_clear_image`）**：
   - 在 [exec.c](../../src/kernel/core/exec.c) 切换释放 `oldpagetable` 之前、[proc.c](../../src/kernel/core/proc.c) `kexit()` 释放地址空间之前，都会调用 `ipc_proc_clear_image(p)`。
   - 必须在 `ipc_proc_clear_image(p)` 中：
     1. 取消 `p` 拥有的所有异步槽：`ASYNC_QUEUED` 直接从 `target_ep->sendq` 摘除释放；`ASYNC_IN_SERVICE` 置为 `ASYNC_CANCELLED`；`ASYNC_COMPLETED` 直接回收；
     2. 若任一槽 `slot->grant_in_use > 0`，睡眠等待其归零后再返回，确保 `oldpagetable` 销毁时绝无在途跨空间拷贝。
   - 同时当 `reply_ep` 的 `CAP_R` 关闭或 `ep_reset_receiver_image` 推进 `receiver_epoch` 时，自动清理绑定在旧 `reply_ep_epoch` 上的残留完成项。
3. **Server 崩溃时的 1:1 完结保证**：
   - 当目标 Server 退出、`exec` 或关闭 `CAP_R`（触发 `ep_wake_dead_queues` / `cancel_all_pending_callers`）时，属于存活 `caller` 的异步槽**绝不能静默丢弃**，必须将 `slot->ipc_ret = EIPC_DEAD` 转入 `slot->reply_ep->compq` 并唤醒 `caller`，保证用户态挂出的缓冲区（如 `bbuf->data`）100% 能收回所有权。
4. **用户态缓冲区约定**：
   - 与 `io_uring` 一致：用户态把某块缓冲区挂入 `ipc_acall` 的 `grants` 后，在收到该 `cookie` 的完成事件前不得复用该缓冲区。

### 4. 系统调用与完成接口选型（注意内核 `argraw` 最多 6 个参数 `a0..a5`）

必须显式分离 **IPC 传输结果 `ipc_ret`（`EIPC_OK` / `EIPC_DEAD`）** 与 **服务端业务状态码 `reply.status`**（避免 `EIPC_DEAD == -2` 与业务层 `-2` 状态码冲突）。推荐采用 **方案 A**：

- **方案 A（推荐）：通知位门铃 + 独立 `ipc_areap` 批量收割（保持 `ipc_request_msg` 纯洁不混装 Reply）**
  ```c
  struct ipc_async_done {
    uint64               cookie;    // 提交时传入的关联标识
    int                  ipc_ret;   // EIPC_OK (0) 或 EIPC_DEAD (-2)
    int                  reserved;
    struct ipc_reply_msg reply;     // status + data[IPC_MSG_WORDS]
  };
  _Static_assert(sizeof(struct ipc_async_done) == 56, "ipc_async_done size");

  // 提交异步调用（6 参数，永不阻塞；要求 target_cap 具 CAP_W 且满足 EIPC_TOPO，reply_cap 具本进程 CAP_R）
  // 完成时自动挂入 reply_cap 的 compq 并置位 IPC_NOTIFY_ASYNC 唤醒 ipc_reply_recv()
  int ipc_acall(int target_cap, int reply_cap, uint64 cookie,
                const struct ipc_request_msg *req,
                const struct ipc_grant *grants, int ngrants);

  // 非阻塞批量收割已完成项：返回实际取出的条数 (0..max_n)，或 < 0 错误码
  int ipc_areap(int reply_cap, struct ipc_async_done *out, int max_n);
  ```
  - *优势*：`ipc_request_msg`（96 B）与 `ipc_reply_msg`（40 B）完全正交不混用；8 笔磁盘 I/O 同时完成只需 **1 次 `ipc_areap`** 批量拷出；调用方通过 `max_n` 控制单轮收割预算，防止高频完成事件饿死 `sendq` 请求；因为 `notify_pending` 在 `do_ipc_recv_inner` 中是 Priority 1（高于 `sendq`），即使 `sendq` 塞满新请求也绝不会阻塞在途完成通知导致死锁。
- **方案 B（备选）：`ipc_reply_recv` 直接返回 `IPC_TAG_REPLY`**
  - 仅新增 `ipc_acall` 1 个系统调用；将 `compq` 作为 `do_ipc_recv_inner` 的 Priority 2（排在 `notify_pending` 后、`sendq` 前），扩充 `ipc_request_msg` 增加 `cookie`、`reply_ret`、`reply_status` 字段（112 B）。单笔省 1 次 `areap` 陷入，但多笔完成需逐笔陷入且混用请求/应答结构。

### 5. `ipctest` 必测回归用例（[ipctest.c](../../src/user/tests/ipctest.c)）
1. 单服务端并发 8~16 笔 `ipc_acall` 乱序 `ipc_reply` + 读写双向 `grant` 校验；
2. 在途 `ipc_acall`（含跨页 lazy `sbrk` 页）与调用方并发 `sbrk(+n)` / `sbrk(-n)` 压力竞态（验证 `mm_lock` 无 UAF / 无 Panic）；
3. 在途 `IPC_GRANT_W` 异步调用期间调用方 `fork()` 并写同页相邻变量（验证父进程收到正确回写数据且子进程 COW 页未被污染）；
4. 调用方在 `ipc_acall` 排队态与服务中态分别执行 `exec()` / 被 `kill()`（验证 `grant_in_use` 排空与槽位零泄漏）；
5. 服务端在请求排队态与已 `recv` 未 `reply` 态崩溃退出（验证调用方 100% 收到 `ipc_ret == EIPC_DEAD` 完成项）；
6. 分层进程逆向/同层 `ipc_acall` 返回 `EIPC_TOPO`、非本进程 `CAP_R` 返回 `EIPC_PERM`、超出在途配额返回 `EIPC_BUSY`。

---

## 四、下一步任务 2：`*fsd`（`bcache` + `fs_server`）$\leftrightarrow$ `virtio_diskd` 异步化

在 `ipc_acall` 就绪后，`virtio_diskd` **无需任何修改**，直接改造 `*fsd` 侧：

1. **异步流水线 `bcache`（[bcache.h](../../src/user/lib/bcache.h) / [bcache.c](../../src/user/lib/bcache.c)）**：
   - 先落地**单操作内多块并发提交**（收益立竿见影、改动最小）：
     - `bcache_flush()`：按 `BLK_MAX_IO_BLOCKS`（8 块）拆分多个独立 stage 槽，一次性通过 `ipc_acall` 连发最多 8 批写请求喂满 `virtio_diskd`，再统一收割完成结果；
     - [xv6fs_log.c](../../src/user/srv/xv6fs_log.c)：严格保留 WAL 4 阶段屏障顺序（`write_log` $\rightarrow$ `write_head` commit $\rightarrow$ `install_trans` $\rightarrow$ `write_head` clear），将**同一阶段内部**的多个 8 块批次改为 `ipc_acall` 并发提交，阶段末尾屏障收割。
   - 再演进为**非阻塞槽位状态机**：
     - `struct bbuf` 增加 `io_state`（`B_IDLE` / `B_READING` / `B_WRITING`）与等待者链表（同一 `blockno` 的并发读未命中自动合并为 1 次 `ipc_acall`）。
2. **`fs_server` 延迟应答状态机（[fs_server.h](../../src/user/srv/fs_server.h) / [fs_server.c](../../src/user/srv/fs_server.c)）**：
   - 引入类似 `vfsd` 的 `FS_DEFERRED` 返回约定与固定大小挂起表 `fs_waiters[]`（保存客户端 `rcvid` 与请求推进偏移）；
   - 当 `FS_OP_READ` / `FS_OP_LOOKUP` / `FS_OP_STAT` 等遇到 `bcache` 未命中时，发出 `ipc_acall(BLK_OP_READ)` 后挂起 `rcvid` 并立即返回 `ipc_loop_next()`，使后续到达的缓存命中请求无需排队等待磁盘；收到异步完成通知并 `ipc_areap` 填好 `bbuf` 后继续推进挂起项并最终 `ipc_loop_reply(rcvid)`。

---

## 五、下一步任务 3：`vfsd` $\leftrightarrow$ `*fsd` 单线程异步解耦

将 [vfs_fs.c](../../src/user/srv/vfs_fs.c) 与 [vfsd.c](../../src/user/srv/vfsd.c) 对后端 `*fsd` 的耗时调用改为基于 `ipc_acall` + `VFS_DEFERRED` 的两阶段推进：
1. **优先解耦长耗时与数据读写操作**：`VFS_OP_FSCK`、`VFS_OP_MOUNT` / `VFS_OP_UMOUNT`、`VFS_OP_READ` / `VFS_OP_WRITE` / `VFS_OP_GETDENTS`、`EXEC_OP_READ`；
2. **卷级并发与互斥边界**：
   - `mount` / `umount` / `fsck` 仅通过每卷状态（`MOUNTING` / `MOUNT_UNMOUNTING` / 卷忙标志）互斥**同一目标卷**上的请求，绝不阻塞其他挂载卷、`VF_PIPE`、`VF_CONSOLE` 以及 `PROC_HOOK_FORK` / `PROC_HOOK_EXIT`；
   - 注意保持 `vnode` / `dentry` 在异步挂起期间的引用计数（`vdup` / `dget`）直至异步回调收尾时再 `vput` / `dput`，并在调用方被中途 `kill`（`handle_hook_exit`）时正确清理或标记孤儿请求。

---

## 六、分层验证清单

每完成一个子阶段，按以下门禁递进验证：
1. **Tier 0（每次修改必跑）**：
   ```bash
   make -C src ARCH=riscv kernel/kernel fs.img && make -C src ARCH=loongarch kernel/kernel fs.img
   python3 .github/scripts/check_repo.py
   ```
2. **Tier 1（子系统回归）**：
   ```bash
   python3 tests/runner/run_parallel.py --suites microkernel smp baseline
   ```
   （修改文件系统后端或 VFS 时一并加跑 `public_vfs ext2 fat32 semantics error fsck mount_lifecycle remount_io mount_storm crash`。）
3. **Tier 2（合入 `main` 前全量 28 目标双架构回归）**：
   ```bash
   make verify-all
   ```

---

## 七、落地实现状态与关键工程调整

上述三项任务已全部在 `feat/async-ipc-and-fs` 上分步原子实现并通过双架构全量回归：

1. **任务 1：内核 `AsyncCall` 原语（[ipc.h](../../src/kernel/include/ipc.h)、[ipc.c](../../src/kernel/ipc/ipc.c)、[ipctest.c](../../src/user/tests/ipctest.c)）**
   - 采用方案 A（`SYS_ipc_acall = 61` + `SYS_ipc_areap = 62` + `IPC_NOTIFY_ASYNC = (1ULL << 63)` + 56 B `struct ipc_async_done`），静态槽池 `NIPC_ASYNC = 128`、单进程上限 `NIPC_ASYNC_PER_PROC = 16`；
   - 统一 8 位低位 `rcvid` 编码（`bit 0` 区分同步/异步，`bits 1..7` 统一承载 `0..127` 索引，高位保留 56 位 `ipc_reply_gen`），`ep->sendq` 使用轻量 `ipc_sq_node` 统一维护同步与异步请求严格 FIFO；
   - 确立严格单端点锁序 `ep->lock -> async_lock -> p->lock`（绝不同时持有两把 `ep->lock`），引入 `ASYNC_COMPLETING` / `ASYNC_DETACHING` 两阶段交接彻底消除锁反转与丢失唤醒；
   - `ep_has_potential_producers_locked()` 纳入 `async_inflight_refs` 与 `compq_head`，使纯 `CAP_R` 私有回复端点可直接等待 `ipc_acall` 而不误报 `EIPC_DEAD`；`ipc_areap()` 在部分收割后自动重装 `IPC_NOTIFY_ASYNC`、排空后清除该位防止空转；`ipc_close(reply_cap)` 与 `ipc_proc_clear_image()` 同步取消并排空绑定槽位与 `grant_in_use`，即刻归还配额。
2. **任务 2：`*fsd`（`bcache` + `xv6fs_log` + `fs_server`）异步化（[bcache.c](../../src/user/lib/bcache.c)、[xv6fs_log.c](../../src/user/srv/xv6fs_log.c)、[fs_server.c](../../src/user/srv/fs_server.c)、[bcachetest.c](../../src/user/tests/bcachetest.c)）**
   - 为 `bcache` 提供双通道异步挂载 `bcache_attach_async(bc, event_cap, pipe_cap)`：专用 `pipe_cap` 支撑 `bcache_flush()` / `bcache_write_contig()` / `bcache_write_runs()` 及 `xv6fs_log.c` `write_log()` / `install_trans()` 阶段内最多 `BCACHE_PIPE_SLOTS = 8` 批并发写流水线（严格保持 WAL 四阶段屏障）；`event_cap`（即 `fs_srv->recv_cap`）支撑 `bcache_try_read()` / `bcache_prefetch()` 非阻塞冷读、同块去重与临时 `B_ERROR` 错误传播（避免错误重试死循环）；
   - `fs_server` 增加 `FS_ERR_AGAIN` 挂起表 `waiters[32]` 与 `deferred[32]` FIFO 写屏障队列，使三大后端（`xv6fsd` / `ext2d` / `fat32d`）的并发 `FS_OP_READ`（及 `xv6fsd` `FS_OP_LOOKUP`）异步推进且缓存命中 / `FS_OP_STAT` / `FS_OP_PING` 可插队响应，写/变更/卸载操作则无丢失有序等待活跃读批完成后原子执行。
3. **任务 3：`vfsd` 异步解耦（[vfs_async.c](../../src/user/srv/vfs_async.c)、[vfsd.c](../../src/user/srv/vfsd.c)、[vfs_mount.c](../../src/user/srv/vfs_mount.c)、[fdtest.c](../../src/user/tests/fdtest.c)）**
   - 拆分独立模块 `vfs_async.c`（16 个并发异步槽 + 独立 16 KiB 暂存缓冲 + 64 槽背压/串行等待队列 `pending_q`），将 `VFS_OP_READ` / `VFS_OP_WRITE` / `VFS_OP_GETDENTS` / `EXEC_OP_READ` / `VFS_OP_FSTAT` / `VFS_OP_MOUNT` / `VFS_OP_UMOUNT` / `VFS_OP_FSCK` 全部改为基于 `ipc_acall` + `VFS_DEFERRED` 的非阻塞推进；
   - 保留每 `vfs_file` `io_busy`（共享 FD 偏移顺序）、每 `vnode` `write_busy` / `io_inflight`（写原子性与 `O_TRUNC`/`stat` 一致性）、每卷 `fsck_busy` / `MOUNTING`（挂载点防删与卷级互斥），并在进程中途被杀后由 `vfs_umount_prepare()` 对仅剩排空态 `aborted` 请求的挂载点自动挂起重试，避免 `kill + wait + umount` 误报 `EBUSY`。
