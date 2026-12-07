# xv6 双架构微内核架构演进指南

本文档记录面向 **RISC-V 64** 与 **LoongArch64** 双架构、支持 **xv6fs（含 WAL） / ext2 / FAT32** 的 xv6 微内核总体架构、已落地的核心机制，以及后续向完整用户态驱动与文件系统演进的大致方向。具体数据结构、操作码与实现细节以源码为准，本文档仅约束架构边界与演进方向。

---

## 一、核心设计原则

1. **纯机制微内核**：内核只保留调度、虚存与保护、陷阱与中断路由、纯 IPC 传输与能力授权、基础设备资源映射与引导机制；文件系统与常规外设驱动的策略和状态逐步迁出至用户态。内核 IPC 层严禁耦合任何文件系统、块设备或终端业务语义，也不硬编码业务端点。
2. **原语正交、语义纯粹**：不同职责拆分为独立系统调用与独立消息结构，不复用字段或魔数哨兵表达多种含义，避免把本可解耦的机制绑死在一起。
3. **用户态直连服务，拒绝扭曲的内核代理层**：POSIX FD、管道、终端与文件系统调用由用户态 `ulib` 通过 IPC 直接与用户态服务通信，不再为了兼容旧 `ofile` 先陷入内核再由代理层转发。
4. **单默认启动路径与渐进演进**：始终保持一条默认构建/启动路径，按模块逐步迁出并在双架构持续回归验证；过渡期临时桥接代码物理隔离，方便后续整块废弃替换，不提前引入当前阶段不需要的复杂度。

---

## 二、总体分层与当前拓扑

当前系统已完成 **内存引导（`initramfs`）、双架构 COW、能力化纯 IPC 与随调用内存授权（Grant）、中断路由与独占授权、用户态 MMIO 映射、串口/终端分层迁出，以及无内核 FD/Pipe 的中心化 `vfsd` 架构**；块驱动与磁盘文件系统仍处于内核过渡态，经由物理隔离的 `kfs_tmp.c` 临时承接，待后续阶段整块迁出。

```mermaid
flowchart TB
    subgraph Apps["用户态应用层 (ulib 将 open/read/write/close/dup/fstat/pipe 直连 vfsd)"]
        INIT["/boot/init (PID 1)\n创建端点 / 最小权限能力分发 / 拉起核心服务与 sh"]
        USER["sh / usertests / fdtest / constest / ipctest 等"]
    end

    subgraph Services["用户态常驻服务层 (PFLAG_SERVICE 预留槽位，严格 DAG 无环)"]
        VFSD["vfsd\n中心化每进程 FD 表 / 打开文件共享偏移与引用计数\n用户态内存管道 / 异步等待队列"]
        CONS["consoled (零硬件特权)\n终端行规程 (回显 / 退格 / ^U / ^D / ^P)"]
        UART["uartd (独占 UART0 硬件)\n16550A MMIO (dvmmap) + UART0_IRQ"]
        FUTURE["后续迁出目标：\n独立 FS 服务 (xv6fs / ext2 / FAT32，各链接公共 bcache 库)\n→ 无缓存块设备驱动 (virtio)"]
    end

    subgraph Kernel["xv6 微内核 (TCB — RISC-V Sv39 / LoongArch64 4级页表)"]
        K_PROC["进程调度 / COW 物理页引用计数 / 服务槽位预留 / 通用 proc_hook"]
        K_IPC["纯 IPC 引擎 (Endpoint + Capability + Call-Scoped Grant)"]
        K_DEV["独立 IRQ 路由与独占授权 (irq.c) + 高位 MMIO 映射 (dvmmap / devinfo)"]
        K_BOOT["只读 initramfs (/boot) + 极简轮询 early_uart (早期打印与 panic)"]
        K_TMP["[过渡态 · 待废弃] kfs_tmp.c + 内核磁盘 FS / VirtIO"]
    end

    USER -->|"用户态 IPC (CAP_VFSD)"| VFSD
    K_PROC -->|"同步生命周期 Hook (FORK / EXIT)"| VFSD
    VFSD -->|"同步 ipc_call"| CONS
    CONS -.->|"异步 ipc_notify"| VFSD
    CONS -->|"同步 ipc_call"| UART
    UART -.->|"异步 ipc_notify"| CONS
    UART -->|"dvmmap / irq_bind / irq_ack"| K_DEV
    VFSD -.->|"过渡期磁盘 inode 桥接 (后续废弃)"| K_TMP
    VFSD -.->|"演进方向：替换内核桥接"| FUTURE
```

