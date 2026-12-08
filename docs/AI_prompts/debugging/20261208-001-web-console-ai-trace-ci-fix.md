# Web Console `ai-trace` 测试硬编码导致 CI 失败修复

- **日期**：2026-12-08
- **作者**：ffbecn
- **工具**：Antigravity CLI
- **模型**：Gemini 4 Neon（High）

## 任务说明

修复 GitHub Actions `Web Console Tests & Build` 中 `npm test` 全部失败的问题：定位到 `web/server/ai-trace.test.js` 硬编码依赖了内核过渡态 `src/kernel/vfs.c::vfs_readi`（已在 PR #19 `refactor/vnode-split` 中重构为 `vfs_read` 且后续将随文件系统迁出内核而移除）与过时行号；将真实仓库校验锚点切换为长期稳定的架构无关核心文件与符号（`src/user/cat.c::main`、`src/user/sh.c::runcmd`、`src/kernel/syscall.c::syscall`、`src/kernel/sysproc.c::sys_exit`），显式校验忽略模型返回的伪造行号，并补充隔离的临时 fixture 仓库单测覆盖 C 函数、汇编标签、`usys.pl` 与路径越界拦截。

## Prompt

~~~text
现在仓库的CI全挂在web consoe test & build里面的npm test,一堆pr的CI都没过，貌似是测试脚本硬编码且没有及时更新所导致，修复一下
~~~
