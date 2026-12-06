# 微内核无内核 FD 架构探索与中心化 `vfsd` + 生命周期 Hook 实现

- **日期**：2026-12-04
- **作者**：z0z0r4
- **工具**：Antigravity CLI
- **模型**：Gemini 4

## 任务说明

围绕彻底移除内核 `p->ofile[NOFILE]`、`file.c`、`pipe.c`、`console.c`、`uart.c` 与内核态设备代理层（避免每次 FD 操作先陷入内核走专门 proxy 层）的架构演进目标：
1. 对比微内核处理 POSIX FD 路由、共享偏移与进程崩溃引用计数回收的两条主线（内核通用句柄/对象计数通知 vs 纯 IPC + 中心化 `vfsd` + 进程生命周期 Hook），明确通用句柄对象与纯 IPC 传输层的解耦边界；
2. 基于 `696f1695` 落地纯 IPC + 中心化 `vfsd` 路线（`feat/fd-central-vfsd`）：内核 IPC 保持纯粹，仅附加不可伪造 `sender_pid` 并在 `kfork`/`kexit` 提供无竞态 `VFS_HOOK_FORK` / `VFS_HOOK_EXIT` 钩子；
3. 将串口与终端拆分为两个独立常驻服务 `uartd`（`dvmmap` + `irq_bind` 硬件收发）与 `consoled`（行规程与异步就绪通知），由 `vfsd` 统一托管每进程 FD 表、打开文件计数、共享偏移与内存管道，并将过渡期磁盘 inode 访问完全物理隔离至独立的 `src/kernel/kfs_tmp.c` 以便后续整体替换为用户态文件系统。

## Prompt

~~~text
我希望替代掉现在扭曲的 proxy 机制，直接去掉 ofile 机制，将其替代为 cap 的操作。例如 open 时，从 proc 的 fsd 根 cap mint 一个 cap 出来，针对这个 open session，然后 write read 的时候 fd 替换为 cap 号，在用户态发出 ipc_call，你看看有啥问题吗，还有哪些 fd 场景没考虑到。这是我的基础思路，你看看为了去掉 fd 机制，避免一切与 fd 有关的内容都得先陷入内核单独写 proxy 层，还需要做设计哪些承接 fd 的功能

第一点完全可以，第三点我需要更好的方案，第二点我需要你详细说明现在的机制，哪些地方是做回收，refcnt的，方便我思考如何无fd完成这些任务

有微内核是保留 fd 机制的吗？

• 内核帮你兜底的 3 件事：fork() 自动复制、exec() 自动保留（并处理 O_CLOEXEC）、进程正常或异常退出时内核自动给服务端发 _PULSE_CODE_DISCONNECT 脉冲通知清理 session。 具体说一下这个。我觉得fork的时候改为重新复制一样的 cap 怎么样，但是incr ref？

参考这个对话记录，我需要你分别实现这两条路线，在两个新分支实现，忽略 main 696f169528e26169ac4311a108d16b18998927f3 以后的所有提交，从这个commit开始
注意：我不需要你实现 vitrio_disk 驱动或者是任何文件系统的用户态，我只需要你先能处理好 fd 相关的就行，如果你觉得实现 uartd 和 consoled 有助于提供一个具体的使用，那就可以实现
我需要你先根据本地 xv6 的情况具体做出计划给我，让我审核

uartd 与 consoled 分开服务。硬盘文件的操作只要不过多影响我的实验验证就好，能用就行。路线一直接扩展 NOIPC 就好。
后续我会抛弃你现在写的临时的，硬盘相关的东西从头开始转移到用户态

不应该叫 IPC_gate，而是 ipc_obj，你去修改文档。话说你觉得这个 obj 和 ipc 真的要绑定在一起吗？不如抽象成一个单独的 handler？之类的？
我觉得它和 IPC 之间没有必然关系

只做路线二吧，你去实现
~~~