- **严格单向依赖（DAG）**：上层服务通过同步 `ipc_call` / `ipc_call_grant` 调用下层，下层仅通过非阻塞 `ipc_notify` 向上层投递异步就绪事件，避免服务间循环调用死锁。
- **能力最小化**：`/boot/init` 创建端点并按最小权限派生能力后即关闭多余主能力；普通用户进程仅继承连接 `vfsd` 所需的发送能力（`CAP_VFSD`），无法直接访问底层驱动或硬件中断。

---

## 三、已落地核心机制与关键取舍

### 1. 只读内存引导（`initramfs`）
- 采用标准 SVR4 `cpio (newc)` 只读归档嵌入内核 `.rodata`，常驻挂载于 `/boot`（当前打包 `init`、`uartd`、`consoled`、`vfsd`），不依赖磁盘即可拉起核心服务，解决微内核“先有磁盘还是先有驱动/文件系统”的自举循环。
- 内核 `exec` 通过抽象镜像源统一装载内存归档与磁盘 ELF，避免引入内核可写 `ramfs` 或 `pivot_root` 复杂度，同时保证服务崩溃重启始终可从只读内存重新加载。

### 2. 纯内核 IPC、能力授权与数据面传输
- **Endpoint + Capability 模型**：进程通过私有能力表持有端点权限（`CAP_R` / `CAP_W` / `CAP_GRANT`）及不可伪造的 `badge`，仅支持单调降权派生（`ipc_cap_mint`）；内核不维护静态业务服务端点表。
- **消息分离与无限制延迟应答**：请求与应答拆分为独立结构（无字段语义重载）；单线程服务借助基于调用方索引的 `rcvid` 支持任意并发调用方的乱序/延迟应答，移除了服务端固定回复槽表与 `PFLAG_SERVICE` 耦合。
- **数据面策略（明确不采用 `ipc_forward`）**：
  - 小标量/固定短结果直接走应答内联词返回；
  - 变长或多缓冲区读写采用**随调用多槽内存授权（`ipc_call_grant` + `ipc_grant_copy`）**，仅在直接调用对之间有效且不向服务端暴露调用方原始虚地址，由内核结合 `vmfault_proc` / COW 跨页表单次直接搬运，并通过页表钉住防护并发 `kill` 悬空；
  - 明确放弃跨服务尾调用转发 `ipc_forward`，保证上层服务始终掌握真实返回字节数、文件偏移更新与资源释放边界。

### 3. 无内核 FD 架构与进程生命周期协同
- **路线取舍**：对比“内核通用对象/每 FD 映射为独立句柄”与“中心化 `vfsd` + 进程生命周期 Hook”两条路线，选择后者（类 MINIX 3 思路）。该路线保持内核 IPC 纯粹，彻底移除了内核 `p->ofile[]`、`file.c`、`pipe.c`、`cons_proxy.c` 以及 7 个 FD/管道系统调用，由用户态 `ulib` 直连 `vfsd`。
- **身份认证与状态同步**：内核在 IPC 请求中自动盖戳不可伪造的 `sender_pid`；通过通用、多订阅者的同步生命周期 Hook（`proc_hook_register` / `proc_hook_unregister`，投递 `PROC_HOOK_FORK` 与 `PROC_HOOK_EXIT`），保证 `fork` 句柄继承与正常/异常退出时的 FD 与管道回收无竞态，且退出通知不可被 `kill` 静默跳过。

