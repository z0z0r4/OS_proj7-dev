# Patch 1A Stage 1：内核服务创建与 Capability 显式装配

- **日期**：2026-12-06
- **作者**：suxinlan
- **工具**：Claude Code
- **模型**：DeepSeek Flash

## 任务说明

在基线 `86463a9` 上实现 Patch 1A 的内核基础机制，为后续（Stage 2）把 `consdrvd` 切换到受限服务启动路径做准备：

1. 普通 `fork()` 保持完整 IPC Capability 继承语义；
2. 新增 `service_fork(server_cap_slot, irq)`，仅 `initproc` 可调用；
3. 服务进程从 `[0, NPROC_SVC)` 预留池分配，只继承显式指定的一个 `CAP_R` 服务能力；
4. 由内核为服务显式分配指定 UART IRQ 的独占管理权，完成授权、查询、释放与失败清理；
5. 新增 syscall 45 与用户态入口；
6. 本阶段不启用 IRQ 权限门控、不修改 `init.c` 启动路径、不改变现有运行行为。

关键设计取舍：IRQ 授权只保留全局 owner 表一份权威状态（不叠加进程本地位图）；authority lock 作为叶子锁，避免 `p->lock` 与 `irq_lock` 锁序反转；授权释放同时挂在 `kexit()` 与 `freeproc()`（幂等），保证进程槽位复用前状态已清除。

## Prompt

~~~text
# Patch 1A — Stage 1：内核服务创建与 Capability 显式装配

## 当前开发基线

仓库：`/home/suxinlan/projects/OS_proj7-dev`
分支：`main`
基线提交：`86463a9d724f96a74f31944dd7b079e27f6c283e`

当前工作区应当干净。旧工作区已保存在 `backup/pre-patch1-reset-20261206`、`stash@{0}`。不得恢复旧 stash，不得将旧分支内容合并到当前实现。

## 一、本阶段目标

实现 Patch 1A 的内核基础机制：

1. 普通 `fork()` 保持原有完整 IPC Capability 继承语义。
2. 新增服务进程创建入口 `service_fork(server_cap_slot, irq)`。
3. 只允许 `initproc` 调用。
4. 使用现有 `allocproc(PFLAG_SERVICE)` 分配预留服务槽位。
5. 服务进程只继承明确指定的一个 IPC Capability，不继承 init 的完整能力表。
6. 为服务进程显式分配指定 UART IRQ 的独占管理权。
7. 完成授权资源的初始化、分配、回收和失败清理。
8. 新增系统调用编号 45 和用户态入口。

本阶段不接通 IRQ 权限检查，不改 init.c 启动路径，不改变现有运行行为。这些放到 Stage 2。

## 二、编码前必须做的最后一次局部设计检查

不要直接照抄上一份架构报告。先检查以下设计问题，并在最终报告中说明选择：

### 2.1 IRQ 授权状态是否需要双重存储？

方案 D 原报告使用 `proc.irq_auth` 进程本地位图 + `irq_auth_owner[NIRQ]` 全局 owner 表。二者都表示同一份授权关系。请比较：

A. 进程位图 + 全局 owner 表。
B. 仅使用全局 owner 表，以 `irq_auth_owner[irq] == p` 作为授权判断。

考虑状态一致性、多进程同时申请同一 IRQ、`irq_ack()` 检查开销、进程退出和槽位复用、锁竞争、未来多设备服务扩展。不要为了省字段而牺牲明确的安全边界，也不要为了性能而无必要地维护两份真值。选定一种实现后，只保留一个权威关系，或明确解释双重状态为何不可避免。

### 2.2 IRQ 授权与 IRQ 路由的关系

授权分配和路由注册是两个不同阶段。当前 1A 只允许授权 `UART0_IRQ`，不能授权 `VIRTIO0_IRQ`、`IRQ_TIMER` 或其他任意 IRQ。同一 IRQ 必须最多有一个授权持有者。请考虑服务创建时该 IRQ 是否已经存在活动路由；如果处于异常遗留状态，必须明确处理方式，不能静默覆盖。

