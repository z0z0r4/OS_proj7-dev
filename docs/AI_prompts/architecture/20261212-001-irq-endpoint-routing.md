# IRQ 路由与 Endpoint Capability 的边界

- **日期**：2026-12-12
- **作者**：HyacinthHaru
- **工具**：Codex
- **模型**：GPT-6

## 任务说明

评审 `refactor/irq-cap-and-mpsc-ipc` 的 IRQ 授权改动。在 Capability 仅表示 IPC Endpoint 访问权的前提下，讨论中断投递、驱动接管和服务重启时的路由生命周期。

## Prompt

~~~text
我想知道的是，我之前的设计是想要让 irq 绑定 ep，和其它进程一样使用 cap 来完成，现在反而增加了一个 cap type ，这是怎么回事，设计理由是？我需要 review

之前 irq 变成会绑定 proc，我觉得设计不统一

我设计的是&#x20;

> Capability 是对 IPC Endpoint 的访问凭证。 你看看如何设计

都是先调用 `irq_enable()`，然后才进入第一次 `ipc_recv()`。
既然显然应该咋样呢？

以及我不需要 recv owner 和 receiver，添加&#x20;
```c
  int recv_waiting;
```
就好了

我的意思是直接从&#x20;
```c
recv_waiting
```

判断是否在等待，然后从 receiver 这个字段获取该进程

你不是要添加 claim 的吗？

那么这样 claim 之间可能会互相竞争了吧？现在允许有多个 r cap，但是只有一个 receiver

其它 ipc 微内核是怎么样的，允许多个 receiver 吗？对于中断这种不能随机分配 receiver 的又是如何处理的

那么在处理单 receiver ipc 之前，先忽略它。我只需要你先设计 irq 的处理方式就好了，按照主线上的来做，看看如何才能让 irq 绑定 ep 而不是 proc，你来重新处理

你觉得是应该固定 irq 到 ep 好，还是固定 proc  对 irq的管理权限好呗？

那么你去新开分支来实现它，告诉我你的核心改动

从 main 分支开始

我希望你删掉 `service_refs`。正常驱动退出之前应该关闭 irq，但是如果是非正常退出那就不管。但是让驱动在启动的时候去处理这个问题，完成初始化。你看看

我还需要你去掉 service bits，既然 cap 是 init 分配的，为什么会有普通进程的问题，你的意思是不信任驱动程序？我认为驱动是可以信任的，你不需要额外做这些，去掉它
~~~
