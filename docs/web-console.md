# HN-xv6 双架构微内核 Web 控制台设计方案

本文档定义面向赛题 Demo 展示与交互式验收的 **HN-xv6 微内核实机 Web 控制台** 总体设计方案，涵盖视觉规范、分层架构与 IPC 可视化契约、8 进程交互式故障实验矩阵、事件驱动的离线中文语音自动放映与自由探索双模设计，以及严格遵循 [仓库架构边界与不变量](../AGENTS.md) 的零内核污染前后端实现架构。

![HN-xv6 Web 控制台定稿概念图](assets/web-console-concept.png)

---

## 一、设计目标与原则

1. **服务赛题 Demo 核心诉求**：围绕 [赛题要求](official/赛题.md) 中 **20% Demo 质量** 与现场/视频执行展示，完整、直观地证明 **HN-xv6** 在 **纯机制微内核拆分**、**7 服务崩溃隔离与自愈**、**三文件系统（xv6fs / ext2 / FAT32）一致性**、**双架构（RISC-V 64 / LoongArch64）对称运行** 与 **2.3×–5.5× 性能领先**（见 [量化性能基准](benchmark.md)）上的真实工程成果。
2. **直观优先，美观简约克制**：采用 **博朗工业精密仪表风（Braun Instrument）**——暖灰阳极氧化铝基底（`#E8E7E2` / `#F6F5F1`）、纯墨黑（`#1A1A18`）、单一博朗国际橙（`#EA580C`）作为选中与故障焦点色、沉静翠绿（`#15803D` / `#22C55E`）专用于健康指示与异步通知，杜绝高饱和杂色堆砌；同时绝不为了极简而隐藏关键架构信息，确保**层级边界**与**IPC 方向/协议/能力语义**一眼可读。
3. **100% 真实 QEMU 实机执行，零内核污染**：严格遵守 [AGENTS.md](../AGENTS.md) 与 [架构说明](architecture/README.md) 红线，**绝不向内核态或 IPC 层添加 Demo 专用系统调用、后门或硬编码业务端点**；所有终端输出、服务 PID 变更、自动重挂、`fsck` 校验与 `vfsbench` 成绩均来自真实 QEMU 实机串口。

---

## 二、总体布局与视觉规范（HN-xv6 定稿）

整体采用 **`50px 顶部仪表栏` + `双模块核心工作区（MOD.A 左 61% · MOD.B 右 39%）` + `54px 底部离线语音放映栏`** 的单屏清晰布局：

1. **顶部仪表栏（50px）**
   - 左侧：橙色硬件指示点 + `HN-xv6 // BENCH 01` 标识。
   - 中部：三段单焦点视图切换（避免四象限信息过载）：
     - **`01 分层拓扑与 IPC 自愈`**（主视图）：分层隔离架构图谱 + 选中节点强杀与恢复面板。
     - **`02 三卷文件系统`**：统一浏览 `/`（`xv6fs`）、`/mnt`（`ext2`）、`/fat`（`FAT32`）目录与文件内容，支持跨盘写入/复制、`fsck` 一致性检查，且每一步图形操作都在右侧终端同步执行真实命令。
     - **`03 双架构性能基准`**：同屏并列展示 RV64 / LA64 对重构前宏内核基线（`c4efc2f`）的实测领先幅度，并支持在当前架构一键触发实机 `vfsbench`，将实时测得成绩直接绘入对比条；同步呈现内核 `.text` 精简度（`-15%`）与 `FS/驱动 0 残留 (8/8 门禁)` 状态。
   - 右侧：物理拨动式 **`RV64` / `LA64`** 架构切换器 + `TCB · FS/驱动 0 残留 (8/8)` 明确无歧义摘要（切架构时同步切换对应硬件细节：RV64 显示 `Sv39 · VirtIO-MMIO · 44.0 KiB (-15.4%) · MMIO 复位静默`，LA64 显示 `4级页表 · VirtIO-PCI Modern · 68.0 KiB (-15.0%) · PCI BM=0 静默`）。
