# Patch 1A Stage 3B：IRQ Authority 运行时测试实现

- **日期**：2026-12-06
- **作者**：suxinlan
- **工具**：Claude Code
- **模型**：DeepSeek Flash

## 任务说明

在 Stage 1（服务创建与 Capability 显式装配）和 Stage 2（IRQ authority 门控、init 服务启动接入）基础上，按 Stage 3A 审查通过的设计，在 `src/user/init.c` 中加入两个确定性的运行时自检，并增加 consdrvd PID 输出：

1. Test A：UART route 空闲时，持有有效 CAP_R 但没有 IRQ authority 的普通进程调用 `irq_bind()` 必须返回 `EIPC_PERM`。
2. Test B：consdrvd 已绑定 UART0 后，普通 fork 子进程继承同一 endpoint/generation 的 CAP_R，但 `irq_ack/enable/disable/unbind` 必须全部返回 `EIPC_PERM`，`procdump()` 必须返回 -1，`irq_bind()` 必须返回 `EIPC_BUSY`。
3. 测试结束后释放全部临时 Capability，保证 `recv_refs` 恢复为仅 consdrvd 持有，服务退出时仍能自动解绑。
4. 首次服务启动及每次 respawn 成功后打印 `init: consdrvd pid=<pid>`，供后续 `constest --f5 <pid>` 使用。
5. 不修改内核权限实现、现有测试、Makefile，不新增 syscall。

Stage 3A 设计修正：Test A 不再使用 `procdump()` 作为 `irq_is_owner()` 的覆盖；匹配 endpoint 且 route active 时的 owner 拒绝路径由 Test B 覆盖。

## 关键设计约束

- **Test A 时机**：`main()` 第一次 `start_consdrvd()` 之前；此时 `irqinit()` 已清空路由，用户态尚未创建任何 IRQ route。IRQ 号必须来自 `devinfo(DEV_ID_UART0)`，不得硬编码。
- **Test A 判定**：普通 `fork()` 子进程持有效精确 CAP_R，调用 `irq_bind(info.irq, cap, 1)`；只有 `EIPC_PERM` 通过，`EIPC_BUSY`、`EIPC_OK` 或其他返回值均失败。子进程以不同 exit status 区分错误类型；父进程必须 `wait` 到预期子进程并检查退出码。若 bind 意外成功，父进程关闭最后一枚 CAP_R 时依靠既有 `ipc_close_slot()` → `irq_unbind_ep()` 路径清理 route。
- **Test B 时机与顺序**：`service_fork()` → 父进程关闭 ep 主 Capability → PING 成功 → Test B 普通 fork 子进程 → `wait` 回收 → 父进程立即关闭临时 `srv_cap` → 可选第二次 PING → `dev_register(CONSOLE, cli_cap)` → 关闭 `cli_cap`。仅第一次启动执行，使用 static 状态避免 respawn 路径重复执行。
- **Test B 能力来源**：init 在 `service_fork()` 后临时保留自己的 `srv_cap`，普通 fork 会在相同槽位复制同一 endpoint/generation 的 CAP_R；测试子进程不是 `service_fork` 创建的进程，不继承任何 IRQ authority。禁止用自建 endpoint 替代，否则 endpoint/gen 不匹配会先于 authority 拒绝，无法验证目标路径。
- **Test B 检查顺序**：`irq_ack` → `irq_enable` → `irq_disable` → `procdump` → `irq_bind` → `irq_unbind`，首个不符合预期立即退出；退出码为互不重叠的位标记 1/2/4/8/16/32，成功为 0。`irq_unbind` 放最后。
- **失败清理**：所有已持有的 Capability 必须关闭；Test B 失败时关闭临时 `srv_cap`、`cli_cap` 并 `kill()` 服务；不得把临时 CAP_R 留给 shell 或其他进程；不得留下阻止 `recv_refs` 归零的副本；不得静默吞掉错误。
- **启动输出**：Test A/B 均发生在 console 注册前，不能假设用户态 `printf` 可用；结果记录在 static 状态中，在 `open/dup(0)` 之后统一打印 PASS/FAIL。PID 打印同样必须在 console 可用之后；respawn 成功后打印新 PID，不硬编码。
- **严格不修改**：`src/kernel/*`、`src/user/consdrvd.c`、`src/user/constest.c`、`src/user/ipctest.c`、`src/user/dvmmaptest.c`、`src/Makefile`、`src/kernel/cons_proxy.c`、`src/kernel/cons_abi.h`、`src/kernel/devmap.c`、`src/kernel/devdrv.h`；不新增测试 syscall；不改变普通 fork 的 Capability 继承语义；不引入 revoke；不改变 IRQ 权限门控。
- **验证**：双架构 `kernel/kernel` 与 `fs.img` 构建；启动日志出现 Test A/B PASS 与 PID；`constest` 返回 ALL_OK；`ipctest` 全部通过；`check_repo.py`、`git diff --check`、工作区状态检查。F5 多轮恢复留到 Stage 3C。
- **Git 安全**：不 commit、不 push、不 reset、不 clean、不 stash、不切换分支、不删除构建产物、不覆盖 Stage 1/2 修改。
- **提示词记录**：本文件。不记录任何凭据。
