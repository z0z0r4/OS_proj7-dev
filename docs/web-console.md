# HN-xv6 双架构微内核 Web 控制台设计方案

本文档定义面向赛题 Demo 展示与交互式验收的 **HN-xv6 微内核实机 Web 控制台** 完整工程设计方案，涵盖评审维度映射、博朗工业仪表视觉与三视图详细规格、8 进程交互式故障与熔断实验矩阵、事件屏障同步的离线中文语音放映机制，以及基于仓库真实源码约束的零内核污染前后端实现架构。

![HN-xv6 Web 控制台定稿概念图](assets/web-console-concept.png)

---

## 一、设计目标与评审维度映射

依据 [赛题要求](official/赛题.md)（Demo 质量 20%、设计精巧度 20%、功能完成度 20%、运行稳定性 20%、文档质量 20%）与区域赛技术方案（项目执行展示 30% + 演示视频 20%），本控制台不仅作为录制演示视频的视觉载体，更直接将四大核心工程成果转化为**评委可亲手验证的实机证据**：

| 控制台核心能力 | 对应评审维度 | 评委可直观验证的实机证据 |
| :--- | :--- | :--- |
| **`01 分层拓扑与 IPC 自愈` + `</> 查看源码`** | Demo 质量 · 设计精巧度 · 运行稳定性 | 一眼看清 4 层用户态 DAG、用户/内核特权边界、`EIPC_TOPO` 单向截断、同步 IPC 与 `CAP_N` 异步通知；任意点击 8 个进程实机 `kill` 验证自愈/防杀/熔断，并直链真实 `src/` 源码 |
| **`02 三卷文件系统`（实机命令 1:1 映射）** | 功能完成度 · 运行稳定性 | 同时操作 `xv6fs`（`/`）、`ext2`（`/mnt`）、`FAT32`（`/fat`，含 LFN），验证跨卷复制、在线强杀单卷服务时其余卷零中断、自动重挂与离线 `fsck` 一致性检查 |
| **`03 双架构性能与不变量验真`** | 设计精巧度 · 功能完成度 · 运行稳定性 | 同屏对比 RV64 / LA64 对宏内核基线（`c4efc2f`）的 **2.3×–5.5×** 提速与 TCB 精简（`.text -15%`、`FS/驱动 0 残留 8/8`），并支持实机跑 `vfsbench` 及 4 项核心不变量测试（`ipctest` / `svcrecovertest` / `fscktest` / `dvmmaptest+pmemtest`） |
| **`MOD.B // LIVE QEMU PTY` + 离线语音剧场** | Demo 质量 · 现场答辩效率 | 100% 真实 QEMU 伪终端输出杜绝“假动画”质疑；7 段事件屏障同步的离线中文讲解支持 2 分 40 秒连贯放映，且任意时刻可无缝切换自由探索 |

---

## 二、总体视觉与三视图完整规格

### 1. 视觉与空间约束（Braun Instrument 定稿）
- **美学与直观平衡**：采用博朗工业精密仪表风——暖灰阳极氧化铝机身（`#E8E7E2` / `#F6F5F1`）、纯墨黑（`#1A1A18`）、博朗国际橙（`#EA580C`，专用于当前选中链路与故障焦点）、沉静翠绿（`#15803D` / `#22C55E`，专用于健康指示与 `CAP_N` 异步通知）。克制用色但**绝不为了极简隐藏层级与 IPC 语义**。
- **三段式单屏骨架**：`50px 顶部仪表栏` + `核心双模块工作区（MOD.A 左 61% · MOD.B 右 39% 始终常驻）` + `54px 底部离线语音放映栏`。
- **硬件感知双架构切换（`RV64` ↔ `LA64`）**：拨动右上角架构开关即切换真实 QEMU 进程（`qemu-system-riscv64` / `qemu-system-loongarch64`，均 `-smp 3`），同步联动更新界面全部平台实证信息：
  - **`RV64`**：`Sv39` · `VirtIO-MMIO v2` · `PLIC` · `128M` · TCB `.text 44.0 KiB (-15.4%)` · `MMIO Status=0 复位回读静默` · 冷启动 `0.18 s`；
  - **`LA64`**：`4 级页表` · `VirtIO-PCI Modern` · `EXTIOI` · `1G` · TCB `.text 68.0 KiB (-15.0%)` · `PCI Bus Master=0 回读静默` · 冷启动 `0.16 s`。

