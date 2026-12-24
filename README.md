<div align="center">

# HN-xv6

面向 **RISC-V 64** 与 **LoongArch64** 双架构的 xv6 纯机制微内核操作系统

<p>
  <a href="docs/architecture/README.md"><img src="https://img.shields.io/badge/平台-RISC--V%2064%20%C2%B7%20LoongArch64-2563EB" alt="平台" /></a>
  <a href="docs/architecture/README.md"><img src="https://img.shields.io/badge/文件系统-xv6fs%20%C2%B7%20ext2%20%C2%B7%20FAT32-0F766E" alt="文件系统" /></a>
  <a href="docs/architecture/README.md"><img src="https://img.shields.io/badge/架构-纯机制微内核-D97706" alt="架构" /></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/开源协议-BSD--2--Clause-475569" alt="开源协议" /></a>
</p>

[项目简介](#项目简介) · [系统架构](#系统架构) · [故障自愈](#故障隔离与自愈) · [性能基准](#双架构性能概览) · [快速开始](#快速开始) · [文档导航](#文档导航)

</div>

---

## 项目简介

本项目参加 **2026 年全国大学生计算机系统能力大赛操作系统设计赛（中西部与华南区域赛）**，赛题为 **AI 辅助的 xv6 微内核化重构**。

项目基于 MIT `xv6-riscv rev5` 与 2026 北航扩展版基线（`xv6-vfs-hal`），将文件系统、VFS、块缓存与常规外设驱动彻底迁出内核态，在保持双架构与三文件系统完整兼容的同时，实现了进程级故障隔离、运行期崩溃自愈与显著的性能提升。

## 核心亮点

- **彻底的微内核化拆分**：文件系统、VFS、块缓存与常规驱动全部移入用户态，内核仅保留进程调度、虚存管理、纯 IPC 传输与受控设备映射；内核代码段精简 **15%**、源码减少 **23.6%**，自动化符号门禁确保内核零残留。
- **进程级故障隔离与运行期自愈**：7 个常驻服务运行在各自独立的地址空间内，任一服务崩溃均不影响内核与无关业务；监管进程从只读内存镜像原位重启故障服务，并自动完成卷重挂、日志重放、脏位修复与崩溃循环熔断。
- **超越宏内核基线的端到端性能**：通过双架构写时复制（COW）、同步 IPC 本地核直递与系统调用合并、各文件系统独立块缓存以及 16 KiB 批量 I/O，在保持完整隔离边界的同时，双架构文件读写与综合回归较重构前宏内核基线提速 **2.3×–5.5×**。
- **从死锁到野 DMA 的系统级安全边界**：基于最小权限能力令牌与严格单向服务拓扑，在内核态直接截断跨服务循环死锁；无 IOMMU 环境下，驱动异常退出时由双架构硬件确认 DMA 停机后再回收物理页，块驱动按不可伪造卷标识防止分区越界访问。
- **双架构对称支持与高覆盖回归**：同一套架构与服务栈原生运行于 **RISC-V 64** 与 **LoongArch64**，完整支持 **xv6fs（日志恢复）**、**ext2** 与 **FAT32（长文件名）**，28 项双架构并发回归套件与完整 `usertests` 全部通过。

---

## 系统架构

系统通过只读内存镜像嵌入 8 个核心服务程序（`init` 与 7 个常驻服务），构成严格单向依赖的分层拓扑：同步调用严格下行，异步就绪事件仅以非阻塞通知向上传递，从结构上杜绝循环阻塞。

![微内核分层与服务拓扑](docs/assets/architecture.svg)

> 各服务详细职责、IPC 能力状态机、抽象 ELF 流装载与双架构硬件抽象设计，见 **[系统架构文档](docs/architecture/README.md)**。

---

## 故障隔离与自愈

当任一常驻服务发生异常退出时，内核立即隔离故障并完成硬件与 DMA 静默清理，监管进程随后从只读内存镜像原位拉起新实例并恢复业务状态；若服务在短时间内反复崩溃，则自动触发退避熔断。

![服务故障隔离与自愈流程](docs/assets/fault-recovery.svg)

---

## 双架构性能概览

在相同宿主机与 QEMU 11.1.3（3 核）环境下，对比重构前宏内核基线与当前纯微内核的端到端耗时：无论是三类文件系统的顺序读写，还是覆盖进程/虚存/管道/文件的 `usertests -q` 综合负载，微内核在 RISC-V 64 与 LoongArch64 均较重构前基线取得明显领先。

![双架构量化性能对比](docs/assets/benchmark.svg)

> 完整测试环境、静态体量对比、guest ticks 明细、IPC 与服务自愈专项耗时及复现步骤，见 **[双架构量化性能基准报告](docs/benchmark.md)**。

---

## 快速开始

### 1. 环境准备

本地开发可通过自检脚本核对双架构交叉工具链与 QEMU（`>= 7.2`，LoongArch64 推荐 `>= 8.2`），如需运行实机 Web 控制台还需 Node.js `>= 20`；或直接使用预装全部依赖的 [`Dockerfile`](Dockerfile)：

```bash
# 本地环境检查与实机 Web 控制台启动
bash tests/check_env.sh
make web                                                      # 本地启动 Web 控制台（http://127.0.0.1:4173，支持 RV64 ↔ LA64 切换）

# 或使用 Docker 开箱即用环境（Windows / macOS / Linux 通用，已预构建双架构镜像与 Web 控制台）
docker build -t xv6-microkernel .
docker run --rm -it xv6-microkernel                           # 进入交互开发终端
docker run --rm -p 4173:4173 xv6-microkernel make web         # 启动实机 Web 控制台，浏览器打开 http://localhost:4173
```

### 2. 双架构构建与交互运行

编译产物按架构隔离输出至 `build/riscv/` 与 `build/loongarch/`，启动 QEMU 后按 `Ctrl-A X` 退出：

```bash
# RISC-V 64（默认）
make -C src ARCH=riscv kernel/kernel fs.img
make -C src ARCH=riscv CPUS=3 qemu

# LoongArch64
make -C src ARCH=loongarch kernel/kernel fs.img
make -C src ARCH=loongarch CPUS=3 qemu
```

进入 xv6 shell 后，可直接体验多文件系统挂载、离线一致性检查与全服务崩溃自愈：

```sh
mkdir /mnt
mount ext2 /mnt
ls /mnt
umount /mnt
fsck ext2
svcrecovertest
```

### 3. 自动化回归验证

```bash
python3 .github/scripts/check_repo.py          # 静态链接、ABI 纯洁性与内核符号门禁
make test-parallel SUITES="microkernel fsck"   # 并发运行指定双架构套件
make verify-all                                # 全量 28 项双架构并发回归
```

> 全部 14 类（28 项）测试套件说明、单架构调试与完整慢速 `usertests` 用法，见 **[测试与验证指南](tests/README.md)**。

---

## 仓库结构

```text
.
├── src/
│   ├── kernel/         # 纯机制微内核（core/ ipc/ mm/ dev/ include/ arch/{riscv,loongarch}/）
│   ├── abi/            # 平台无关跨层协议头（blk / console / exec / fs / proc_hook / uart / vfs）
│   ├── include/        # 用户态共享文件系统与 FD 头文件
│   ├── user/           # 运行时库（lib/）、核心服务（srv/）、命令工具（bin/）与测例（tests/）
│   └── mkfs/           # xv6fs / FAT32 / initramfs 镜像打包工具
├── tests/              # 13 套双架构 QEMU 套件、并发调度器（runner/）与测试指南
├── web/                # 双架构实机 Web 控制台（博朗工业仪表 UI、QEMU 桥接与离线语音放映）
├── docs/               # 架构设计、性能基准、基线审计、矢量图示、AI 提示词与合规说明
├── .github/            # 双架构 CI 工作流与静态门禁（check_repo.py）
├── Dockerfile          # Ubuntu 24.04 双架构参考开发镜像
└── Makefile            # 顶层双架构并发测试与全量验证入口
```

## 文档导航

| 文档                                    | 内容说明                                                                                               |
|:------------------------------------- |:-------------------------------------------------------------------------------------------------- |
| [系统架构设计](docs/architecture/README.md) | 微内核分层拓扑、能力化 IPC、硬件 DMA 静默、服务监管自愈与演进方向                                                              |
| [项目开发日志](docs/development-log.md) | 按开发阶段记录重构过程、代表性提交与 PR、问题修正和阶段性测试运行记录 |
| [量化性能基准](docs/benchmark.md)           | 双架构宏内核 vs 微内核端到端性能数据、内核体量对比与复现步骤                                                                   |
| [Web 控制台方案](docs/web-console.md)        | 双架构实机交互控制台、8 进程故障自愈与熔断实验矩阵、离线语音放映架构                                                              |
| [测试与验证指南](tests/README.md)            | 28 项双架构测试套件说明、并发运行参数与静态门禁                                                                          |
| [基线审计与陷阱](docs/baseline/README.md)    | 原始基线 57 项缺陷闭环（[`bugs.md`](docs/baseline/bugs.md)）与 21 项双架构陷阱（[`traps.md`](docs/baseline/traps.md)） |
| [AI 提示词归档](docs/AI_prompts/README.md) | 关键架构取舍、复杂排障与构建改造的原始提示词记录                                                                           |
| [开发与协作规范](AGENTS.md)                  | 分层验证契约、仓库不变量与安全边界                                                                                  |
| [开源合规清单](docs/compliance.md)          | 开源协议体系、上游基线锚点与逐文件第三方源码来源                                                                           |

---

## 许可证与合规说明

原始 MIT `xv6-riscv rev5` 源码保留 MIT License（见 [`src/LICENSE`](src/LICENSE)）；本队（`OS_proj7-dev`）及 2026 北航扩展版基线（[`xv6-vfs-hal`](https://gitlab.eduxiji.net/educg-group-48534-3136859/T2026100069911110-2748)）新增代码采用 **BSD-2-Clause License**（见 [`LICENSE`](LICENSE)）；LoongArch64 初始移植参考 [`xv6-loongarch-exp`](https://github.com/SKT-CPUOS/xv6-loongarch-exp)；赛题官方 VFS 测试用例源自 [`yanjun-wen/xv6-extend-vfs`](https://github.com/yanjun-wen/xv6-extend-vfs)（`GPL-3.0-only`，独立用户态测试源码，见 [`LICENSES/GPL-3.0-only.txt`](LICENSES/GPL-3.0-only.txt) 与 [`tests/VFS_TESTS_PIN.txt`](tests/VFS_TESTS_PIN.txt)）。自撰技术文档与图示遵循 **CC-BY-SA 4.0**。逐文件来源与完整声明见 [`NOTICE`](NOTICE) 与 [`docs/compliance.md`](docs/compliance.md)。

**AI 辅助声明**：本项目采用“架构师定边界与不变量、AI 辅助迭代实现、双架构全量回归与静态门禁把关”的协作模式，所有关键设计决策与排障提示词均归档于 [`docs/AI_prompts/`](docs/AI_prompts/README.md)。
