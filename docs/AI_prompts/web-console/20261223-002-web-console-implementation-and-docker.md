# Web 控制台实机实现、服务自愈排障与 Docker 一键化集成

- **日期**：2026-12-23
- **作者**：ffbecn
- **工具**：Antigravity CLI
- **模型**：Gemini Neon

## 任务说明

基于 [`docs/web-console.md`](../../web-console.md) 与概念图 [`docs/assets/web-console-concept.png`](../../assets/web-console-concept.png) 落地 **HN-xv6 双架构纯机制微内核实机 Web 控制台**，并在实机回归过程中完成多项根因修复与容器交付收口：

1. **微内核实机控制台全栈落地**：修复 `src/user/srv/init.c` 中 `kill vfsd` 后 `sleep_and_reap(2)` 回收死服务直接落入 `wait()` 导致不重启的竞态缺陷；构建 `web/server/` 实机 QEMU 桥接层（隔离临时 `fs.img`、PGID 进程组回收、UART 24B 分块流控队列、白名单只读源码读取）及博朗工业仪表风格三视图前端（分层拓扑与因果 IPC 脉冲、三卷文件浏览器、双架构性能对比与 4 项核心不变量一键验真、7 段事件屏障同步离线语音放映）。
2. **实机故障同步与构建优化**：针对运行 `svcrecovertest`/`fscktest` 或强杀 `consoled`/`uartd` 后点杀 `fat32d`/`ext2d` 出现的 PID 失同步与卡死问题，将串口解析器改为无行首锚定的全局扫描，在关键操作前后以静默 `Ctrl-P` 核对内核 `proc[]` 快照，补齐 `consoled`/`uartd`/`vfsd` 的新 Shell 就绪同步及 `init` 5 秒快速重启窗口冷却等待，并通过 Vite `manualChunks` 拆分 `@xterm` 与 `react` 消除 500 kB 打包警告。
3. **跨平台 Docker 交付集成**：在不触碰 CI 共用 `toolchain` 阶段的前提下，于 `Dockerfile` 的 `dev` 阶段集成多架构 Node.js 22 LTS 并预构建双架构内核镜像与 Web 控制台，更新 `.dockerignore`、增量 `Makefile` `make web` 入口与 `README.md`，支持 Windows / macOS / Linux 一条命令启动浏览器实机访问，并完成双架构实机与 Docker 容器端到端验证。

## Prompt

```text
按照docs/web-console里面的计划实现web控制台，概念图可以参考asets里面的web-console图片，如果方案里面有不合理的地方你可以自行灵活调整
```

```text
进行原子提交噢
```

```text
帮我把现在的 web 控制台修一下，顺便直接集成进现有的 Dockerfile 里，有几个事：

1. 先修一下刚才发现的几个毛病：跑完测试或者杀掉一些服务之后，再点杀 fat32d、ext2d 这些容易对不上号或者卡住恢复不了，顺便把 make web 打包时那个超过 500kB 的黄色警告消掉。
2. 复用现有的 Dockerfile（别动 CI 用的 toolchain 阶段，直接接在后面的 dev 阶段里装好 Node 和预构建好 web 控制台，记得补上 .dockerignore），让评委不管用 Windows 还是 Mac 还是 Linux，用同一个镜像就能一条命令把 web 控制台拉起来，浏览器直接访问，不用自己配环境，顺便把 README 里的启动说明也补一句。
3. 改完实机测一下双架构和 Docker 里能不能正常跑，记得按模块做原子提交和记录提示词
```