### 2. 视图 `01`：分层拓扑与 IPC 自愈（主视图）
- **明确层级带（Horizontal Architectural Lanes）**：
  - 左侧竖向护栏圈定 **`用户态隔离地址空间 · USER SPACE`**，横向划分为 4 条交替浅底色层级带并配中英文标尺：**`应用与监管 (Tier 0)` → `统一 VFS (Tier 110)` → `文件系统与终端层 (Tier 120)` → `硬件驱动 (Tier 130)`**。
  - 右侧竖向约束标尺标明 **`EIPC_TOPO · 同步调用单向下行 ↓`**，悬停/点击时展示一次性写入锁定与截断判据（`caller->topo_tier >= ep->receiver->topo_tier → EIPC_TOPO`）并可一键跳转至 `src/kernel/ipc/ipc.c`。
  - `Tier 130` 与底部黑块之间以全宽虚线与居中胶囊清晰划出 **`▲ 用户态独立进程 · 特权边界 (IPC / MMIO / IRQ) · 内核态 TCB ▼`**。
- **直观 IPC 图谱与真实因果脉冲**：
  - 顶栏图例固定区分 4 类通路：**同步 IPC 下行实线箭头**、`CAP_N` 异步通知上行绿虚线箭头、当前选中链路博朗橙高亮、`/boot/init` 监管重启点线弧；关键通道直接挂载协议与隔离徽章（`ipc_call · vfs_abi`、`fs_abi (FS_OP_* · nlookup)`、`Badge: XV6 / EXT2 / FAT32`、`CAP_N 异步 ↑`、`dvmmap · pmem · DMA 静默`、`dvmmap · UART0_IRQ`）。
  - **零伪造因果动画**：不做无意义的持续跑马灯；仅当真实 QEMU 发生对应操作时沿真实路径触发一次 400 ms 克制脉冲（如读写 `/mnt` 点亮 `sh → vfsd → ext2d → virtio_diskd`；终端键入点亮 `uartd → consoled → vfsd` 绿色上行 `CAP_N`；强杀服务时入边短暂闪烁 `EIPC_DEAD` → 硬件边闪烁 `DMA 静默 ✓` → `init` 控制弧脉冲 → 节点 PID 刷新恢复绿灯）。
- **底部选中节点实体操控区（Node Control Deck）**：
  - 节点卡片内不塞冗余按钮；点击任意节点后，下方操控区展示：
    - 标题行：`SELECTED: <svc>` + **诚实状态胶囊**（未触发实机崩溃前显示「待注入验证 · PID <N>」，实测触发后显示真实 PID 跳变与宿主机实测耗时，如 `PID 4 → 17 · 38 ms 透明自愈`）+ **`</> 查看源码`** 按钮（展开轻量化右侧只读源码抽屉，高亮对应关键函数，关闭时零占位）。
    - 4 项结构化诊断卡：**`能否恢复`** · **`IPC 与隔离边界`** · **`硬件/状态门禁`** · **`如何恢复（实时步骤）`**（恢复时各阶段随真实串口事件逐级点亮）。
    - 右侧实体拨钮：**`强制终止 kill <pid>`** 与 **`连杀测试崩溃熔断`**。

### 3. 视图 `02`：三卷文件系统（与 `MOD.B` 1:1 命令联动）
- **顶部三卷状态卡**：并列展示 **`/`（`xv6fs · dev 1 · WAL`）**、**`/mnt`（`ext2 · dev 2 · s_state`）**、**`/fat`（`FAT32 · dev 3 · LFN`）**，每张卡实时显示挂载状态、所属服务进程与 PID（`xv6fsd` / `ext2d` / `fat32d`），并提供：
  - `挂载 (mount)` / `卸载 (umount)` 物理开关（根卷 `/` 只读标示不可卸载）；
  - **`强制终止该卷服务`** 快捷故障按钮——让评委在浏览文件过程中直接击杀 `ext2d`，立刻切到 `/fat` 验证零中断读写，再切回 `/mnt` 刷新并打开原文件亲眼验证自动重挂与数据完好。
