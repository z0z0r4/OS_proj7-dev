# 纯能力化中断（IRQ Cap）与 MPSC 单接收者端点重构

- **日期**：2026-12-10
- **作者**：z0z0r4
- **工具**：Antigravity CLI
- **模型**：Gemini 4

## 任务说明

针对引入 `init` 服务崩溃监管重启后暴露出的“通信端点引用计数（`ep->recv_refs`）与基于进程 PID 的硬件中断授权（`irq_grant` / `irq_proc_exit`）生命周期语义耦合”以及合并异步通知位图（`notify_pending`）端点下多接收者队列（`recvq`）的语义冗余问题，参考 seL4、Fiasco.OC、QNX 与 Zircon 的微内核设计分两步完成正交重构：
1. **硬件与虚拟中断彻底能力化（`CAP_TYPE_IRQ`）**：在统一进程能力表 `p->ipc_caps[]` 中引入独占中断能力 `CAP_TYPE_IRQ` 与 `SYS_irq_cap_create`，彻底移除基于裸 PID 的 `SYS_irq_grant`、`irq_auth_owner[]` 全局进程授权表以及 `proc.c` 中的跨层钩子 `irq_proc_exit()` / `irq_authority_release()`；`init` 在 `fork_svc` 前直接铸造并传递 `irq_cap` 给 `uartd` / `virtio_diskd`（从根源上消除 `spawn_service` 与 `irq_grant` 之间的 SMP 启动竞态），驱动退出关闭最后一份 `CAP_TYPE_IRQ` 引用时自动屏蔽中断控制器、拆除路由并归还独占线，与 `init` 保活 `svc_eps[]` 完全正交；
2. **IPC Endpoint 收敛为严格单接收者（MPSC）模型**：移除 `struct ipc_endpoint` 中闲置的 `recvq_head`/`recvq_tail` 多接收者队列，改为单活动接收者绑定（`recv_owner`）与单阻塞槽（`receiver`），拒绝并发多进程争抢同一端点的消息与 `notify_pending` 位图（返回 `EIPC_BUSY`），同时在原接收者关闭 `CAP_R` 后允许重启后的新服务进程平滑接管同一端点。

## Prompt

~~~text
irq_proc_exit 之前进程退出 HOOK 的时候没有释放 irq 吗？你看看哪条路径有处理它

irq 绑定的对象是不是有语义问题，绑定的到底是 ep 然后分发给 recv，还是绑定服务进程

commit 里面是哪一个在处理这个问题的，我现在要重新设计了，你指出一下

有任何的地方用到了单个 ep 绑定多个 recv 吗？我指的是实际上的使用，现在设计上是允许的
[附初筛结论]
你验证一下这个

如果是这样的话，考虑一下是不是应该删去多个 recv 的构架，以及我应该为 irq 绑定 proc 还是 ep 还是 cap，思考 6 种设计可能

参考一下其他微内核 IPC 的实现呢？

那么你去实现它，先实现 2 然后再 实现 1
~~~
