# IPC 依赖拓扑分层与同步阻塞快速截断机制

- **日期**：2026-12-17
- **作者**：z0z0r4
- **工具**：Antigravity CLI
- **模型**：Gemini 4 Carbon

## 任务说明

评估在纯机制微内核中引入进程依赖拓扑层级截断阻塞 IPC 调用的边界问题，将拓扑层级唯一收敛绑定在进程 `struct proc::topo_tier` 上并实行一次性写入锁定（Write-Once）与 `[1..99]` 用户域 / `[100..255]` `init` 专属服务域硬隔离（不增加额外进程状态字段，提供正交进程原语 `proc_set_tier` / `proc_get_tier` + IPC 错误码 `EIPC_TOPO`），同时精确处理内核代发 `ipc_kcall` 路径（存活期 `fork`/磁盘 `exec` 继承 `myproc()->topo_tier` 截断防死锁、`kexit()` 关闭全部能力清空入边后通过自证零存活能力的 `ipc_kcall_teardown` 投递 `PROC_HOOK_EXIT` 回收）（见[微内核架构说明](../../architecture/README.md)）。

## Prompt

~~~text
添加进程依赖拓扑表，为每个进程赋予一个优先级，然后在 IPC call 等阻塞操作的时候，直接截断。你看看具体来说有什么阻碍
~~~

~~~text
实现方案 A
~~~

~~~text
然后我希望你顺便找出会不会还有哪条路径出现了问题，以及 kernel 路径又要如何处理
~~~

~~~text
你的 tier 到底绑定到哪个地方的？为什么是 ipc set tier
~~~

~~~text
应该绑定到进程上面
~~~

~~~text
但是 kernel 也可以调用 IPC，这样的话要如何处理
~~~

~~~text
notify 并不是阻塞命令，需要考虑拓扑吗？以及我不希望在 proc 再添加 ipc_exiting，有没有好的方案
~~~

~~~text
用 1
~~~

~~~text
现在 tier 是可以随意修改的，起得到防御效果吗？我希望的是减少 AUD 里面那些潜在的 IPC 死锁
~~~

~~~text
有除了测试以外，需要在用户态 set tier 的可能场景吗
~~~

~~~text
那么你走方案 B 吧
~~~
