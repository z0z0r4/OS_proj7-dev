# 用户态进程管理服务（`procd`）分层落地方案与权限边界决策

- **日期**：2026-12-25
- **作者**：z0z0r4
- **工具**：Antigravity
- **模型**：Gemini Carbon

## 任务说明

在完成一等公民 `FROZEN` 预启动装配机制（PR #96）基础上，进一步敲定用户态进程管理服务（`/boot/procd`，`tier = 105`）的两步堆叠 PR 拆分与关键设计边界，并完成第一步（PR-A）落地（见 [微内核架构说明](../../architecture/README.md)）：
1. **分步演进**：PR-A 先基于 `feat/frozen-proc-assembly` 落地 `/boot/procd`，将进程树、`fork` / `proc_fork_cfg`、磁盘 `exec` / `execve`、`wait`、`kill`、`findpid` 迁入用户态，翻转 `procd(105) -> vfsd(110)` 为严格单向 `VFS_BADGE_PM` + `ipc_acall` 协同，彻底删除内核 `proc_hook_*`、`exec_bind`、`strvec_arena` 与全部 `ipc_kcall*`；PR-B 紧接着在其上将 8 个受监管核心服务的 CPIO 归档迁入 `init` 用户态 `.rodata`，以 `proc_create(FORK_SVC)` 冷空任务创建配合统一的 `proc_vm_alloc` / `proc_vm_write` / `proc_resume(pid, &commit)` 完成服务冷启动与崩溃重启，彻底删除内核 `initramfs.c`、`initramfs.h`、`exec.c` 与 `SYS_exec_boot`（内核仅在 `userinit()` 装入唯一根监管进程 `init`）。
2. **用户态参数打包与消除跨地址空间直读后门**：澄清原版 xv6 `badarg` / `envtest` 向 `exec` 传入野 `argv`/`envp` 指针断言返回 `-1` 系宏内核实现形态遗留惯性，采用 `ulib` 两级参数序列化（`<= 512 B` 栈缓冲零分配快路径 + `sbrk` 回退）配合标准 `ipc_call_grant`，无需新增 `SYS_proc_vm_read` 后门系统调用，并将相关测试升级为“用户态野指针隔离自毁 + 2000 次裸非法 Grant `PM_OP_EXEC` 零泄漏校验”。
3. **`procd` 独占 `FROZEN` 原子装配、不可杀用户态 TCB、正交强类型任务原语与纯粹 `procstate` 状态机**：将所有跨进程内核控制原语统一收紧至 `pm_authorized`（`initproc` 与 `procd`），普通用户进程通过 `proc_fork_cfg` 由 `procd` 原子完成 `FROZEN` 装配，实现非特权用户态零 `pid` 内核系统调用；同时确认 `procd` 与 `init` 共同作为防杀用户态 TCB（`NPROC_SVC` 扩至 `10`），不伪造无后备存储的进程树崩溃重建；彻底移除 `ioctl` 式 `proc_ctl` 复用器及重复调用，与 `ipc_*`/`irq_*`/`dev_*` 统一为去重后的强类型正交系统调用（`proc_resume(pid, opt_commit)`、`proc_abort(pid)`、`proc_kill(pid)`、`proc_free(pid)`、`proc_set_tier(pid, tier)`、`proc_get_tier(pid)`，以及面向 `CREATED` / `EXEC_WIP` 任务的 `proc_vm_alloc(pid, ...)` / `proc_vm_write(pid, ...)`）；并将互斥生命周期阶段直接归入 `enum procstate`（新增冷创建态 `CREATED` 与跨不可逆点重装态 `EXEC_WIP`，在 `kproc_vm_reset` 中解绑 IPC 并重置 `context -> forkret`），一举删除 `need_commit`、`exit_queued`、`exec_wip`、`exec_committed` 四个布尔标志及 `ipc.c`/`syscall.c` 中的全部 `exec` 耦合（仅保留避免 `kproc_reap` 额外 SMP 退栈自旋的 `reaped_by_pm`）。

4. **`init` 装载机制抽离与声明式表驱动监管重构**：将 `.rodata` 内嵌 `services.cpio` 解析与冷 ELF64 段/守护栈装载逻辑独立抽离为 `src/user/srv/init_loader.h` + `src/user/srv/init_loader.c`（仅暴露 3 个纯机制接口），并将 `src/user/srv/init.c` 中 8 个常驻服务的层级、设备/IRQ 授权、可选/代次徽章能力模板、存活/就绪依赖掩码与 VFS 故障恢复通知位统一收敛为静态声明表 `svcs[SVC_COUNT]`，消除全部手写 `launch_*` 重复样板代码。

## Prompt

```text
那么现在你的两个方案更新一下？我要再继续决定如何处理
```

```text
分两步 PR 吧，但是你有问题一定要问我，不可以像之前那样默认采用了显然不合理的限制，如果你需要扩充设计才能优雅实现的话，应该暂停并给出方案
```

```text
Side Question: usertests.c 的 pgbug / badarg / copyinstr2 和 envtest.c 会故意传入野指针（0xffffffff、0xdeadbeef、未映射跨页边界）并断言 execve 无损返回 -1 而非崩溃。

原来 xv6 的语义有要求这样吗
```

```text
关于 普通用户进程的 FROZEN 装配流程 的问题，你觉得这一步应该谁完成比较好，是父进程自己还是 procd，而不是考虑几次 RPC 的问题

关于 TCB，你觉得 procd 可以被杀死吗？它可重建吗，扩充 NPROC_SVC  当然可以
```

```text
继续往下叠
```

```text
SYS_proc_ctl 看起来不是有设计 PROC_CTL_ABORT_FROZEN 吗？为什么还有 proc_exec_abort？
```

```text
那么你新增的 vm 调用是干嘛的
```

```text
proc_ctl 包括？看起来你把所有东西塞了进去，按 flag 处理，为什么剩下的 vm 无关的不塞进去？
```

```text
B
```

```text
继续
```

```text
Side Question: 你这么多个 flag 有必要吗   int need_commit;             // 1 when cold-created via proc_create (requires commit in proc_resume)
  struct proc *dead_next;      // Intrusive link on pm dead_queue (protected by pm_lock)
  int exit_queued;             // 1 while queued on dead_queue awaiting proc_reap
  int reaped_by_pm;            // 1 after proc_reap until proc_free releases slot
  int exec_wip;                // 1 across point_of_no_return VM reset..resume/abort
  int exec_committed;          // 1 when woken by proc_resume(commit) (skip a0/reply write)
```

```text
3 个具体取舍 我觉得可以
这些 flag 哪些是确实直接 procstate替代的，就去掉
```

```text
如果要额外逻辑你再说
```

```text
考虑一下应该设计 rc 吗？觉得 init 会不会太臃肿了
```

```text
做1，给我看看
```
