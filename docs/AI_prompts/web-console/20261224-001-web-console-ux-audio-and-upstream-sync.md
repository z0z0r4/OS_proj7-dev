# Web 控制台语音资产切分、交互打磨与上游异步 IPC 同步优化

- **日期**：2026-12-24
- **作者**：ffbecn
- **工具**：Antigravity CLI
- **模型**：Gemini Neon

## 任务说明

在完成 Web 控制台初版与 Docker 集成后，围绕实机交互体验、离线中文讲解语音接入、以及同步 `origin/main` 40 个上游提交（含 `AsyncCall` 非阻塞 IPC/VFS、非阻塞串口 TX、per-process `mm_lock` 与 Phase 1-3 审计修复）完成系统性优化并准备 PR：

1. **离线语音资产接入**：将用户合成的完整中文讲解音频按 6 处静音停顿自动切分为 `web/public/audio/cue_01.mp3`..`cue_07.mp3`（64 kbps mono，共 `02:26`），同步 `narration.json` 与 `theater.ts` 时长并更新 `docs/compliance.md`。
2. **全节点交互与工业仪表 UI 精修**：将拓扑图全部 10 个节点（8 服务 + `sh` + 微内核 TCB）统一为可点选交互（新增 `sh` 实机强杀重建与内核 `dvmmap+pmem` 验真），统一健康 LED 语义与已熔断 `↺ RESET` 按钮，重构 View 02 三卷文件分类/预览/8 KiB 写入与 UTF-8 实时字节计数，修复 xterm 滚动条文字溢出、分片着色彩条与概念图占位标语。
3. **上游同步与鲁棒性加固**：变基同步 `origin/main` 后，将源码抽屉升级为符号锚点（`anchor`）动态定位并补充 `vfs_async.c` / `sys_ipc_acall` 入口（单测全量校验所有 `SourceLink`），同步拓扑与 `ipctest`（17/17）/`svcrecovertest` 文案，修复 `QemuSession.enqueue()` 重置竞态与 `fscktest` 已挂载前置自动 `umount`，最后完成全量 28 项双架构 `verify-all`、Web 单测/实机测试与 Docker 端到端验证。

## Prompt

```text
那个我合成之后放到pubilic/audio里面了，后面你处理一下
```

```text
感觉bug好多啊，连用户态shell与应用工具都不能选中，话说我一开始不是都说了要灵活调整吗，概念图总归是概念图，不合理的地方要灵活处理啊
```

```text
这里渲染出去了，很不自然啊，还有就是上面这个bench 01？？？我都说了，不要死模仿概念图啊劳累
```

```text
继续，还有就是把其他不自然的地方揪出来
```

```text
同步远程仓库后再次检查优化，确保没问题后开个PR
```