2. **核心左模块 `MOD.A`（交互式分层拓扑 + 选中节点操控台）**
   - **明确层级带（Horizontal Architectural Lanes）**：
     - 左侧竖向护栏明确标注 **`用户态隔离地址空间 · USER SPACE`**，横向划分为 4 个交替浅底色层级带并配中英文双行标尺：**`应用与监管 (Tier 0)` → `统一 VFS (Tier 110)` → `文件系统与终端层 (Tier 120)` → `硬件驱动 (Tier 130)`**。
     - 右侧竖向约束标尺明确标注 **`EIPC_TOPO · 同步调用单向下行 ↓`**，从视觉上直接解释内核级死锁截断不变量。
     - `Tier 130` 与底部深色 `纯机制微内核 TCB` 之间以全宽虚线与居中胶囊清晰标出 **`▲ 用户态独立进程 · 特权边界 (IPC / MMIO / IRQ) · 内核态 TCB ▼`**。
   - **直观 IPC 通信图谱（Explicit IPC Semantics）**：
     - 顶部图例明确区分 4 类连线：
       - **实线深灰下行箭头**：同步 IPC（`ipc_call` / `ipc_call_grant`，严禁逆向）
       - **绿色虚线上行箭头**：异步通知（`CAP_N · ipc_notify`，非阻塞事件上报）
       - **博朗橙高亮箭头**：当前选中节点的活跃依赖与恢复通路
       - **灰色/橙色点线控制弧**：`/boot/init` 能力注入与崩溃原位重启监管
     - 关键通道直接挂载协议与能力胶囊：`ipc_call · vfs_abi (FD/挂载)`、`fs_abi (FS_OP_* · nlookup)`、`Badge: XV6 / EXT2 / FAT32`（分区强隔离）、`CAP_N 异步 ↑`、`dvmmap · pmem · DMA 静默`、`dvmmap · UART0_IRQ`。
   - **底部选中节点实体操控区（Node Control Deck）**：
     - 节点卡片内部保持洁净（仅显示状态点、服务名、实时 PID、核心职责），取消重复内联按钮。
     - 点击图中任意节点后，下方操控区联动显示：
       - 标题栏：`SELECTED: <svc>` + 实测恢复标签（**实机触发前诚实显示「待注入验证」，触发后显示真实 PID 变迁与宿主机实测毫秒耗时**，如 `PID 4 → 17 · 38 ms 透明自愈`）+ **`</> 查看源码`** 按钮（点击呼出轻量化只读源码抽屉，直接定位仓库真实 `src/user/srv/*.c`、`src/abi/*_abi.h` 与对应 HAL 静默实现，打通 Demo 与源码精巧度评审）。
       - 4 项结构化诊断卡：**`能否恢复`** · **`IPC 与隔离边界`** · **`硬件/状态门禁`** · **`如何恢复（实时步骤）`**（恢复时各阶段随真实串口事件逐级点亮）。
       - 右侧实体拨钮：**`强制终止 kill <pid>`** 与 **`连杀测试崩溃熔断`**。
3. **核心右模块 `MOD.B`（暖炭色真实 QEMU 串口终端）**
   - 标头明确标注 **`MOD.B // LIVE QEMU PTY`** 与绿色在线指示（`LA64/RV64 · SMP 3 · 0.16s/0.18s`），强调每条命令与每个字节输出均来自真实 QEMU 伪终端。
   - 与左侧暖灰金属面板色调统一的暖炭黑终端（`#1A1A18`），内置 `xterm.js` 与实时输出高亮（`init: restarted ...`、关键回读校验与基准行）。
   - 底部键帽式快捷触发（`mount 三卷`、`fsck`、`svcrecovertest`、`Ctrl-P` 内核进程快照、`RESET` 重置实机），支持随时直接键入任意 xv6 Shell 命令。

---

## 三、交互式故障实验矩阵（选中 → 强制 Kill → 观察恢复）

拓扑图中全部 8 个核心进程均可直接点选试验，系统将真实发送对应 `kill` 命令并实时解析恢复轨迹与原理解说；同时在 `</> 查看源码` 抽屉中直链对应核心实现文件：

