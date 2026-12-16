# 单接收者端点归属、receiver_epoch 与 CAP_GRANT 控制面边界

- **日期**：2026-12-15
- **作者**：z0z0r4
- **工具**：Antigravity CLI
- **模型**：Gemini 4 Carbon

## 任务说明

围绕 `AUD-02`（服务崩溃原地重启时 `ep->refcnt` 保持 `> 0` 不释放通道，而旧 `ep->gen` 仅按槽位分配递增导致 `irq`、`exec`、`proc_hook` 三处跨重启 ABA 串台），从微内核第一性原理（对照 Fiasco.OC `IPC-Gate`、Mach 唯一 `Receive Right`、QNX `Channel`、Hubris 实例代次与 seL4 `CNode_Mint` 单调性）厘清通道占用计数 `ep->refcnt` 与具体接收进程实例代次 `ep->receiver_epoch` 的正交边界，将 `CAP_R` 收敛为单接收者独占归属、将 `CAP_GRANT_R` / `CAP_GRANT_W` 纯化为默认不跨 `fork()` 继承的控制面权限并强制 `badge` 单调不可伪造，同时保持 `exec_bind` 与 `proc_hook_register` 的 `CAP_W` 委托方向语义，完成双架构实现与并发回归验证。

## Prompt

````text
关于 AUD-02，你现在的 ep->gen 的调用方到底需要检测的是什么信息，我需要明确语义。既然 init 重启的时候，由于没有解析
  ep 的方式，所以希望不释放 ep，那么 refcnt 现在代表是否 ep 被占用，就不应该为0。你来思考一下

---

你觉得它和 recv_refs 有关系吗，我觉得这三个子系统需要的是绑定具体的 receiver？你再思考一下

---

我需要你去参考其他微内核来思考一个优雅的设计

---

我没有看到啥 Gate 相关的新增定义吧？你的意思是希望做成单 receiver 然后赋予 receiver_epoch，将 receiver 做成一个之后，gen 就可以具体绑定到单个 proc，然后就成立了？

---

那么 fork 的继承之类的怎么处理呢？我会要如何取舍，其他的微内核的 fork 是咋样的

---

ipctest 是无意义的，都是你自己根据我的改动写出来的。

---

也就是说可以设计出多种 ep 模型，匿名多 receiver / 或者单 receiver 喽？我希望你去参考一下，还有哪些需要 IPC 的场景可能需要多个等价 receiver，哪些场景是只可能单 receiver的，不止于现在的 xv6 里面的场景

---

那么现在的 CAP_GRANT_x 要如何处理？

---

那么你去开个分支实现，如果你有问题就应该问我来决定，而不是绕弯路实验

---

A1: CAP_N 要如何处理？
A2: 为什么要传 CAP_R，这不应该是 send 操作吗
A3: 直接带到新分支保留在工作区，不丢弃（提交时仅 stage 本次改动）

---

#32 和 #33 已经合并到 main 了吧
````