### 4. 设备驱动、中断与服务授权的层次解耦
- **三层中断解耦**：纯软件 IPC（`ipc.c`）→ 中断路由与独占授权（`irq.c`）→ 双架构中断控制器 HAL（RISC-V PLIC / LoongArch64 LS7A APIC + EXTIOI）。中断管理拆分为正交原语（路由 `bind/unbind`、控制器开关 `enable/disable`、完成应答 `ack`）。
- **正交服务创建与授权**：将服务进程创建（`fork_svc`，从预留服务槽位 `PFLAG_SERVICE` 分配）与可委派中断授权（`irq_grant`，全局独占 owner 表并在进程退出时自动回收）解耦，不将特定设备或单一能力写死在进程创建接口中。
- **用户态 MMIO 映射**：`devinfo` 提供架构无关的物理资源描述，`dvmmap` / `dvmunmap` 将经 HAL 白名单校验的设备 MMIO 映射至 `TRAPFRAME` 下方独立高位虚拟窗口（含保护页，LoongArch64 强制强序非缓存属性并保留页内偏移），与进程普通堆彻底隔离、退出时按 `do_free=0` 卸载，绝不混入 `kfree` 或 COW。
- **串口与终端分层 + `early_uart` 兜底**：
  - `uartd` 独占 16550A MMIO 与 `UART0_IRQ`，仅提供原始字节流收发；
  - `consoled` 无任何硬件特权，仅负责规范行规程与 `Ctrl-P` 进程转储；
  - 内核仅保留无锁、仅发送的轮询 `early_uart` 用于开机早期打印与 `panic` 兜底，绝不触碰接收与中断配置寄存器。

### 5. 双架构底层基线与共性约束
- **共享 ABI 平台无关**：跨边界共享头文件不含架构条件编译或硬件地址/中断常量，由 `.github/scripts/check_repo.py` 持续静态检查。
- **双架构一致机制**：物理页引用计数与 COW 适配 RISC-V 与 LoongArch64 两套页表和缺页路径；LoongArch64 已完成副核在线核数探测与 IPI 引导、逻辑时钟对齐（10 Hz）、MMIO 非缓存映射以及 LS7A APIC 边沿/电平中断防丢失修复。
- **洁净基线锚点**：原始仓库基线的 57 项缺陷已全部前置修复，具体记录与双架构工程红线见 [基线缺陷清单](../baseline/bugs.md) 与 [工程陷阱手册](../baseline/traps.md)。

---

## 四、后续演进方向

以下仅明确后续各阶段的边界与目标，具体协议格式与内部实现在各阶段按实际复杂度决策，不提前锁死实现细节：

1. **块设备驱动迁出用户态（`virtio_disk`）**
   - 保持为**无块缓存的纯设备 I/O 服务**（按逻辑卷/块号提供块读写与分区边界隔离），不单独拆分全局 `bcache` 服务；
   - 内核补齐面向外设的**固定物理内存分配与总线物理地址获取原语**（物理页钉住与 VA/PA 映射，语义上区别于硬件 DMA 动作本身），并将 `VIRTIO0_IRQ` 纳入可委派中断授权范围；
   - 建立驱动异常退出时的**确定性硬件 DMA 停机/截断机制**（如 RISC-V 复位 VirtIO 设备状态、LoongArch64 通过 PCI ECAM 关闭 Bus Master），确认硬件停机后再回收物理页，避免无 IOMMU 环境下野 DMA 写坏内存；
   - 后续如块层吞吐成为瓶颈，可在驱动与文件服务之间按需引入预映射共享内存缓冲池。
2. **磁盘文件系统按类型拆分为三个独立用户态进程（`xv6fs` / `ext2` / `FAT32`）**
   - 整块废弃过渡期 `kfs_tmp.c`（`sys_kfs_cmd`）以及内核残余的块缓存、日志、VFS、三套文件系统、路径/挂载类系统调用及内核 `exec` 磁盘装载逻辑；
   - `vfsd` 收敛为纯 VFS 协调层（FD 表、管道、挂载表与路径分发），三套文件系统拆为三个独立用户态服务进程（各自链接同一份用户态 `bcache` 公共库，运行时地址空间与缓存实例互不干扰），`xv6fs` 保持原有 WAL 写前日志与崩溃恢复语义；
   - 迁出完成后启用 `check_repo.py` 的内核 ELF 符号洁净校验，确保内核零文件系统与常规驱动残留。