### 2.3 锁序

重点审核 `p->lock`、`irq_lock`、新增 authority lock、`ep->lock`、`wait_lock`。要求：不在 `irq_lock` 持有期间反向获取 authority lock；不在 authority lock 持有期间获取进程锁；不在持有自旋锁时执行可能睡眠的操作；现有 `irq_lock → ep->lock` 路径不得被破坏；`freeproc()`、`kexit()` 的调用上下文必须逐行核对。如能用更简单的锁结构实现独占授权，优先采用更简单的方案。

## 三、IPC Capability 显式复制

保留 `ipc_proc_fork(parent, child)` 和普通 `fork()` 的既有行为。新增服务进程专用的单槽复制机制，例如 `int ipc_proc_fork_slot(struct proc *parent, struct proc *child, int slot);`。必须满足：只复制指定 slot；子进程使用相同 slot 编号；保留 badge、rights；正确增加 `refcnt`/`recv_refs`/`send_refs`；Capability 无效时在修改引用计数之前失败；不复制其他未指定 Capability。

服务创建入口应当要求 server capability 的权限恰好为 `CAP_R`，而不是简单要求包含 `CAP_R`。如果当前 IPC API 需要新增只读查询/验证辅助函数，请放在 `ipc.c`，不要让 `sysproc.c` 直接操作 IPC 内部引用计数。不要修改 `ipc_proc_fork()` 的普通继承语义。

## 四、服务进程创建路径

新增 `int kfork_service(int server_cap_slot, int irq);` 与用户可调用的 `int service_fork(int server_cap_slot, int irq);`。

调用者校验：只允许 `myproc() == initproc`；不依据 PID 或槽位编号；不接受用户传入的任意权限掩码；`irq` 只允许本阶段明确支持的 `UART0_IRQ`；拒绝未知 IRQ 和内核保留 IRQ。

进程分配使用 `allocproc(PFLAG_SERVICE)`，普通 `kfork()` 仍使用普通进程池。

将现有 `kfork()` 的公共进程创建逻辑抽成内部公共实现（如 `do_fork(...)`）：普通 `kfork()` 仍完整复制 IPC Capability 表；`kfork_service()` 只复制指定 server Capability；不复制第二份进程创建/失败回收代码；文件描述符、cwd、trapframe、用户页表、parent 设置、RUNNABLE 状态迁移仍遵循原有实现；子进程 `trapframe->a0 = 0`；父进程得到 PID；不新增 `copyout(pid)` 阶段。

必须在子进程进入 RUNNABLE 之前完成 PFLAG_SERVICE、指定 IPC Capability 复制、IRQ authority 分配。任何其他 CPU 都不能观察到一个权限状态尚未初始化的 RUNNABLE 服务进程。

## 五、IRQ authority 管理

在 `irq.c` 中实现内部授权机制，接口可采用 `irq_authority_grant`、`irq_authority_release`、`proc_irq_authorized`。要求：`irqinit()` 初始化新增锁和授权记录；只允许授权 `UART0_IRQ`；同一 IRQ 只能有一个授权持有者；不得因为某个服务退出而错误清除其他服务的授权；授权记录使用 `struct proc *` 时必须正确应对进程槽位复用；对未授权的通用 IRQ，未来权限检查函数应保持原有语义，不要误伤 `IRQ_TIMER` 和 IRQ 15；授权释放必须幂等；本阶段只建立授权、查询和释放机制，不在 `sys_irq_bind()` 等路径启用门控。

特别注意进程退出时序：`kexit()` 先执行 `ipc_proc_exit(p)`，可能因最后一个 `CAP_R` 关闭而调用 `irq_unbind_ep()`，然后才进入 ZOMBIE。授权释放应与此生命周期协调，确保原服务退出时撤销自己的授权、不覆盖其他进程授权、新服务可在旧服务被回收后重新申请、不引入 `p->lock` 和 `irq_lock` 锁序反转。如果发现 owner 记录和 route 状态可能不一致，先分析根因再决定最小修正方式。