- **中部文件操作区**：简洁文件表（名称 / 类型 / inode / 大小），支持新建目录、创建与编辑文本、双击预览内容、**跨卷复制**（如 `/mnt/demo.txt → /fat/copy.txt`，同步触发 `ext2d` 读 + `fat32d` 写）与删除。
- **离线 `fsck` 双重保护验证**：提供 **`离线自检 (fsck)`** 按钮；卷处于卸载状态时直接执行 `fsck ext2` / `fsck fat32` 并显示 `clean (N repaired)` 徽章；若卷仍在挂载中，诚实展示「已挂载卷受 `vfsd` 与后端双重保护拒绝离线 `fsck`」，并提供一键 `umount → fsck → mount` 闭环演示。

### 4. 视图 `03`：双架构性能基准与不变量验真
- **顶部静态体量摘要**：对照宏内核基线（`c4efc2f`）展示纯内核源码 `-23.6%`（`10,884 → 8,311 LOC`）、RV64 `.text -15.4%`（`44.0 KiB`）、LA64 `.text -15.0%`（`68.0 KiB`）与 `FS/驱动 0 残留 (8/8 门禁)`。
- **中部双架构量化对比与实机测速**：展示 `xv6fs`、`ext2`、`FAT32` 与 `usertests -q` 的双架构加速比（`2.3×–5.5×`，见 [benchmark.md](benchmark.md)），并配备 **`当前实机运行 vfsbench`** 按钮——在 `MOD.B` 真实执行 `vfsbench` 并将本次实测 ticks 与壁钟耗时以博朗橙叠加标记在对比条上。
- **底部微内核核心不变量一键验真（4 项真实测试芯片）**：点击后在 `MOD.B` 实机执行并实时解析 `PASS/FAIL`：
  1. **`ipctest`**（14 项能力授权、单接收者代次与 `EIPC_TOPO` 死锁截断验证）
  2. **`svcrecovertest`**（全 7 服务 15 次崩溃重启与挂载/缓存洁净态幂等回归）
  3. **`fscktest`**（`ext2` / `FAT32` 脏位挂载自愈、已挂载拒绝与孤儿回收验证）
  4. **`dvmmaptest + pmemtest`**（普通用户进程非法 MMIO / 固定 DMA 页权限拒绝验证）

### 5. 常驻右模块 `MOD.B // LIVE QEMU PTY`
- 暖炭黑（`#1A1A18`）`xterm.js` 真实伪终端，标头显示绿色在线点、`RV64/LA64 · SMP 3` 与真实冷启动耗时；高亮关键输出行（`init: restarted ...`、`crash loop detected`、回读校验与测试结果）。
- 底部 4 枚键帽式快捷触发（`mount 三卷`、`fsck`、`svcrecovertest`、`Ctrl-P`）与 `RESET`（`0.16s–0.18s` 冷重启干净副本）。

---

## 三、8 进程交互式故障与熔断实验矩阵

拓扑图中全部 8 个核心进程均可直接点选试验，系统真实下发对应命令并实时解析恢复轨迹；同时在 `</> 查看源码` 抽屉中直链核心源码：

