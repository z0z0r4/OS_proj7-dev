# 用户态进程管理（`procd`）拓扑论证与 `FROZEN` 预启动能力装配落地

- **日期**：2026-12-25
- **作者**：z0z0r4
- **工具**：Antigravity
- **模型**：Gemini Carbon

## 任务说明

围绕将进程管理迁出内核、消除内核向 `vfsd` 逆向同步回调（`proc_hook` 与 `exec_bind`）的架构演进开展多档方案与跨界调用开销论证，并按“先稳固 `main`、分步解耦”策略优先在纯 `proc` 模型下落地一等公民 `FROZEN` 预启动装配机制（见 [微内核架构说明](../../architecture/README.md)）：
1. 论证 `procd (tier=105) -> vfsd (tier=110)` 单向无环拓扑、`SYS_exit` 直陷内核非阻塞通知与 Linux `point_of_no_return` `execve` 原地重置语义（免除游离 `VSpace` 暂存池）；
2. 在不提前引入 `procd`/`task` 概念的前提下，于 `struct proc` 引入 `FROZEN` 初生未调度态及 `fork_frozen(FORK_SVC | FORK_CLEAN_CAPS)`、`ipc_cap_grant(pid, ...)`、`proc_resume(pid)` 原语，将远程 `proc_set_tier`、`dev_grant`、`irq_grant` 统一收紧至 `FROZEN` 目标；
3. 彻底移除 `init` 与测试套件中的一次性引导端点握手、`close_all_except_list()`、`SYS_ipc_call_caps`、`SYS_ipc_grant_cap`、`SYS_fork_svc` 以及内核逆向等待边补丁 `ipc_inverted_wait` / `ipc_inverted_waiters`。

## Prompt

```text
现在我希望将进程管理搬出内核，免去之前的内核向 vfsd 的注册通知，这破坏了依赖拓扑，你看看应该如何处理
```

```text
在这之前，proc_hook 需要访问 vfsd，那么 vfsd 需要访问 procd 吗？我需要确保拓扑正确，你看看
```

```text
看起来你的 proc 相关部分还是有很多需要留在内核里面？你来按照不同难度来考虑一下不同的方案？
```

```text
你应该说明你的每个方案需要在内核和用户层之间多打哪些调用，减去哪些
```

```text
显然我先不需要 3 和 4，但是我希望你详细解释你的 task 这个子系统，我需要了解更加详细的信息，包括它管理什么，这些信息要被如何修改
```

```text
在你完成任何改动之前，你应该想办法解决这个问题：init 不得不专门建一个一次性引导端点让子进程 ipc_call_caps 把自己冻在 BLOCKED_REPLY，再由 init 设 tier、授 dev/irq、塞能力

显然这是不合理的设计
```

```text
既然不需要你就可以删掉它们，但是我希望的是你在迁移 procd 之前就先完成这个更改，你觉得呢？更难还是更简单，我希望先尽量确保 main
```

```text
Side Question: POSIX“若 execve 中途失败（如 ELF 损坏、磁盘读错、OOM），原进程地址空间和寄存器必须毫发无损继续返回 -1”的语义

正常来说，linux 真的是这样的结果吗？

还有我发现这个问题，xv6 在微内核化之前也是这样处理的吗？如果按照这样的语义设计的话，能减去哪些设计
```

```text
关于 FROZEN 的，我不希望你先直接考虑 procd，你要忘掉它，稍后再引入 task 的概念吧
```

```text
没错，你去改
```

```text
没错，你直接先去 提交 PR
```
