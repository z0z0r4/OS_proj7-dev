# Patch 1A Stage 2：IRQ 权限门控与 init 服务启动接入

- **日期**：2026-12-06
- **作者**：suxinlan
- **工具**：Claude Code
- **模型**：DeepSeek Flash

## 任务说明

在 Stage 1（服务创建与 Capability 显式装配，审查 PASS）基础上，把 IRQ authority 真正接入权限门控，并让 `init` 通过 `service_fork()` 启动 `consdrvd`：

1. `sys_irq_bind()` 在原有路由冲突语义之后增加 UART authority 检查。
2. `irq_lookup_owned_locked()` 为 unbind/enable/disable/ack 增加 authority 检查。
3. `irq_is_owner()` 要求 UART0 同时具备 route CAP_R 与 authority。
4. `init.c` 的 consdrvd 启动由普通 `fork()` 改为 `service_fork(srv_cap, info.irq)`，IRQ 从 `devinfo(DEV_ID_UART0)` 获取。
5. 保持 parent/child 的显式 Capability 装配与关闭顺序。
6. 保证服务退出后 route 自动解绑、服务可重新启动。
7. 不改变普通 fork 的 Capability 继承语义、非委派 IRQ 语义、MMIO/devinfo 行为与既有测试。

## 关键设计约束

- **权限门控顺序（`sys_irq_bind`）**：参数范围/bit → VIRTIO0 保护 → CAP_R 解析 → `irq_lock` → 已有 route 优先 `EIPC_BUSY` → `proc_irq_authorized(myproc(), irq)`，失败 `EIPC_PERM` → `ipc_ep_attach_source()` → 注册 route。**EIPC_BUSY 优先于 EIPC_PERM**，以保持 constest/ipctest 对活动路由冲突的既有断言。
- **`irq_lookup_owned_locked`**：保留范围、CAP_R、route active、endpoint/gen 匹配检查；在持有 `irq_lock` 时追加 authority 检查，未授权释放锁并返回 `EIPC_PERM`；成功仍持锁返回。authority 不得替代 CAP_R 检查。
- **`irq_is_owner`**：委派 IRQ 必须同时满足 route CAP_R 与 authority；普通 fork 继承者不能成为 UART owner；非委派 IRQ 保持原有 CAP_R 语义；`sys_procdump()` 对 initproc 的既有放行不受影响。
- **锁序**：`irq_auth_lock` 是叶子锁；允许 `irq_lock → irq_auth_lock`，禁止反向；authority 检查必须在 `ipc_ep_attach_source()` 之前，失败请求不得泄漏 external source 引用。
- **init 启动**：`devinfo(DEV_ID_UART0, &info)` 获取架构相关 IRQ，不硬编码；parent 成功分支关闭 `srv_cap` 与 `ep`、保留 `cli_cap` 完成 PING、`dev_register(CONSOLE, cli_cap)` 后关闭；child 分支只保留内核复制的 `srv_cap`，不得调用未复制能力的 `ipc_close()`；保留 `close(0/1/2)` 与 argv 传递。
- **失败路径**：devinfo、endpoint、mint、service_fork、PING、dev_register 各自释放父进程已持有的 Capability；已创建的服务进程最终退出并由 init 回收；不得留下无法重启的 endpoint 或活动 route。
- **服务退出**：consdrvd 是单进程服务；其唯一 CAP_R 关闭后 `recv_refs` 归零，`ipc_close_slot()` 的既有 `irq_unbind_ep()` 路径拆除 route。父进程的 `cli_cap` 是 CAP_W，只影响 `send_refs`/`refcnt`，不是接收者。
- **已知未来风险**：普通 fork 的完整继承意味着未来的 worker 可能继承服务端 CAP_R，阻止 `recv_refs` 归零；当前 consdrvd 按单进程模型运行，不在本阶段引入 revoke/专用 fork/新生命周期机制，留待 worker 需求出现时单独设计。
- **Stage 1 防御性修正**：`kfork_service()` 内部复核 slot 恰好为 `CAP_R`；修正 `irq_authority_grant()` 关于 `p->lock` 前置条件的注释。
- **严格不修改**：`consdrvd.c`、`constest.c`、`ipctest.c`、`dvmmaptest.c`、`devmap.c`、`devdrv.h`、`cons_proxy.c`、`cons_abi.h`、其他测试、Makefile、工具链配置；不改变普通 fork 继承语义、MMIO/devinfo 权限；不新增 `dev_caps`、SERVICE ID、固定设备权限表、Capability revoke 或通用 IRQ 对象体系。
- **验证**：双架构 `kernel/kernel`、`user/_init`；`check_repo.py`；`git diff --check`；QEMU 双架构基础启动（init → consdrvd → PING → console 注册 → shell → 基本读写），环境允许时运行 constest/ipctest；无法运行的项目明确标注未验证。不得修改测试断言或放宽权限检查。
- **Git 安全**：不 commit、不 push、不 reset、不 clean、不 stash、不切换分支、不删除构建产物、不覆盖其他阶段修改。
- **提示词记录**：本文件。不记录任何凭据。