| 选中进程 | 层级 | 强制终止后「能否恢复？」 | 「如何恢复」实时链路与验证要点 | 关联源码入口 |
| :--- | :---: | :--- | :--- | :--- |
| **`/boot/init`** | Tier 0 (PID 1) | **内核拒绝终止（防杀保护）** | 内核 `kkill()` 显式拒绝杀死 PID 1；执行 `kill 1` 后监管进程纹丝不动，界面高亮内核保护边界 | `src/user/srv/init.c` · `src/kernel/core/proc.c` |
| **`vfsd`** | Tier 110 | **可重建会话自愈（诚实边界）** | 内核解绑旧 `exec_bind` 与 `proc_hook` → 旧 `sh` 因 FD 0 失效自然退出 → `init` 派生递增 `Badge` 重启 `vfsd` → 三大 FS 后端识别新代次回收孤儿块 → `init` 重建 stdio 并打印 `init: starting sh` 拉起新 Shell（非根卷恢复为干净挂载表） | `src/user/srv/vfsd.c` · `src/abi/vfs_abi.h` |
| **`xv6fsd`** | Tier 120 | **根卷 WAL 自动自愈** | 根卷端点立即返回 `EIPC_DEAD` 并置 `ROOT_DOWN` → `init` 从只读 `initramfs` 重启 → `vfsd` 按需原位重挂 `/` 并重放 WAL 与回收孤儿 inode，子挂载点存活 | `src/user/srv/xv6fsd.c` · `src/user/srv/xv6fs_log.c` |
| **`ext2d`** | Tier 120 | **可自动重挂 + 脏位自愈** | 唯一 `CAP_R` 关闭隔离故障 → `init` 原位重启 → `vfsd` 自动重挂 `/mnt` 并由 `s_state` 脏位触发 `ext2_fsck` 自愈；期间 `FAT32` 与根卷零中断 | `src/user/srv/ext2d.c` · `src/user/srv/vfs_mount.c` |
| **`fat32d`** | Tier 120 | **可自动重挂 + 脏位自愈** | 唯一 `CAP_R` 关闭隔离故障 → `init` 原位重启 → `vfsd` 自动重挂 `/fat` 并由 `FAT[1]` 脏位触发 `fat32_fsck` 自愈；期间 `ext2` 与根卷零中断 | `src/user/srv/fat32d.c` · `src/user/srv/vfs_mount.c` |
| **`consoled`** | Tier 120 | **零特权透明自愈** | 行规程服务原位重启后终端规范输入/回显透明恢复，串口驱动 `uartd` 与文件系统零受影响 | `src/user/srv/consoled.c` · `src/abi/console_abi.h` |
| **`virtio_diskd`** | Tier 130 | **硬件 DMA 静默后透明自愈** | 内核调用 `hal_dev_quiesce_dma()`（RV64 复位 VirtIO-MMIO / LA64 清除 PCI Bus Master 并回读确认）→ 安全释放固定 `pmem` 页与回收 `VIRTIO0_IRQ` → `init` 重启经 `PING` 门控上线，三卷透明恢复 | `src/user/srv/virtio_diskd.c` · `src/abi/blk_abi.h` |
| **`uartd`** | Tier 130 | **回收 IRQ 后透明自愈** | 内核回收 `UART0_IRQ` 与 16550A MMIO 映射 → `init` 原位重启经 `PING` 门控恢复串口收发 | `src/user/srv/uartd.c` · `src/abi/uart_abi.h` |
| **连杀熔断实验** | 推荐 `ext2d`/`fat32d` | **触发崩溃循环熔断保护** | 在 `SVC_RAPID_WINDOW_TICKS = 50`（5 s）窗口内连续崩溃超过 `5` 次，`init` 线性退避后主动关闭监管端点并输出 `crash loop detected, endpoint closed`，节点进入「已熔断」态而**内核、Shell 与其余卷全程正常** | `src/user/srv/init.c` |

> **熔断实验安全引导**：若用户选中 `consoled` / `uartd` / `vfsd` 点击「连杀测试崩溃熔断」，UI 明确提示关闭终端链路端点后当前会话需点击 `RESET` 恢复，并引导优先在 `ext2d` / `fat32d` 上直观体验「单服务熔断隔离、整机与其余卷照常运行」。

---

## 四、事件屏障同步的离线中文语音放映与自由探索双模设计

### 1. 分段 Cue 离线中文录音架构
- **离线音频资产**：使用预录/预合成的 7 段离线中文讲解音频（`web/public/audio/cue_01..07.mp3`，总计约 400–600 KiB）及 `narration.json` 字幕脚本，零外网与在线 API 依赖；若本地尚未放入音频文件或开启静音，自动平滑降级为纯字幕节奏模式且不报错。
- **双条件事件屏障同步（Barrier Sync）**：不采用脆弱的固定总时长定时器；每段 Cue 并行播放离线语音与下发对应实机命令，仅当 **「当前 Cue 音频播放完毕」且「QEMU 真实输出满足预期断言并返回 `$ ` 提示符」** 时才进入下一 Cue，彻底杜绝不同性能宿主机上“声音抢跑或命令未完”的脱节问题。

