# 单线程异步 I/O 阻塞审计、控制台异步 TX、`mm_lock` 与 `AsyncCall` 架构设计

- **日期**：2026-12-24
- **作者**：z0z0r4
- **工具**：Antigravity
- **模型**：Gemini Helium (High) / Gemini Carbon (Medium)

## 任务说明

围绕“不引入多线程、参考 seL4 在单线程下实现文件系统与外设异步化”的目标，对全链路（`vfsd`、`consoled`、`uartd`、`*fsd`、`bcache`、`virtio_diskd` 与内核 IPC/VM）开展阻塞点排查：
1. 定位并优先修复控制台写路径（`vfsd -> consoled -> uartd`）在 > 4 KiB 写入时三级串联挂死在 `BLOCKED_REPLY` 的全局冻结问题，改为非阻塞 `UART_AGAIN` / `CONSOLE_AGAIN` + 低水位 `CAP_N` 通知 + `vfsd` `WAIT_CONSOLE_WRITE` 延迟应答泵（`feat/async-console-tx`）；
2. 分析 `blk` 层“下层 `virtio_diskd` 已单线程异步、上层 `bcache` 仍同步阻塞”的结构断层，对比 seL4 sDDF 共享内存环（`Notify + Notify`）与纯消息 `AsyncCall` 两条 IPC 演进路线，确立基于 `AsyncCall` 的统一纯消息异步方案；
3. 识别出 `AsyncCall` 在途期间调用方继续运行引发的 4 类 SMP 页表竞态（`sbrk(-n)` UAF、并发缺页/COW `remap` panic、`fork` COW 撕裂、`exec`/`exit` 换页表悬空），率先在 `feat/proc-mm-lock` 落地每进程 `proc::mm_lock` 逐页原子解析拷贝保护，并将后续 `AsyncCall` 与文件系统异步化完整技术方案导出为交接文档。

## Prompt

```text
检查文件系统相关的是否能够做到异步，有无不应该的阻塞。我不希望实现多线程，所以务必确保单线程下异步，参考seL4
```

```text
详细说明第一步
```

```text
我需要你给我完整的调用流程，对于 console 的从 open 到 write 到 close，记录什么，如何传递数据。我现在先不需要你完成 console 的 RW 直通
```

```text
按照这个列表，那么之前是哪一步阻塞了
```

```text
那么你可以去实现了，你从main拉取更新之后，开一个分支实现
```

```text
blk 层的现状是什么呢？我其实也不了解
```

```text
现在 virtio 的模式是 recv reply，配合的是 call。如果你希望做成异步，是要改成怎么样的模式呢？
```

```text
也就是说你要改成 notify + notify 的异步模式？我现在考虑到是IPC的设计，你可以忽略多余的细节内容
```

```text
我记得你已经实现过一些异步模型了？UART 现在是怎么做的？关于你的共享内存这一块我还需要了解，这个设计模式需要共享什么信息？
```

```text
也就是说现在 notify 模型是一次 call 一次 notify，代价是它没法传递超过 notify 本身以外的信息，恰好 uart 只需要这个，所以就能完成？
```

```text
没错，我需要实现 asyncall
重点在于 grant 部分要如何实现
```

```text
你先去实现 mm_lock，然后考虑接口
```

```text
导出我的目标到 .md 我要把这个任务交给别人
去开 PR
```