| 选中进程               | 层级             | 强制终止后「能否恢复？」       | 「如何恢复」实时链路与验证要点                                                                                                                                               | 关联源码入口                                               |
|:------------------ |:--------------:|:------------------ |:------------------------------------------------------------------------------------------------------------------------------------------------------------- |:---------------------------------------------------- |
| **`/boot/init`**   | Tier 0 (PID 1) | **内核拒绝终止（防杀保护）**   | 内核 `kkill()` 拒绝杀死 PID 1；发送 `kill 1` 后监管进程存活不变，界面高亮展示防杀边界                                                                                                      | `src/user/srv/init.c` · `src/kernel/core/proc.c`     |
| **`vfsd`**         | Tier 110       | **可重建会话自愈（诚实边界）**  | 内核解绑旧 `exec_bind` 与 `proc_hook` → `init` 派生递增代次 `Badge` 重启 `vfsd` → 三大 FS 后端重置会话并回收孤儿块 → `init` 重建 stdio 并拉起全新 `sh`（旧进程 FD 按设计诚实失效）                           | `src/user/srv/vfsd.c` · `src/abi/vfs_abi.h`          |
| **`xv6fsd`**       | Tier 120       | **根卷 WAL 自动自愈**    | 根卷端点立即返回 `EIPC_DEAD` 并置 `ROOT_DOWN` → `init` 从只读 `initramfs` 重启 → `vfsd` 按需原位重挂 `/` 并重放 WAL 与回收孤儿 inode，子挂载点存活                                                | `src/user/srv/xv6fsd.c` · `src/user/srv/xv6fs_log.c` |
| **`ext2d`**        | Tier 120       | **可自动重挂 + 脏位自愈**   | 唯一 `CAP_R` 关闭隔离故障 → `init` 原位重启 → `vfsd` 自动重挂 `/mnt` 并由脏位触发 `ext2_fsck` 自愈；期间 `FAT32` 与根卷零中断                                                                  | `src/user/srv/ext2d.c` · `src/user/srv/vfs_mount.c`  |
| **`fat32d`**       | Tier 120       | **可自动重挂 + 脏位自愈**   | 唯一 `CAP_R` 关闭隔离故障 → `init` 原位重启 → `vfsd` 自动重挂 `/fat` 并由 `FAT[1]` 脏位触发 `fat32_fsck` 自愈；期间 `ext2` 与根卷零中断                                                        | `src/user/srv/fat32d.c` · `src/user/srv/vfs_mount.c` |
| **`consoled`**     | Tier 120       | **零特权透明自愈**        | 行规程服务原位重启后终端规范输入/回显透明恢复，底层 `uartd` 与文件系统零受影响                                                                                                                  | `src/user/srv/consoled.c` · `src/abi/console_abi.h`  |
| **`virtio_diskd`** | Tier 130       | **硬件 DMA 静默后透明自愈** | 内核调用 `hal_dev_quiesce_dma()`（RV64 复位 VirtIO-MMIO / LA64 清除 PCI Bus Master 并回读确认）→ 安全释放固定 `pmem` DMA 页与回收 `VIRTIO0_IRQ` → `init` 重启并通过 `PING` 门控上线，三卷 I/O 透明恢复 | `src/user/srv/virtio_diskd.c` · `src/abi/blk_abi.h`  |
| **`uartd`**        | Tier 130       | **回收 IRQ 后透明自愈**   | 内核回收 `UART0_IRQ` 与 16550A MMIO 映射 → `init` 原位重启并在 `PING` 握手后恢复串口收发                                                                                            | `src/user/srv/uartd.c` · `src/abi/uart_abi.h`        |
| **连杀熔断实验**         | 任意常驻服务         | **主动触发崩溃循环熔断**     | 在 `SVC_RAPID_WINDOW_TICKS = 50` 窗口内连续注入超过 5 次崩溃，`init` 线性退避并主动关闭监管端点、输出 `crash loop detected`，防止系统死循环自旋                                                       | `src/user/srv/init.c`                                |

---

## 四、事件驱动的离线中文语音放映与自由探索双模设计

### 1. 分段 Cue 离线中文录音架构（杜绝慢机音画不同步）

- **音频资产**：全部使用**离线预录中文讲解音频**，拆分为 7 段独立 Cue（`web/public/audio/cue_01..07_*.mp3`）配合 `script.json` 字幕清单，零外网依赖，支持一键静音纯字幕。
- **事件屏障同步（Barrier Sync）**：不采用脆弱的固定总时长定时器；每段 Cue 并行播放音频与执行对应真实 QEMU 命令，仅当 **「当前 Cue 音频播完」且「真实 QEMU 返回 `$ ` 提示符并通过校验」** 两项条件同时满足时才推进到下一 Cue，保证在高性能台式机或电池模式笔记本上均严格音画同步。
- **底部控制栏**：含播放/暂停、总进度与时间码、6 颗博朗风格 VU 电平指示灯、单行同步解说词字幕以及 **`自动放映` / `自由探索`** 物理拨动开关。

### 2. 七段 Cue 自动放映编排（约 2 分 40 秒）