### 2. 七段 Cue 自动放映脚本编排（约 2 分 40 秒）
1. **Cue 01 · 冷启动与纯机制分层架构**：展示 0.16s–0.18s 冷启动，语音解读用户/内核特权边界、4 层 DAG、`EIPC_TOPO` 单向截断与 `FS/驱动 0 残留 (8/8 门禁)`。
2. **Cue 02 · 三卷挂载与跨盘写入**：挂载 `/mnt (ext2)` 与 `/fat (FAT32)` 并执行跨卷写入与复制，同步点亮 `sh → vfsd → ext2d/fat32d → virtio_diskd` 真实同步 IPC 脉冲。
3. **Cue 03 · 文件系统服务隔离自愈（`ext2d`）**：选中并强杀 `ext2d`，先读 `/fat` 证明无关卷零中断，再读 `/mnt` 证明自动重挂与脏位 `fsck` 自愈后数据一字不差。
4. **Cue 04 · 块驱动硬件 DMA 静默自愈（`virtio_diskd`）**：选中并强杀 `virtio_diskd`，重点展示无 IOMMU 环境下的双架构硬件 DMA 停机回读确认与三卷透明恢复。
5. **Cue 05 · 核心边界与 PID 1 防杀（`vfsd` / `init`）**：演示 `kill 1` 被内核保护拒绝，以及 `vfsd` 重建会话、回收孤儿块并自动拉起新 Shell 的诚实边界。
6. **Cue 06 · 实机性能反超基线（`vfsbench`）**：自动切至 `03` 视图并实机跑 `vfsbench`，将实时成绩叠加到与宏内核基线（`2.3×–5.5×`）的对照条中。
7. **Cue 07 · 平滑交接至自由探索**：语音结束放映并自动拨至「自由探索」，邀请评委任意点选节点强杀、体验连杀熔断、查阅源码或直接敲击终端。

### 3. 自由探索零锁屏接管规则
- 自动放映期间**绝不锁死界面**；任意时刻点击拓扑节点、切视图、切架构或在 `MOD.B` 键入字符，放映引擎立即平滑暂停音频与脚本并交出完整控制权，支持随时点击任意 Cue 重放或续播。

---

## 五、零内核污染实现架构与实机底层防坑设计

### 1. 目录规划与启动入口
控制台落地于独立目录 `web/`，并在顶层 `Makefile` 新增 `make web`（自动检测 `build/{riscv,loongarch}/` 预编译镜像与 Node.js `>= 20` 后启动服务，**不修改 `Dockerfile` 中 CI 共用的 `toolchain` 阶段**，保持 GitHub Actions 构建零额外耗时）：

```text
web/
├── package.json                # Vite + React + TypeScript + xterm.js + ws + node-pty
├── public/audio/               # 7 段离线中文讲解音频（cue_01..07.mp3）与 narration.json
├── server/
│   ├── index.ts                # HTTP 静态托管 + WebSocket PTY 桥接 + 只读源码/基准 API
│   ├── qemu-session.ts         # 隔离临时 fs.img 会话、单飞命令队列、UART 流控与进程组回收
│   ├── telemetry-parser.ts     # 零轮询串口事件解析器（init 重启、熔断、procdump、vfsbench、fsck）
│   ├── fs-bridge.ts            # 严格遵循 xv6 sh 词法的三卷文件读写/挂载/fsck 桥接层
│   └── source-reader.ts        # 白名单只读读取 src/ 真实源码片段（严防路径越界）
└── src/
    ├── App.tsx                 # 顶部仪表栏 + MOD.A / MOD.B + 底部离线语音放映栏
    ├── components/
    │   ├── TopologyGraph.tsx   # 分层带 + 特权边界 + 协议/Badge 标签 + 因果 IPC 脉冲
    │   ├── NodeDeck.tsx        # 8 进程诚实诊断卡 + 强制 Kill / 连杀熔断 / 源码抽屉入口
    │   ├── SourceDrawer.tsx    # 轻量化只读源码抽屉（直链 src/ 服务、ABI 与 HAL 源码）
    │   ├── TerminalPane.tsx    # xterm.js 暖炭色真实串口终端与快捷键帽
    │   ├── VolumeExplorer.tsx  # 02 视图：三卷状态卡（含在线强杀）+ 实机文件浏览器 + fsck
    │   ├── BenchmarkView.tsx   # 03 视图：双架构基准对比 + 实机 vfsbench + 4 项不变量验真
    │   └── AudioNarrationBar.tsx # 分段离线音频、VU 电平、单行字幕与自动/自由拨动开关
    └── scenarios/
        └── theater.ts          # 7 段事件屏障同步引擎与随时打断接管状态机
```

