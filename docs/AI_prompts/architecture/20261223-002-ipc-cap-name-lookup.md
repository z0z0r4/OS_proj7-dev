# 每进程 IPC 能力表具名检索机制与去硬编码槽位重构

- **日期**：2026-12-23
- **作者**：z0z0r4
- **工具**：Antigravity
- **模型**：Gemini Carbon (Medium)

## 任务说明

在微内核每进程私有 `ipc_cap` 表中引入进程局部唯一名称标签与按名查找机制（`ipc_cap_set_name` / `ipc_cap_get_name` / `ipc_cap_find`），消除 `CAP_VFSD = 15`、`place_cap_at_slot` 以及 `init` 拉起 7 个常驻服务时的位置化 `argv` 能力槽传递，使能力标识天然跨越 `fork` 与空环境变量 `execve` 保持有效，降低新增/传递动态能力时的心智负担。

## Prompt

```text
考虑给 proc 的 cap 表添加 name 搜索，找出对应的 cap 号，而不是每一处都强制写死，这样的心智负担太重了，你应该在 main 忽略当前更改开分支开始
```
