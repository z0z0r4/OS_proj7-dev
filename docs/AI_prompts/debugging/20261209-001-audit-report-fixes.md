# 审计报告 20 项问题修复与审查精炼拆分

- **日期**：2026-12-09
- **作者**：ffbecn
- **工具**：Antigravity CLI
- **模型**：Gemini 4 Neon（High）

## 任务说明

逐项修复 `docs/audit/2e9222b_audit.md` 审计报告中列出的全部 20 项问题（Critical 4 / High 11 / Medium 5），并在审查反馈后针对 6 项工程细节进一步打磨（`init.c` 崩溃退避/端点 fail-closed 关闭/`vfsd` stdio 恢复与无硬编码 PID 的幂等 `svcrecovertest`、`virtio_diskd`/`uartd` 异步完成热路径 `ipc_reply_recv` 合并与公共 `ipc_loop.h`、`dvmmaptest`/`pmemtest` 权限拒绝校验、`sys_pmem_free` 避免在飞 DMA 误杀、`gets()` 缓存 stdin 设备类型、`web` 教学追踪改用动态符号锚点），同时将原单一大型 PR 拆分为 4 个低耦合、主题聚焦的原子 PR 提交。

## Prompt

### 1. 审计报告全量原子修复

~~~text
修复audit文件夹下的审计报告的问题，要求原子提交，改动尽量小，不要过度设计
~~~

### 2. 审查意见精炼与 PR 拆分

~~~text
init.c：vfsd 重启后 FD 表空、句柄失效；崩溃无退避死循环重启；测试硬编码 PID 不幂等。
ipc_reply_recv：virtio_diskd/uartd 的 I/O 完成没走合并回复，热路径仍多一次系统调用。
安全门禁：两个旧测试仍编进 fs.img，普通进程跑必权限失败。
pmem_free：释放单个映射也全局复位 VirtIO，可能误杀在飞 I/O。
gets()：非控制台输入每行多一次 fstat IPC。
traces.js：行号硬编码，改源码会漂移。
修复这些问题，并拆成多个pr提交，之前的pr太大了
~~~