1. **Cue 01 · 冷启动与纯机制分层架构**：展示 0.16s–0.18s 冷启动，解读用户态/内核态特权边界、4 层 DAG、`EIPC_TOPO` 单向截断与 `FS/驱动 0 残留 (8/8 门禁)`。
2. **Cue 02 · 三卷挂载与跨盘写入**：挂载 `/mnt (ext2)` 与 `/fat (FAT32)` 并执行跨卷写入与复制，同步点亮 `sh → vfsd → ext2d/fat32d → virtio_diskd` IPC 通路。
3. **Cue 03 · 文件系统服务隔离自愈（`ext2d`）**：选中并强杀 `ext2d`，展示无关卷 `/fat` 全程零中断，随后 `ext2d` 重启、`/mnt` 自动重挂与脏位 `fsck` 自愈，回读文件一字不差。
4. **Cue 04 · 块驱动硬件 DMA 静默自愈（`virtio_diskd`）**：选中并强杀 `virtio_diskd`，重点讲解无 IOMMU 环境下的双架构硬件 DMA 停机回读确认与三卷透明恢复。
5. **Cue 05 · 核心边界与 PID 1 防杀（`vfsd` / `init`）**：演示 `kill 1` 被内核拒绝保护监管者，以及 `vfsd` 重建会话与诚实失效旧 FD 的边界语义。
6. **Cue 06 · 实机性能反超基线（`vfsbench`）**：实机运行 `vfsbench` 并将真实耗时对照宏内核基线（`2.3×–5.5×`）。
7. **Cue 07 · 平滑交接至自由探索**：语音提示演示结束，自动切入「自由探索模式」，邀请评委任意点选拓扑节点、查看源码或直接操作实机终端。

### 3. 自由探索随时接管规则

- 放映期间**绝不锁死界面**；任意时刻点击拓扑节点、触发强制终止、切换架构或向终端键入字符，放映引擎与离线语音均立即平滑暂停并交出完整交互控制权，支持随时一键续播或跳转至指定 Cue。

---

## 五、零内核污染的前后端实现架构

计划将控制台落地于仓库 `web/` 目录，并在顶层 `Makefile` 增设 `make web` 一键启动目标，前后端完全解耦且不修改内核机制或现有回归路径：

```text
web/
├── package.json              # Vite + React + TypeScript + xterm.js + ws + node-pty
├── public/audio/             # 7 段离线中文讲解音频（cue_01..07.mp3）与字幕清单
├── server/
│   ├── index.ts              # HTTP 静态托管 + WebSocket 会话桥接 + 只读源码 API
│   ├── qemu-session.ts       # 启动隔离临时 fs.img 副本的真实 QEMU（RV64 / LA64）
│   ├── telemetry-parser.ts   # 解析串口事件（init 重启、procdump PID 表、fsck、vfsbench）
│   ├── fs-bridge.ts          # 序列化执行真实 Shell 命令支撑「三卷文件」视图
│   └── source-reader.ts      # 白名单只读读取 src/ 真实源码片段（严防路径越界）
└── src/
    ├── App.tsx               # 顶部仪表栏 + MOD.A / MOD.B + 底部语音放映栏
    ├── components/
    │   ├── TopologyGraph.tsx # 分层隔离带 + IPC 方向/协议/Badge 动画与点击选中
    │   ├── NodeDeck.tsx      # 8 进程边界诊断 + 强制 Kill / 连杀熔断 / 源码抽屉入口
    │   ├── SourceDrawer.tsx  # 轻量化只读源码抽屉（直链 src/ 对应服务与 ABI 代码）
    │   ├── TerminalPane.tsx  # xterm.js 暖炭色真实串口终端与快捷键帽
    │   ├── VolumeExplorer.tsx# 02 视图：xv6fs / ext2 / FAT32 三卷实机浏览器
    │   ├── BenchmarkView.tsx # 03 视图：双架构基线对比 + 一键实机 vfsbench
    │   └── AudioNarrationBar.tsx # 分段离线音频、VU 电平、字幕与自动/自由切换
    └── scenarios/
        └── theater.ts        # 7 段事件屏障同步放映引擎与中断接管状态机
```

### 关键工程约束核对

1. **构建与镜像隔离**：后端按 [tests/runner/run_qemu_case.py](../tests/runner/run_qemu_case.py) 相同机制，为每个会话复制独立临时 `fs.img` 副本并调用 `make -C src ARCH=<arch> CPUS=3 qemu-prebuilt`，绝不污染 `build/<arch>/fs.img` 或仓库工作区。
2. **服务 PID 与状态诚实获取**：启动就绪及每次故障重启后，结合串口实时事件流（`init: restarted <svc> (pid <N>)`）与内核既有 `procdump`（`Ctrl-P`）输出更新 8 个服务的真实 PID、状态与真实恢复耗时，不向内核增加额外调试系统调用。
3. **只读源码安全边界**：`source-reader.ts` 严格校验规范化路径位于 `src/` 白名单内且拒绝路径穿越与敏感文件。
4. **静态门禁与合规**：落地时保持 `python3 .github/scripts/check_repo.py` 全绿，新增代码遵循仓库 BSD-2-Clause 协议并在 [compliance.md](compliance.md) 中同步登记第三方前端依赖。
