# Patch 1A Stage 3C：多轮服务恢复与双架构完整回归

- **日期**：2026-12-06
- **作者**：suxinlan
- **工具**：Claude Code
- **模型**：DeepSeek Flash

## 任务说明

本阶段只做运行时验证，不修改内核和用户态实现。在 RISC-V64 与 LoongArch64 两个架构上，验证 Patch 1A 的 IRQ authority 自检、UART owner 正路径、consdrvd 多轮崩溃恢复、console 读写恢复，以及既有 IPC/console/MMIO 和普通 fork/wait/exec 回归。

## 验收口径

1. **预检**：分支 `main`，HEAD `86463a9`；Stage 1/2/3B 修改保留，docs 002/003/004 存在；`git diff --check` 干净；无意外源码改动。不满足则停止。
2. **构建**：双架构 `kernel/kernel` 与 `fs.img`；不执行 `make clean`，不删除构建产物，不修改 Makefile。
3. **启动自检**：日志中各出现一次 `init: IRQ auth test A: PASS`、`init: IRQ auth test B: PASS` 和 `init: consdrvd pid=<pid>`；出现 `init: starting sh`；shell 可执行命令；无 panic、无 `init: wait returned an error`。
4. **Ctrl-P 正路径**：shell 就绪后发送 0x10，procdump 输出出现且包含当前 consdrvd PID 与名称。该路径是本阶段唯一的 `irq_is_owner()` 正路径证据；普通 fork 拒绝路径不计入。
5. **基线回归**：`constest` 输出 `constest: ALL_OK`；`ipctest` 10/10 且输出 `=== ALL IPC TESTS PASSED! ===`；`dvmmaptest` 先确认已编入 fs.img，再运行完整测试并输出 `dvmmaptest: ALL_OK`。
6. **三轮 F5**：每轮从前序输出动态读取最新 consdrvd PID，执行 `constest --f5 <pid>`；独立等待 `constest: F5_RECOVERED` 与新的 `init: consdrvd pid=<new>`；要求新旧 PID 不同，禁止假设固定 PID 或 PID+1；恢复后普通 `constest` 必须 `ALL_OK`。
7. **fork/wait/exec 兼容**：使用现有测试且不修改断言。选定子集：`forktest`；`usertests exectest`（exec 替换地址空间）、`exitwait`（exit status 与 wait 竞争）、`forkfork`（嵌套 fork/wait）、`copyinstr2` 与 `bigargtest`（exec 失败返回）。未运行完整 usertests/slowtests，报告需列明未覆盖部分。
8. **恢复后回归**：三轮结束后再次运行 `ipctest`，可选再次运行 `constest`；无 panic、无持续 EIPC_BUSY 启动失败、init wait 正常、console 未永久失效。
9. **日志**：`/tmp/patch1a-stage3c-riscv.log` 与 `/tmp/patch1a-stage3c-loongarch.log` 必须来自当次 QEMU 实际串口输出，不拼接旧日志。
10. **静态检查**：`python3 .github/scripts/check_repo.py` ALL PASSED；`git diff --check`、`git status --short`、`git diff --stat` 无本阶段源码改动。
11. **Git 安全**：不 commit、不 push、不 reset、不 clean、不 stash、不切换分支、不删除旧构建产物、不覆盖其他阶段修改。
12. **提示词记录**：本文件；只记录测试任务与验收口径，不记录凭据。