### 2. 直接源自 `ours/src/` 的 5 项底层防坑约束
1. **零轮询、零刷屏的真实 PID 追踪**：`Ctrl-P` 会直接触发内核 `procdump()` 打印到唯一串口，若定时轮询会严重污染 `MOD.B` 终端。因此仅在冷启动首个 `$ ` 就绪时捕获一次初始 8 进程 PID 表，此后**100% 事件驱动**解析 `init.c` 的确定性输出（`init: restarted <svc> (pid <N>)`、`init: <svc> crash loop detected, endpoint closed`、`init: starting sh`）实时更新 PID、重启计数与宿主机恢复毫秒耗时；`MOD.B` 底部仍保留 `Ctrl-P` 键帽供评委随时手动核对内核进程快照。
2. **UART 128 B FIFO 与 `sh` `MAXPATH=128` 分块流控**：实测 `uartd` / `sh.c` 输入缓冲与行长为 `128 B`（`MAXPATH`）。`qemu-session.ts` 统一使用单飞命令队列，程序化下发指令按 `≤ 32 B / 10 ms` 分块流控并等待 `$ ` 提示符回执，严防并发下发或长命令溢出丢字节；`kill vfsd` 后明确等待 `init: restarted vfsd` → `init: starting sh` → 新 `$ ` 完整闭环再释放队列。
3. **严格适配 xv6 `sh.c` 真实词法与安全写文件**：`src/user/bin/sh.c` 仅支持 `symbols = "<|>&;()"` 与 `MAXARGS = 10`，**不支持 `&&`、`>>` 及引号去壳**（`echo "abc"` 会将双引号一并写入文件）。因此：
   - 命令拼接严格使用 `;` 或逐条顺序执行，绝不使用 `&&` 或外壳引号；
   - `fs-bridge.ts` 对文件名与路径白名单校验（`^[A-Za-z0-9._/-]+$`）杜绝命令注入；
   - 文件内容写入采用 `cat > <path>` + 分块写入正文 + 发送 `Ctrl-D (\x04)` EOF（复用 `src/user/srv/consoled.c` 原生规范行规程），突破单行 128 B 与空格限制，且不新增任何客机工具。
4. **隔离临时磁盘副本与进程组清理**：每个 Web 会话按 [tests/runner/run_qemu_case.py](../tests/runner/run_qemu_case.py) 相同机制使用 `cp --reflink=auto` 生成独立临时 `fs.img` 副本，调用 `make -C src ARCH=<arch> CPUS=3 qemu-prebuilt` 启动；切换架构、点击 `RESET` 或关闭浏览器/服务端时按进程组（PGID）彻底终止 QEMU 并回收临时镜像，绝不污染 `build/<arch>/fs.img` 或残留孤儿进程。
5. **只读源码安全边界与仓库门禁**：`source-reader.ts` 仅允许读取规范化路径位于 `src/` 内的只读源码文件；落地时保持 `python3 .github/scripts/check_repo.py` 与 `make verify-all` 全绿，新增源码遵循 BSD-2-Clause 并在 [compliance.md](compliance.md) 登记前端依赖。

---

## 六、分阶段实施与验收计划

1. **阶段 1 · 实机桥接与单测**：落地 `web/server/`（QEMU PTY 会话、隔离磁盘副本、UART 流控命令队列、零轮询事件解析器、`fs-bridge` 与白名单 `source-reader`），编写服务端单元测试并在 RV64 / LA64 实机跑通 `kill ext2d`、`kill virtio_diskd`、`kill vfsd`、`kill 1` 与熔断闭环。
2. **阶段 2 · 博朗仪表界面与 `01` 拓扑核心**：按定稿概念图落地顶部仪表栏、`MOD.A` 分层拓扑图谱（含因果 IPC 脉冲）、底部 `NodeDeck`、`SourceDrawer` 与 `MOD.B` 暖炭色 `xterm.js` 终端。
3. **阶段 3 · `02` 三卷与 `03` 性能验真**：落地三卷实机文件浏览器（含卷卡在线强杀与 `fsck` 保护演示）及双架构基线对比 + 实机 `vfsbench` + 4 项不变量一键验真。
4. **阶段 4 · 离线中文语音剧场与整体验收**：接入 7 段事件屏障同步放映引擎与离线中文音频清单、补充 `make web` 入口与 `docs/compliance.md` 登记，完成双架构端到端浏览器实机验证与 `check_repo.py` 全绿收口。
