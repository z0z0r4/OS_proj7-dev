# 代码库全量深度审计与分阶段改造方案制定

- **日期**：2026-12-23
- **作者**：ffbecn
- **工具**：Antigravity CLI
- **模型**：Gemini Neon（XHigh）

## 任务说明

基于提交 `c9ecda5`，对双架构微内核仓库（内核 VM/HAL、IPC/进程/调度/IRQ/DevMap、用户态 VFS/`init` 监管、三大文件系统服务与 `bcache`/外设驱动、`ulib` 及构建测试编排）开展逐模块深度代码审计，核实 4 项 Critical 级与 12 项 High 级真实缺陷，并制定严格防回归、先止血后瘦身的 6 阶段改造与代码大幅简化方案（归档于 `docs/audit/c9ecda5_audit_and_refactor_plan.md`）。

## Prompt

### 1. 项目深度探索与 Bug / 简化空间审计

~~~text
仔细探索这个项目，看看是否存在严重bug,代码是否可以大幅简化
~~~

### 2. 制定详细改造方案并归档

~~~text
制定详细的改造方案后放在audit文件夹，注意不要引入新问题，代码要保持简洁并有适当的注释
~~~