3. **服务监管、权限收敛与故障恢复**
   - 在核心驱动与文件系统迁出后，完善 `init`（或独立监管服务）对常驻服务的异常监测、崩溃重启与健康存活判断；
   - 为服务重启引入**新端点重绑定/能力传递机制**，使上游或对等服务在依赖服务重生后能够平滑切换连接；同时补充面向服务重启的物理内存保底，并逐步收紧 `dvmmap` 等驱动接口的权限门控；
   - 坚持诚实故障恢复边界：对无日志或写完成前崩溃的非幂等写操作绝不静默重放，通过代次/状态失效明确报错，确保故障隔离不演变为数据静默损坏。
4. **全量兼容验证与展示**
   - 持续以双架构 `make verify-all` 与 WAL `test-xv6.py crash` 作为回归底线，并在监管自愈阶段补齐双架构故障隔离与崩溃恢复测试；
   - 后续按需开展与宏内核基线的关键负载对比，并适配升级 `web/` 控制台展示微内核拓扑与运行观测。

---

## 五、开源许可证与第三方源码来源说明

依据《2026年全国大学生计算机系统能力大赛操作系统设计赛中西部与华南区域赛章程》与《技术方案》第 3.2 节要求，本项目所有代码与设计文档的许可证及第三方来源均在仓库根目录许可证、设计文档与合规清单中明确说明：

- **项目许可证**：
  - 本队（`OS_proj7-dev` / `xv6-microkernel`）及基线团队新增/修改源码遵循 **BSD-2-Clause**（见 [LICENSE](../../LICENSE) 与 [BSD-2-Clause.txt](../../LICENSES/BSD-2-Clause.txt)）；
  - 设计文档、基线审计与 AI 提示词记录遵循 **CC-BY-SA-4.0**（见 [CC-BY-SA-4.0.txt](../../LICENSES/CC-BY-SA-4.0.txt)）。
- **上游基线与第三方源码来源**：
  1. **MIT `xv6-riscv` rev5**：https://github.com/mit-pdos/xv6-riscv/releases/tag/xv6-riscv-rev5 （`MIT`，见 [src/LICENSE](../../src/LICENSE)）；`src/user/cowtest.c` 衍生自 MIT xv6-riscv labs 并适配双架构；
  2. **2026 北航扩展版（"颜值爆表"团队 `xv6-vfs-hal`）**：https://gitlab.eduxiji.net/educg-group-48534-3136859/T2026100069911110-2748 （代码 `BSD-2-Clause`，文档 `CC-BY-SA-4.0`），提供 VFS/ext2/FAT32/块层/HAL、测试编排与 Web 教学控制台基线；
  3. **`xv6-loongarch-exp`**：https://github.com/SKT-CPUOS/xv6-loongarch-exp （`MIT` / xv6 衍生），为 `src/kernel/arch/loongarch/` 移植层提供初始基础并经基线与本队重构；
  4. **`yanjun-wen/xv6-extend-vfs` 官方测例**：https://github.com/yanjun-wen/xv6-extend-vfs （commit `21a6ac6805e3f7309da5576423eb4feb0efc8566`，`GPL-3.0-only`，见 [GPL-3.0-only.txt](../../LICENSES/GPL-3.0-only.txt) 与 [VFS_TESTS_PIN.txt](../../tests/VFS_TESTS_PIN.txt)），包含独立用户态测试源码 `src/user/test1.c`、`src/user/test2.c`、`src/tests/hello.c` 与脚本 `src/tests/cmds.sh`。

完整逐文件来源与许可证清单见 [开源许可证与第三方源码合规说明](../compliance.md) 及仓库根目录 [NOTICE](../../NOTICE)。
