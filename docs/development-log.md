# AI 辅助的 xv6 微内核化重构：项目开发日志

**文档作者：** 项目开发团队  
**项目仓库：** [suxinlan98/OS_proj7-dev](https://github.com/suxinlan98/OS_proj7-dev)  
**文档状态：** 定稿候选  
**参考主线：** `6a8cea471a9227c06109c14be3605d233f4db3fb`  
**原开发日志基线：** `26e1b913184096287cdf904a036c32ccf1de081e`

本项目以 MIT xv6-riscv rev5 与 2026 年 BUAA 扩展版本为基础，面向 RISC-V64 与 LoongArch64 两个架构开展微内核化重构。项目的核心目标是将 VFS、文件系统、块设备驱动、Console 和串口等业务迁出内核，交由用户态服务承担；内核保留进程与虚拟内存管理、IPC、Capability、异常与中断处理以及硬件资源授权等基础机制。目前系统由 init 服务管理器以及 `uartd`、`consoled`、`virtio_diskd`、`xv6fsd`、`ext2d`、`fat32d`、`vfsd` 七个常驻用户态服务组成。

开发工作围绕三条主线展开：将文件系统和设备 I/O 业务逐步迁移到用户态；建立支撑服务协作的 IPC、Capability 和硬件资源管理机制；完善服务退出、崩溃恢复、文件系统一致性以及双架构验证。随着服务用户态化，团队又陆续处理了 Endpoint 生命周期、服务监督、崩溃自愈和单线程服务阻塞等工程问题，并在项目后期完成 Web 宿主机演示工具、Docker 集成和设计方案 V0.3 等交付材料。

相关材料：

- 系统设计方案：`docs/design/`
- 优势与创新点分析：`docs/优势与创新点分析.md`
- AI 辅助开发说明与 Prompt：`docs/AI辅助开发说明.md`、`docs/AI_prompts/`
- 仓库目录、构建与测试入口：根目录 `README.md`

## 目录

- [第一章：开发路线与重要进展](#第一章开发路线与重要进展)
  - [1.1 开发阶段概览](#11-开发阶段概览)
  - [1.2 重要阶段成果](#12-重要阶段成果)
- [第二章：主要问题与解决方法](#第二章主要问题与解决方法)
  - [2.1 IPC 与 Endpoint 生命周期管理](#21-ipc-与-endpoint-生命周期管理)
  - [2.2 服务崩溃后的资源清理与恢复](#22-服务崩溃后的资源清理与恢复)
  - [2.3 文件系统崩溃一致性与自愈](#23-文件系统崩溃一致性与自愈)
  - [2.4 单线程服务阻塞与异步处理](#24-单线程服务阻塞与异步处理)
  - [2.5 双架构硬件适配与平台问题](#25-双架构硬件适配与平台问题)
- [第三章：阶段性测试情况](#第三章阶段性测试情况)
- [第四章：团队开发者与协作方式](#第四章团队开发者与协作方式)
  - [4.1 团队开发者](#41-团队开发者)
  - [4.2 实际开发与协作方式](#42-实际开发与协作方式)
  - [4.3 协作特点](#43-协作特点)
- [第五章：比赛收获](#第五章比赛收获)

## 第一章：开发路线与重要进展

### 1.1 开发阶段概览

> 阶段划分根据实际开发过程回溯归纳，不是项目启动时制定的正式计划。各阶段存在时间交叉，体现不同开发工作线的并行推进。

| 阶段 | 时间与阶段目标 | 主要实现进展 | 代表性提交或 PR |
|---|---|---|---|
| 一 | 2026-11-24 至 11-25：完成基线诊断与架构探索，验证双架构可行性 | 梳理 xv6 与 2026 BUAA 扩展环境基线，确定内核与用户态服务边界；完成 LoongArch 副核最小探针、服务进程槽位预留、双架构构建隔离和 CI | [`e5fcf65`](https://github.com/suxinlan98/OS_proj7-dev/commit/e5fcf65f8ca5d1de762113ed28eb7dd7c83f6f99)、[`d8ba077`](https://github.com/suxinlan98/OS_proj7-dev/commit/d8ba077a8e0f8491d89e68a18e4efb811b3321bf)、[`8dc9d7c`](https://github.com/suxinlan98/OS_proj7-dev/commit/8dc9d7cd19a363fbdbceadd41f0aded66507c24b)、PR [#1](https://github.com/suxinlan98/OS_proj7-dev/pull/1) |
| 二 | 2026-11-26 至 12-06：建立 IPC 与内存传递基础，启动用户态驱动和 VFS | 实现 Endpoint、Capability、请求/回复与 IRQ 路由、initramfs、双架构 COW 和 IPC Grant；完成 `dvmmap`、`early_uart`、用户态 UART/Console、中心化 `vfsd` 及服务 Capability/IRQ 授权 | PR [#3](https://github.com/suxinlan98/OS_proj7-dev/pull/3)、[#6](https://github.com/suxinlan98/OS_proj7-dev/pull/6)、[#13](https://github.com/suxinlan98/OS_proj7-dev/pull/13)、[#14](https://github.com/suxinlan98/OS_proj7-dev/pull/14)、[`3cf7290`](https://github.com/suxinlan98/OS_proj7-dev/commit/3cf72905d48419decf7888bde52f9b0eb83be36b) |
| 三 | 2026-12-07 至 12-12：将文件系统与块 I/O 全栈迁移到用户态 | 引入固定物理内存分配、用户态 `virtio_diskd`、`bcache` 和 vnode 分层；迁移 `xv6fsd`、`ext2d`、`fat32d` 与用户态 VFS，移除内核文件系统、VFS 和旧块缓存；建立统一文件系统 ABI、ELF 字节流加载和符号门禁 | PR [#16](https://github.com/suxinlan98/OS_proj7-dev/pull/16)、[#18](https://github.com/suxinlan98/OS_proj7-dev/pull/18)、[#20](https://github.com/suxinlan98/OS_proj7-dev/pull/20)、[#23](https://github.com/suxinlan98/OS_proj7-dev/pull/23) |
| 四 | 2026-12-09 至 12-21：形成服务监督、资源回收与 IPC 生命周期闭环 | init 增加服务监督、重启退避与失败 spawn 清理；退出路径完成 IRQ/DMA 清理；IPC 引入单接收者与 `receiver_epoch`、`exec` 后旧状态清理和依赖拓扑 Tier；VFS 重挂载、恢复测试及多项驱动/缓存问题得到修正 | [`5d52fa4`](https://github.com/suxinlan98/OS_proj7-dev/commit/5d52fa4920deb27726649de4e0ca7ecc1cd05de5)、[`1a2e5c5`](https://github.com/suxinlan98/OS_proj7-dev/commit/1a2e5c5abfaa425e63eb77f9544c8317d26126e2)、[`e82324c`](https://github.com/suxinlan98/OS_proj7-dev/commit/e82324c16f97408b0d2cacf9f42716c033409736)、[`ea3afad`](https://github.com/suxinlan98/OS_proj7-dev/commit/ea3afad99e0bcc54d14a03e8bc85b42ed5a1129e)、[`3563e5a`](https://github.com/suxinlan98/OS_proj7-dev/commit/3563e5ac7dd4e0af894b5597728fa92941e338c0) |
| 五 | 2026-12-19 至 12-23：完善文件系统自愈、审计修正与性能优化 | 补齐 `execve` 与环境变量/PATH；增加 ext2/FAT32 dirty-bit 自愈、fsck v2 和自动重挂载；推进架构清理、dcache、并行测试与多项性能优化；复核审计计划并修正确认成立的问题，引入 Capability 具名查找和 trap/ecall 路径优化 | PR [#72](https://github.com/suxinlan98/OS_proj7-dev/pull/72)、[#81](https://github.com/suxinlan98/OS_proj7-dev/pull/81)、[`f50f994`](https://github.com/suxinlan98/OS_proj7-dev/commit/f50f9948b2a23b8dbb01e927ef7dcabbb6ddbe08)、[`58a87ba`](https://github.com/suxinlan98/OS_proj7-dev/commit/58a87ba9e0c6a2eab6e41b8c493e11be2681d418)、PR [#88](https://github.com/suxinlan98/OS_proj7-dev/pull/88) |
| 六 | 2026-12-23 至 12-25：完善异步机制并完成项目交付 | 完成 Console TX 背压处理、每进程 `mm_lock`、AsyncCall 与异步文件系统路径；完成答辩 PPT、开发日志初稿、Web 控制台与 Docker 集成、设计方案 V0.3 及相关交付材料 | PR [#89](https://github.com/suxinlan98/OS_proj7-dev/pull/89)、[#90](https://github.com/suxinlan98/OS_proj7-dev/pull/90)、[#91](https://github.com/suxinlan98/OS_proj7-dev/pull/91)、[#92](https://github.com/suxinlan98/OS_proj7-dev/pull/92)、[#93](https://github.com/suxinlan98/OS_proj7-dev/pull/93) |

### 1.2 重要阶段成果

**基线探索与双架构起步（阶段一）。** 团队完成 xv6 与 2026 BUAA 扩展环境基线诊断，明确内核与用户态服务边界，并验证 LoongArch64 启动、双架构构建隔离和 CI 路径，为后续迁移建立起点（PR [#1](https://github.com/suxinlan98/OS_proj7-dev/pull/1)）。

**IPC、内存传递与用户态服务起步（阶段二）。** 团队建立 IPC、Capability、IRQ 路由和内存传递基础，完成用户态 UART、Console 与中心化 `vfsd` 的起步，并接入服务 Capability/IRQ 授权（PR [#13](https://github.com/suxinlan98/OS_proj7-dev/pull/13)、[#14](https://github.com/suxinlan98/OS_proj7-dev/pull/14)、[`3cf7290`](https://github.com/suxinlan98/OS_proj7-dev/commit/3cf72905d48419decf7888bde52f9b0eb83be36b)）。这一阶段还修正了 WAL 并发写准入和崩溃测试驱动问题。

**文件系统与块 I/O 全栈迁移（阶段三）。** 团队将 `virtio_diskd`、bcache、xv6fs、ext2、FAT32 和用户态 VFS 迁出内核，建立统一文件系统 ABI 与 ELF 字节流加载路径，并移除内核中的普通文件系统、VFS 和旧块缓存（PR [#16](https://github.com/suxinlan98/OS_proj7-dev/pull/16)、[#18](https://github.com/suxinlan98/OS_proj7-dev/pull/18)、[#20](https://github.com/suxinlan98/OS_proj7-dev/pull/20)、[#23](https://github.com/suxinlan98/OS_proj7-dev/pull/23)）。

**服务监督、资源回收与 IPC 生命周期收敛（阶段四）。** 团队完成 init 服务监督与重启退避、退出路径设备资源清理、IPC 接收者代际与依赖拓扑，并补齐 VFS 重挂载、服务恢复测试及多项驱动和缓存修正（PR [#27](https://github.com/suxinlan98/OS_proj7-dev/pull/27)、[#29](https://github.com/suxinlan98/OS_proj7-dev/pull/29)、[#44](https://github.com/suxinlan98/OS_proj7-dev/pull/44)、[#48](https://github.com/suxinlan98/OS_proj7-dev/pull/48)、[#49](https://github.com/suxinlan98/OS_proj7-dev/pull/49)、[#52](https://github.com/suxinlan98/OS_proj7-dev/pull/52)、[#56](https://github.com/suxinlan98/OS_proj7-dev/pull/56)）。

**文件系统自愈、审计修正与性能优化（阶段五）。** 团队补充 `execve`、环境变量与 PATH 支持，完成 ext2/FAT32 dirty-bit 自愈、fsck v2、自动重挂载、多轮审计修正和 Capability 具名查找，并推进文件 I/O、缓存、IPC 与双架构陷入路径优化（PR [#72](https://github.com/suxinlan98/OS_proj7-dev/pull/72)、[#81](https://github.com/suxinlan98/OS_proj7-dev/pull/81)、[#85](https://github.com/suxinlan98/OS_proj7-dev/pull/85)、[#88](https://github.com/suxinlan98/OS_proj7-dev/pull/88)）。同期同步适用的 2026 xv6-riscv 上游修复（PR [#79](https://github.com/suxinlan98/OS_proj7-dev/pull/79)）。

**异步机制完善与项目交付（阶段六）。** 团队完成 Console TX 背压、每进程 `mm_lock` 与 AsyncCall，并将异步处理扩展到 bcache、WAL 和 VFS 文件系统路径（PR [#89](https://github.com/suxinlan98/OS_proj7-dev/pull/89)、[#90](https://github.com/suxinlan98/OS_proj7-dev/pull/90)、[#91](https://github.com/suxinlan98/OS_proj7-dev/pull/91)）。项目同期完成答辩 PPT、开发日志初稿，以及下述 Web 控制台和设计方案 V0.3 交付材料。

**Web 控制台与 Docker 集成（PR [#92](https://github.com/suxinlan98/OS_proj7-dev/pull/92)）。** 新增 `web/` 宿主机演示与控制工具，提供基于 QEMU/PTY 的终端会话、拓扑与卷浏览、离线旁白和遥测接口，并配套前端构建与 Docker `dev` 环境，用于在宿主机上运行和展示 Guest 系统。该工具位于宿主机侧，不属于 Guest 常驻服务；PR #92 已合入实现代码，控制台整体验收尚未完成。

**设计方案 V0.3 与交付材料（PR [#93](https://github.com/suxinlan98/OS_proj7-dev/pull/93)）。** PR #93 新增 `docs/design/设计方案.md`（V0.3 可编辑初稿）、可编辑 DOCX、10 幅机制示意图、5 幅历史基准对比图及历史数据表，用于汇总系统设计和阶段性能分析，实现基线为 `26e1b91`。性能图来自 `docs/benchmark.md` 的历史对比数据（[`7f7be24`](https://github.com/suxinlan98/OS_proj7-dev/commit/7f7be2494368eed4baf20e7d941c4dce56d3530b)，2026-12-22），比较对象为 `c4efc2f` 与报告时点主干，属于历史结果，不是最新主线实测。

## 第二章：主要问题与解决方法

### 2.1 IPC 与 Endpoint 生命周期管理

**问题：** 服务用户态化后，请求、回复、通知和能力授予都跨越进程边界。服务会退出、被 `exec` 替换，或在崩溃后由 init 重启，Endpoint 也会经历接收者更替。旧接收者、旧地址空间或旧进程槽位的状态若未及时失效，就可能导致退出路径死锁、陈旧通知或回复错投、`exec` 后残留等待关系，以及同步调用环路。

**处理：** 团队将 IPC 状态视为随进程映像和接收者代际失效的资源。进程退出时先拆除 IPC 再通知其他服务，随后建立单接收者 `CAP_R` 所有权和 `receiver_epoch` 代际标记，使旧通知和旧回复不能作用于新接收者；`exec` 时清理镜像绑定的 Capability 和阻塞回复者；通过 `topo_tier`/`EIPC_TOPO` 对进程依赖拓扑施加方向约束并显式截断不安全调用；拒绝同步自调用；同时以名称查找 Capability 取代硬编码槽位，并统一跨进程操作和 `fork` 路径的锁顺序。

**成果：** 相关修正进入 PR #27、#48、#49、#52、#80、#82 和 #84，代表性提交包括 [`5d52fa4`](https://github.com/suxinlan98/OS_proj7-dev/commit/5d52fa4920deb27726649de4e0ca7ecc1cd05de5)（kexit 中先拆除 IPC）、[`e82324c`](https://github.com/suxinlan98/OS_proj7-dev/commit/e82324c16f97408b0d2cacf9f42716c033409736)（单接收者与 `receiver_epoch`）、[`ea3afad`](https://github.com/suxinlan98/OS_proj7-dev/commit/ea3afad99e0bcc54d14a03e8bc85b42ed5a1129e)（`exec` 清理）、[`3563e5a`](https://github.com/suxinlan98/OS_proj7-dev/commit/3563e5ac7dd4e0af894b5597728fa92941e338c0)（依赖拓扑 Tier）和 [`6f29c21`](https://github.com/suxinlan98/OS_proj7-dev/commit/6f29c214beb25d93ea628d38cd041862036dc33b)（Capability 具名查找）。测试侧覆盖 `ipctest` 的单接收者、拓扑截断、Capability 继承和 Grant 安全场景。

**边界：** 单接收者规则限定 Endpoint 的接收者所有权；`topo_tier` 仅对当前服务模型中选定的同步 IPC 调用方向施加约束，不构成对任意 IPC 调用图无环或全局无死锁的证明。错误码和 Capability 查找语义构成服务和测试共同依赖的接口，修改时需同步维护。

### 2.2 服务崩溃后的资源清理与恢复

**问题：** 设备驱动和文件系统服务崩溃后，若 IRQ、MMIO 映射或 DMA 未停止，硬件可能在页表释放后继续访问内存；若 VFS 和 backend 的挂载、打开文件、目录句柄及在途请求不随服务实例失效，重启后的服务可能复用陈旧状态，导致调用者长期阻塞或操作落到错误对象。

**处理：** 团队将“服务实例失效”作为显式状态处理。init 负责任务监督、重启退避和失败 spawn 清理；进程退出路径在阻塞等待用户态通知之前完成 IRQ 清理并执行 DMA quiesce；确认设备不再访问相关内存后再释放映射和页面，无法确认安全时隔离相关页面。VFS 在 backend 或自身重启后递增代际，使旧回复和旧句柄失效，并按挂载类型自动重挂载；在途调用和阻塞读写得到失败返回或唤醒。旧 FD、目录句柄和 cwd 不做透明回放，应用需要重新打开资源。

**成果：** 代表性工作包括 [`1a2e5c5`](https://github.com/suxinlan98/OS_proj7-dev/commit/1a2e5c5abfaa425e63eb77f9544c8317d26126e2)（init 服务监督与重启退避，PR #29）、[`8f43e13`](https://github.com/suxinlan98/OS_proj7-dev/commit/8f43e1326995f77c68548322586cfd17034978ab)（退出前 IRQ/DMA quiesce，PR #56）、[`423d708`](https://github.com/suxinlan98/OS_proj7-dev/commit/423d708868e44d74a859634c175a83fd65373ade)（根挂载自动重挂与 generation invalidation，PR #51）、[`06b2904`](https://github.com/suxinlan98/OS_proj7-dev/commit/06b290446c2d0a093ef47e757f2706ccd8f15b5d)（VFS 客户端重启重挂，PR #44）和 [`a7f8872`](https://github.com/suxinlan98/OS_proj7-dev/commit/a7f887237b6157e0e960abe4781fd52fc1565f2c)（ext2/FAT32 自动重挂，PR #81）。`svcrecovertest`、`vfsrecovertest` 和 `vfsinflighttest` 分别覆盖驱动与文件系统服务崩溃重启、vfsd 重启后的活动挂载/打开引用以及阻塞调用者恢复。

**边界：** 这些机制用于当前支持的服务模型中的资源清理与服务恢复，不提供进程检查点、透明会话回放或跨服务分布式事务回滚。DMA quiesce 也不等于所有在途 I/O 已完成或数据已持久化。

### 2.3 文件系统崩溃一致性与自愈

**问题：** 文件系统与块缓存迁到用户态后，数据路径跨越多个服务和请求阶段，崩溃可能发生在 WAL 提交、缓存回写、目录更新、inode 释放或数据写回之间。重启后若缺乏恢复机制，可能出现元数据与数据不一致、已 unlink 但仍被打开的文件或目录残留、dirty 状态丢失等问题；项目同时支持 xv6fs、ext2 和 FAT32，三者需要分别处理各自的持久化约束。

**处理：** xv6fs 通过物理 redo WAL 恢复日志覆盖范围内的更新，并在挂载时扫描、回收孤儿 inode 和目录；bcache 维护 `dirty`/`valid` 不变量，并在 WAL abort 后使相关缓存失效；ext2/FAT32 修正目录偏移回绕、FAT32 `0x00` 哨兵和元数据一致性问题，通过 dirty-bit 标记触发自愈检查，并增加用户态 `fsck` 工具及 `VFS_OP_FSCK` 路径。后端服务重启后，VFS 通过自动重挂载接入恢复流程。

**成果：** 代表性工作包括 [`bc1772f`](https://github.com/suxinlan98/OS_proj7-dev/commit/bc1772fd838691570926f1d7445d391e60cd8e31)（WAL 并发公平准入）、PR #72（ext2/FAT32 dirty-bit 自愈与 fsck v2，含 [`989a249`](https://github.com/suxinlan98/OS_proj7-dev/commit/989a249504ea1572bc97a6547a16846abe4536b1) 等提交）、[`bb87bcb`](https://github.com/suxinlan98/OS_proj7-dev/commit/bb87bcb39f3c4510c1080248e18409c58937216c) 与 [`60b79f0`](https://github.com/suxinlan98/OS_proj7-dev/commit/60b79f011078f50e61808b319f56d8ddae18bb83)（bcache、xv6fs、ext2/FAT32 审计修正，PR #85）、PR #81（崩溃后自动重挂）以及 fsck 自愈测试（PR #72）。`tests/fsck/run.sh` 覆盖干净文件系统检查、活动挂载拒绝、崩溃后孤儿回收和 dirty-bit 自愈，独立的 `crash` 入口用于 WAL 崩溃恢复测试。

**边界：** WAL redo 仅覆盖 xv6fs 日志协议范围；ext2/FAT32 的自愈和 fsck v2 针对已实现的 dirty 状态、目录和元数据问题，不等同于完整 POSIX 一致性或任意介质故障下的恢复保证。

### 2.4 单线程服务阻塞与异步处理

本案例包含两个不同层次的问题：Console TX 背压发生在硬件发送环有限的输出链路上，AsyncCall 则用于文件系统和服务间慢 I/O 的异步请求。两者都减少单线程服务的事件循环阻塞，但接口、状态管理和数据生命周期不同，不属同一套接口。

#### Console TX 背压与延迟回复

**问题：** Console 写入经过 `vfsd → consoled → uartd`。UART 发送环容量有限且串口速率远低于 CPU，大块写入时驱动缓冲很快满载，若 `uartd` 原地等待，`consoled` 和 `vfsd` 会依次阻塞，影响其他文件系统请求的处理。

**处理：** 团队采用显式背压和低水位唤醒：`uartd`/`consoled` 在缓冲不足时返回 `UART_AGAIN` 或 `CONSOLE_AGAIN`，不原地阻塞；TX 占用降到低水位后，通过 `CAP_N` 通知链唤醒上游；`vfsd` 保存未完成写的偏移和等待者，将原始请求挂入延迟回复队列，在后续事件中推进剩余字节并最终完成原请求，同时保持输出顺序和字节完整性。

**成果：** [`51f50f3`](https://github.com/suxinlan98/OS_proj7-dev/commit/51f50f3818929f15f97612ef92e5bb3e2e05ff82) 实现非阻塞 Console TX、低水位通知与延迟回复，经 PR #89 合入；`constest` 以连续大输出场景验证 TX 背压处理，在历史提交 `0346778` 的本地 QEMU 记录中输出 `constest: ALL_OK`。

**边界：** TX 缓冲和低水位为固定大小，持续高速输出时调用者仍需等待背压解除；该机制解决 Console 路径阻塞，不提供通用异步请求句柄，也不改变文件系统 I/O 的异步模型。

#### AsyncCall 与地址空间并发

**问题：** 同步 IPC 在 `vfsd → *fsd`、bcache/WAL 或磁盘读取期间挂起调用者，也会阻塞单线程服务处理其他请求。若调用者提交请求后继续运行，服务端稍后执行 Grant 拷贝时，调用方地址空间可能已发生 `fork`、`exec`、`exit` 或映射变化；同时接收者重启、调用者退出和未完成请求也需要统一的生命周期管理。

**处理：** 团队为每进程引入 `mm_lock`，统一跨地址空间逐页解析、映射、拷贝与地址空间变更操作的并发关系，并以确定性的双进程锁顺序避免死锁。在此基础上实现纯消息 AsyncCall，通过 `ipc_acall`/`ipc_areap` 和静态槽位、每进程配额管理在途请求；内核记录 Grant 使用中计数、取消标记和接收者代际引用，在调用者退出或接收者代际结束时阻止新提交、排空在途 Grant 并解绑槽位。服务侧通过 `vfs_async` 管理 backend 读写、目录、执行文件读取、挂载/卸载和 fsck，并在 bcache、WAL 与 `fs_server` 中加入异步块流水线和读调度，保持共享 FD 偏移顺序、vnode 写原子性和挂载生命周期互斥。

**成果：** [`dea90e2`](https://github.com/suxinlan98/OS_proj7-dev/commit/dea90e2a870a1c9d798b8fa1202cc7fec5dea876) 实现每进程 `mm_lock` 与跨空间 Grant 保护（PR #90）；[`384be0f`](https://github.com/suxinlan98/OS_proj7-dev/commit/384be0f41255bf732492a754acd6ddb3d19d3c65)（AsyncCall 原语与测试）、[`724d7d9`](https://github.com/suxinlan98/OS_proj7-dev/commit/724d7d96c989e3e7cdc254259038898092435e97)（bcache/文件系统异步流水线）和 [`3136b34`](https://github.com/suxinlan98/OS_proj7-dev/commit/3136b3465c32964576dc7ee6207f4cd19b246a7b)（`vfsd` 异步 backend I/O、挂载和 fsck）构成 PR #91 的核心实现。`ipctest` 覆盖 AsyncCall 批量提交/回收与 Grant 安全，`fdtest` 覆盖异步 VFS 并发场景，`bcachetest` 覆盖异步块流水线。

**边界：** AsyncCall 覆盖的是列明的 bcache、WAL、`fs_server` 和 VFS 操作，不等于所有系统调用自动异步化；静态槽位和每进程配额构成明确的上限，超额时返回 `EIPC_BUSY` 形成背压。取消与排空主要由调用者退出、接收者代际结束或服务关闭驱动，Console TX 仍使用独立的背压路径。

### 2.5 双架构硬件适配与平台问题

**问题：** 项目同时支持 RISC-V64 与 LoongArch64。两架构在副核启动、IPI、PLIC/EXTIOI+APIC 中断控制器、VirtIO-MMIO 与 VirtIO-PCI 传输、PCI ECAM/BAR、DMA 顺序和 UART 中断行为上存在明显差异。若只在一个平台上验证，服务层通用代码即使逻辑正确，也可能在另一平台的启动、中断路由或设备复位阶段失败。

**处理：** 团队将架构差异收敛到 HAL 和架构目录：通过 `hal_boot_secondary()`、`hal_irq_complete_on_hart()`、`hal_dev_quiesce_dma()` 等接口隔离启动、中断完成和 DMA 停止逻辑；驱动按 VirtIO 传输方式区分 MMIO 和 PCI，并把 PCI Bus Master 的开启推迟到 VirtIO reset 与队列设置之后；进程退出和驱动复位遵循“停止新提交和中断→quiesce DMA→释放映射与页”的顺序。构建产物隔离到 `build/<arch>/`，CI 以双架构矩阵运行基线测试和 VFS/SMP 套件。

**成果：** 代表性修正包括 [`d8ba077`](https://github.com/suxinlan98/OS_proj7-dev/commit/d8ba077a8e0f8491d89e68a18e4efb811b3321bf)（LoongArch 副核启动）、[`cdc7e72`](https://github.com/suxinlan98/OS_proj7-dev/commit/cdc7e72526c23625b464d2099c863371da709e9e)（PCI Bus Master 复位顺序，PR #50）、[`7dae73b`](https://github.com/suxinlan98/OS_proj7-dev/commit/7dae73b521ea2c59c5d52de141b7734a67e4c898)（关闭未使用的 UART TX-empty 中断，PR #45）、[`2e22c10`](https://github.com/suxinlan98/OS_proj7-dev/commit/2e22c10e6ea35f4292a8b1836000cdb32b1d08b6) 与 [`8f43e13`](https://github.com/suxinlan98/OS_proj7-dev/commit/8f43e1326995f77c68548322586cfd17034978ab)（DMA quiesce 与退出清理）以及 [`58a87ba`](https://github.com/suxinlan98/OS_proj7-dev/commit/58a87ba9e0c6a2eab6e41b8c493e11be2681d418)（RISC-V PLIC SMP 竞争、LoongArch COREISR 清除范围等修正，PR #84）。项目还同步适用的 2026 xv6-riscv 上游修复（PR #79），并在双架构 CI 中持续构建和测试。

**边界：** 当前双架构支持面向仓库配置的 RISC-V64 与 LoongArch64 QEMU 目标，不意味着覆盖所有 LoongArch 设备平台；DMA quiesce 针对已识别和支持的 PCI 设备，不是任意总线主控的通用隔离机制。

## 第三章：阶段性测试情况

项目已经形成覆盖内核基线、公共 VFS、文件系统、IPC 与服务恢复、并发/SMP、文件系统崩溃恢复和 fsck 的测试体系。以下记录对应提交 `0346778`，属于该阶段的验证结果，不代表最新主线的完整回归结论。

| 测试来源 | 版本与环境 | 结果 |
|---|---|---|
| GitHub Actions Run [51485433854](https://github.com/suxinlan98/OS_proj7-dev/actions/runs/51485433854) | 提交 `0346778`；RISC-V64 与 LoongArch64；包含两架构 Baseline Quick 以及各 12 项 VFS/SMP 套件 | 6/6 jobs 成功 |
| 本地 QEMU | 提交 `0346778`；RISC-V64，`-smp 1` | `constest`、`svcrecovertest`、`vfsinflight` 历史 runner 记录 PASS；串口依次出现 `constest: ALL_OK`、`svcrecovertest: ALL_OK`、`vfsinflighttest: ALL_OK` |

测试体系的主要覆盖范围包括：

- xv6 基线兼容与公共 VFS 语义；
- xv6fs、ext2、FAT32 三种文件系统的读写、持久化与挂载生命周期；
- IPC、Capability、服务恢复和服务间并发；
- SMP 调度与多核一致性场景；
- 文件系统崩溃恢复、孤儿回收、dirty-bit 自愈与 fsck。

测试矩阵、入口和运行方式以 `tests/README.md` 及对应脚本为准；上述 CI 与本地记录仅包含对应套件的结果。

## 第四章：团队开发者与协作方式

### 4.1 团队开发者

项目由罗康予、林梓森、苏莘岚三位团队开发者共同完成。三人的 Git 历史身份依次为 `z0z0r4`、`ffbecn`、`suxinlan98`/`suxinlan`，其中 `suxinlan98` 与 `suxinlan` 同属苏莘岚。下文统一使用真实姓名。

### 4.2 实际开发与协作方式

项目没有预先约定“架构负责人、内核负责人、测试负责人、文档负责人”等固定职能分工。三位团队开发者围绕各自推进的具体模块或问题，分别完成方案设计、代码实现和相应测试验收；在涉及共享 ABI、跨模块接口、PR 集成和系统回归时共同协作。

| 团队开发者 | 主要参与内容 | 代表性工作 |
|---|---|---|
| 罗康予 | IPC、Endpoint、Capability 与进程依赖拓扑；`receiver_epoch` 和相关 IPC 生命周期；地址空间并发保护与 `mm_lock`；Console TX 和相关异步处理；双架构陷入路径及相关内核修正。 | [`e82324c`](https://github.com/suxinlan98/OS_proj7-dev/commit/e82324c16f97408b0d2cacf9f42716c033409736)（单接收者与 `receiver_epoch`，PR #49）；[`ea3afad`](https://github.com/suxinlan98/OS_proj7-dev/commit/ea3afad99e0bcc54d14a03e8bc85b42ed5a1129e)（`exec` 后 IPC 状态清理，PR #48）；[`3563e5a`](https://github.com/suxinlan98/OS_proj7-dev/commit/3563e5ac7dd4e0af894b5597728fa92941e338c0)（依赖拓扑 Tier，PR #52）；[`dea90e2`](https://github.com/suxinlan98/OS_proj7-dev/commit/dea90e2a870a1c9d798b8fa1202cc7fec5dea876)（每进程 `mm_lock`，PR #90）；[`51f50f3`](https://github.com/suxinlan98/OS_proj7-dev/commit/51f50f3818929f15f97612ef92e5bb3e2e05ff82)（Console TX 背压与延迟回复，PR #89）；[`58a87ba`](https://github.com/suxinlan98/OS_proj7-dev/commit/58a87ba9e0c6a2eab6e41b8c493e11be2681d418)（内核锁序与 PLIC 等修正，PR #84）。 |
| 林梓森 | 项目基线、双架构适配与构建/CI；LoongArch 启动、中断及硬件适配；init 服务监督与服务恢复；AsyncCall 及 bcache/文件系统异步路径；Web 控制台、Docker 与宿主机演示工具。 | [`e5fcf65`](https://github.com/suxinlan98/OS_proj7-dev/commit/e5fcf65f8ca5d1de762113ed28eb7dd7c83f6f99)（仓库初始化与基线）；[`d8ba077`](https://github.com/suxinlan98/OS_proj7-dev/commit/d8ba077a8e0f8491d89e68a18e4efb811b3321bf)（LoongArch 副核启动）；[`5d52fa4`](https://github.com/suxinlan98/OS_proj7-dev/commit/5d52fa4920deb27726649de4e0ca7ecc1cd05de5)（`kexit` IPC 清理顺序）；[`1a2e5c5`](https://github.com/suxinlan98/OS_proj7-dev/commit/1a2e5c5abfaa425e63eb77f9544c8317d26126e2)（init 监督与重启退避，PR #29）；[`384be0f`](https://github.com/suxinlan98/OS_proj7-dev/commit/384be0f41255bf732492a754acd6ddb3d19d3c65)（AsyncCall 原语与测试，PR #91）；PR [#92](https://github.com/suxinlan98/OS_proj7-dev/pull/92)（Web 控制台、离线旁白与 Docker 集成）。 |
| 苏莘岚 | 服务 Capability、设备与 IRQ 授权；VFS、文件系统服务恢复与重新挂载；IPC 自调用及服务生命周期相关测试；开发日志、设计方案、优势与创新点分析、AI 辅助开发说明和答辩 PPT 等项目文档。 | [`3cf7290`](https://github.com/suxinlan98/OS_proj7-dev/commit/3cf72905d48419decf7888bde52f9b0eb83be36b)（服务 Capability 与 IRQ 授权）；[`06b2904`](https://github.com/suxinlan98/OS_proj7-dev/commit/06b290446c2d0a093ef47e757f2706ccd8f15b5d)（VFS 客户端重启重挂）；[`f50f994`](https://github.com/suxinlan98/OS_proj7-dev/commit/f50f9948b2a23b8dbb01e927ef7dcabbb6ddbe08)（同步自调用拒绝，PR #80）；[`a7f8872`](https://github.com/suxinlan98/OS_proj7-dev/commit/a7f887237b6157e0e960abe4781fd52fc1565f2c)（ext2/FAT32 自动重挂，PR #81）；[`26e1b91`](https://github.com/suxinlan98/OS_proj7-dev/commit/26e1b913184096287cdf904a036c32ccf1de081e)（开发日志）、[`7100cc8`](https://github.com/suxinlan98/OS_proj7-dev/commit/7100cc85d4240886bf55a0472c1fa39ac389aab5)（设计方案 V0.3）、[`f604000`](https://github.com/suxinlan98/OS_proj7-dev/commit/f60400075e2703cb9d904f1dd9b6b345c2d9aa1e)（答辩 PPT）。 |

### 4.3 协作特点

项目通过共享 ABI 头文件和协议结构保持内核与用户态服务接口一致；各开发者围绕各自推进的模块完成实现和测试验收，涉及跨模块接口、PR 集成和系统回归时协同处理；集中审计、源码复核和双架构测试用于整体质量保障。

## 第五章：比赛收获

1. **系统架构设计：** 项目从单体内核逐步拆分出用户态 VFS、文件系统和设备服务，使团队更具体地理解了内核基础机制、用户态服务职责与跨层接口之间的边界。VFS 与文件系统 ABI、IPC、Capability、Grant 和服务依赖拓扑的设计，都要求在迁移前先明确“谁提供能力、谁持有资源、失败后状态如何失效”。

2. **系统可靠性：** 服务用户态化后，进程退出、资源释放、服务恢复和文件系统一致性成为相互关联的问题。init 监督、IRQ/DMA 退出清理、VFS generation 失效、旧句柄明确失效，以及 WAL、孤儿回收、dirty-bit 自愈和 fsck，使团队认识到可靠性需要覆盖从硬件资源到文件系统的完整失效链路，而不是只处理正常路径。

3. **双架构工程实践：** RISC-V64 与 LoongArch64 在启动、IPI、中断控制器、VirtIO 传输、PCI Bus Master 和 UART 行为上的差异，推动项目形成 HAL、架构目录、`build/<arch>/` 构建隔离和双架构 CI。团队在 PLIC/EXTIOI、DMA quiesce 和设备复位顺序等问题上的实践，说明双架构支持必须落实到启动、中断和 I/O 时序，而不能停留在“能够编译”。

4. **工程审查与测试：** 多轮审计和源码复核使团队认识到，审计意见需要经过源码确认，测试断言、PR 说明和历史运行记录也各有适用范围。项目通过审计修正、勘误、双架构 CI 和定向恢复测试逐步收敛问题，并保留测试结果与提交版本的对应关系，这种审查与验证方式比单纯依赖某一次测试结论更可靠。

5. **AI 辅助开发：** 项目在架构探索、代码实现、测试场景整理、文档和答辩材料准备中使用了 AI，并通过 Prompt 归档、静态检查、代码审查和测试校验产出。团队成员体会到，AI 能提高方案枚举、实现草稿和文档整理的效率，但架构取舍、代码合入、测试验收和对外表述始终由团队开发者负责，AI 是辅助工具而非独立责任主体。