## 六、进程创建失败路径

逐条审核：allocproc 失败、uvmcopy 失败、IPC Capability 复制失败、IRQ authority 分配失败、所有步骤成功。不得残留授权或 endpoint 引用计数；`freeproc()` 不能简单调用 `ipc_proc_init()` 覆盖尚未释放的 IPC Capability；不得把子进程置为 RUNNABLE；不得清理其他进程拥有的 IRQ；最后设置 parent 和 RUNNABLE，保持现有 fork 返回值语义。先确定哪些步骤可能失败，再安排执行顺序，尽量让所有可能失败的操作发生在不可回滚的引用复制之前。

## 七、系统调用 ABI

当前最大编号为 44。新增 `#define SYS_service_fork 45`，同步修改 `syscall.h`、`syscall.c`、`sysproc.c`、`defs.h`、`user.h`、`usys.pl`。用户 ABI 为 `int service_fork(int server_cap_slot, int irq);`。检查参数顺序、dispatch、stub 生成、双架构 ABI、编号冲突、`NELEM` 边界。不得修改原有 syscall 编号。

## 八、本阶段严格不修改的内容

不修改 `src/user/init.c`、`src/user/consdrvd.c`、`src/kernel/devmap.c`、`src/kernel/devdrv.h`、`src/kernel/cons_proxy.c`、`src/kernel/cons_abi.h`、`src/user/dvmmaptest.c`、`src/user/constest.c`、`src/user/ipctest.c`，任何既有测试断言。尤其不要提前在 `sys_irq_bind()`、`irq_lookup_owned_locked()`、`irq_is_owner()` 中启用权限门控。本阶段也不修改 MMIO 权限和 devinfo 行为。

## 九、允许修改的文件

预期：`src/kernel/proc.h`（仅选用进程本地位图时需要）、`proc.c`、`ipc.c`、`irq.c`、`defs.h`、`sysproc.c`、`syscall.h`、`syscall.c`、`user/user.h`、`user/usys.pl`。如实际设计需要额外修改文件，必须先解释必要性，不要顺手扩展范围。重要工程提示词按照 AGENTS.md 记录到 `docs/AI_prompts/architecture/20261206-002-service-capability-assembly-and-irq-authority.md`，保留本任务原始提示词的关键设计要求，不记录任何凭据。

## 十、验证要求

执行 Tier 0：双架构 `kernel/kernel` 编译、`python3 .github/scripts/check_repo.py`；由于新增用户态 stub，还须验证双架构 `user/usys.o` 与 `user/_init` 的生成和编译；附加 `git diff --check`、`git status --short`、`git diff --stat`。检查 `service_fork` 用户态 stub 与内核 dispatch 一致。本阶段不要求 QEMU 专项测试。构建失败时先定位根因，不允许放宽 `-Werror`、修改测试或随意调整工具链。

## 十一、Git 安全与停止条件

执行前确认当前分支仍为 main、HEAD 仍为 `86463a9d724f96a74f31944dd7b079e27f6c283e`、工作区干净。本阶段不创建 commit、不 push、不切换分支、不 reset、不 clean、不 stash、不恢复旧 stash、不删除构建产物、不覆盖任何非本阶段文件的既有修改。若开始前发现 HEAD 或工作区状态与预期不同，立即停止并报告。

## 十二、最终报告

输出：实际修改文件清单；服务 fork 完整执行流程；指定槽位复制的实现和引用计数变化；IRQ authority 数据结构及选择理由；授权分配、释放、进程回收时序；每个失败路径的资源清理；普通 kfork 是否保持完整继承；syscall 45 与用户态 stub 一致性；双架构编译及静态检查结果；`git diff --check` 和最终工作区状态；发现但未解决的问题及风险；最终 PASS 或 BLOCKED。

报告完成后停止，等待人工审查。禁止自行 commit 或 push。
~~~
