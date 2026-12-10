# xv6 双架构微内核架构演进指南

本文档记录面向 **RISC-V 64** 与 **LoongArch64** 双架构、支持 **xv6fs（含 WAL） / ext2 / FAT32** 的 xv6 微内核总体架构、已落地的核心机制，以及后续向硬件级故障隔离与服务监管自愈演进的方向。具体数据结构、操作码与实现细节以源码为准，本文档仅约束架构边界与演进方向。

---

## 一、核心设计原则

1. **纯机制微内核**：内核只保留进程调度、虚存与保护、陷阱与中断路由、纯 IPC 传输与能力授权、受控设备资源映射（MMIO / 固定 DMA 物理页）以及抽象自举装载机制；文件系统、VFS、块缓存与常规外设驱动的策略和状态全部运行在用户态独立地址空间中。内核严禁耦合任何文件系统、块设备或终端业务语义，也不硬编码业务端点。
2. **原语正交、语义纯粹**：不同职责拆分为独立系统调用与独立消息结构，不复用字段或魔数哨兵表达多种含义，避免把本可解耦的机制绑死在一起。
3. **用户态直连服务，拒绝扭曲的内核代理层**：POSIX 文件描述符、管道、终端、目录命名空间与挂载管理调用全部由用户态 `ulib` 通过 IPC 直连用户态 `vfsd`，内核不保留 `ofile`、VFS 或路径转发系统调用。
4. **单默认启动路径与严格无环拓扑**：始终保持一条默认构建/启动路径；所有常驻服务组成严格单向依赖有向无环图（DAG），按最小权限持有端点能力并在双架构持续回归验证。

---

## 二、总体分层与当前拓扑

当前系统已完成 **只读内存引导（`initramfs`）、双架构 COW、能力化纯 IPC 与随调用内存授权（Grant）、中断路由与独占授权、用户态 MMIO 映射与固定物理内存（`pmem`）、串口/终端分层（`uartd` + `consoled`）、无缓存 VirtIO 块驱动（`virtio_diskd`）、三大独立文件系统服务（`xv6fsd` / `ext2d` / `fat32d` + 用户态 `bcache` 库）、全功能用户态 `vfsd`（FD / 管道 / 挂载表 / `vnode` 缓存 / 命名空间），以及内核零文件概念的抽象 ELF 字节流装载（`exec_bind`）**。内核中所有文件系统、块缓存、VFS 与常规驱动代码已彻底清零，并通过 `check_repo.py` 全部 8 类内核 ELF 禁用符号门禁校验。

```mermaid
flowchart TB
    subgraph Apps["用户态应用层 (ulib 将全部 15 类 FD / 管道 / 命名空间 / 挂载操作直连 vfsd)"]
        INIT["/boot/init (PID 1)\n创建端点 / 最小权限能力装配 / 拉起 7 个常驻服务与 sh"]
        USER["sh / mount / umount / usertests / vfsbench / ipctest 等"]
    end

    subgraph Services["用户态常驻服务层 (PFLAG_SERVICE 预留槽位，严格单向 DAG)"]
        VFSD["vfsd\n每进程 FD 表与 cwd / 打开文件表 / 内存管道\n挂载表 (mtable) / 统一 vnode 缓存 / EXEC_OP_* 字节流服务"]
        CONS["consoled (零硬件特权)\n终端行规程 (回显 / 退格 / ^U / ^D / ^P)"]
        UART["uartd (独占 UART0 硬件)\n16550A MMIO (dvmmap) + UART0_IRQ"]
        XV6FS["xv6fsd\n用户态 WAL 重做日志 + 私有 bcache"]
        EXT2["ext2d\n独立 ext2 服务 + 私有 bcache"]
        FAT32["fat32d\n独立 FAT32 (含 LFN) 服务 + 私有 bcache"]
        BLK["virtio_diskd (无缓存纯块 I/O 驱动)\nVirtIO-MMIO / VirtIO-PCI (devinfo + dvmmap)\n固定 DMA 页 (pmem_alloc) + VIRTIO0_IRQ + Badge 分区隔离"]
    end

    subgraph Kernel["xv6 纯机制微内核 (TCB — RISC-V Sv39 / LoongArch64 4级页表，零 FS/VFS/块驱动残留)"]
        K_PROC["进程调度 / COW 页引用计数 / NPROC_SVC 服务槽位\n多订阅者 proc_hook (FORK/EXIT) / 抽象 exec 装载器 (exec_bind)"]
        K_IPC["纯 IPC 引擎 (Endpoint + Capability + Badge + Call-Scoped Grant + ipc_kcall)"]
        K_DEV["IRQ 路由与独占授权 (irq.c: UART0_IRQ / VIRTIO0_IRQ)\n高位 MMIO 映射 (dvmmap / devinfo) + 固定 DMA 物理页 (pmem_alloc)"]
        K_BOOT["只读 initramfs (/boot 嵌入 8 个核心 ELF) + 无锁轮询 early_uart (早期打印与 panic)"]
    end

    USER -->|"用户态 IPC (CAP_VFSD)"| VFSD
    K_PROC -->|"同步 proc_hook + 内核 EXEC_OP_* 流装载"| VFSD
    VFSD -->|"同步 ipc_call"| CONS
    CONS -.->|"异步 ipc_notify"| VFSD
    VFSD -->|"统一 fs_abi (nlookup 契约)"| XV6FS
    VFSD -->|"统一 fs_abi (nlookup 契约)"| EXT2
    VFSD -->|"统一 fs_abi (nlookup 契约)"| FAT32
    XV6FS -->|"WAL/孤儿回收日志"| CONS
    CONS -->|"同步 ipc_call"| UART
    UART -.->|"异步 ipc_notify"| CONS
    XV6FS -->|"BLK_VOL_XV6"| BLK
    EXT2 -->|"BLK_VOL_EXT2"| BLK
    FAT32 -->|"BLK_VOL_FAT32"| BLK
    UART -->|"dvmmap / irq_*"| K_DEV
    BLK -->|"dvmmap / pmem_alloc / irq_*"| K_DEV
```

- **严格单向依赖（DAG）**：上层服务通过同步 `ipc_call` / `ipc_call_grant` 调用下层（`vfsd` → `xv6fsd` / `ext2d` / `fat32d` → `virtio_diskd`，以及 `vfsd` / `xv6fsd` → `consoled` → `uartd`），下层仅通过非阻塞 `ipc_notify` 向上层投递异步就绪事件；文件系统后端绝不持有 `CAP_VFSD` 或反向回调 `vfsd`，从根源上消除跨服务循环调用死锁。
- **最小权限能力装配**：`/boot/init` 创建服务端点，按最小权限派生接收/发送/分区 `badge` 能力并通过 `fork_svc` 仅保留目标服务所需的句柄槽位，随后关闭自身持有的全部底层驱动与文件系统后端能力；普通用户进程仅继承连接 `vfsd` 的发送能力（槽位 15 `CAP_VFSD`），无法绕过 `vfsd` 直接访问任何文件系统后端、块驱动或硬件资源。

---

## 三、已落地核心机制与关键取舍

### 1. 只读内存引导（`initramfs`）与内核零文件抽象 ELF 流装载
- **只读 `initramfs` 自举**：采用标准 SVR4 `cpio (newc)` 归档嵌入内核 `.rodata`，常驻对应 `/boot/*`（打包 `init`、`uartd`、`consoled`、`virtio_diskd`、`xv6fsd`、`ext2d`、`fat32d`、`vfsd` 共 8 个核心 ELF），不依赖任何磁盘驱动即可完成全部核心服务自举，并为后续服务崩溃重启提供不可篡改的内存镜像源。
- **抽象 ELF 字节流装载（`exec.c` + `src/abi/exec_abi.h`）**：内核完全移除磁盘 inode、目录与 VFS 概念，`kexec` 通过统一的 `elf_source` 字节流接口构建新页表：对 `/boot/*` 直接读取只读 `initramfs`；对普通磁盘程序则通过受 `PFLAG_SERVICE` 门控注册的 `SYS_exec_bind` 端点（由 `vfsd` 承接），以内核盖戳 `sender_pid == 0` 的 `ipc_kcall` / `ipc_kcall_grant` 发送 `EXEC_OP_OPEN` / `EXEC_OP_READ` / `EXEC_OP_CLOSE`，按 4 KiB 页粒度流式装入新用户页表。

### 2. 纯内核 IPC、能力授权与数据面传输
- **MPSC Endpoint + Capability 模型**：每个端点采用严格的多发送者单接收者（MPSC）模型（单活动接收者 `recv_owner` / 单等待槽 `receiver`，彻底消除多接收者争抢异步 `notify_pending` 位图的语义歧义，同时允许 `init` 保活主端点在服务重启空窗期缓冲 `sendq` 请求并平滑接管）；进程通过统一私有能力表持有端点能力（`CAP_R` / `CAP_W` / `CAP_GRANT` + 不可伪造 `badge`，支持 `ipc_cap_mint` 单调降权派生）与独占中断能力（`CAP_TYPE_IRQ`）；内核不维护任何静态业务服务端点表。
- **消息分离与无限制延迟应答**：请求与应答拆分为独立结构（无字段语义重载）；单线程或异步事件驱动服务（如 `vfsd`、`consoled`、`virtio_diskd`）借助基于调用方索引的 `rcvid` 支持任意并发调用方的乱序/延迟应答。
- **数据面策略（明确不采用 `ipc_forward`）**：
  - 小标量与元数据结果直接走应答内联词返回；
  - 变长缓冲区采用**随调用多槽内存授权（`ipc_call_grant` / `ipc_kcall_grant` + `ipc_grant_copy`）**，仅在直接调用对之间当次有效且不暴露调用方原始虚地址，由内核结合 `vmfault_proc` / COW 跨页表直接搬运（支持直接拷入/拷出驱动 `pmem_alloc` 物理页，零额外弹跳拷贝），并通过页表钉住防护并发 `kill` 悬空；
  - 明确放弃跨服务尾调用转发 `ipc_forward`，保证上层服务始终掌握真实返回字节数、文件偏移推进与挂载引用生命周期。

### 3. 全用户态 VFS、命名空间与进程生命周期协同
- **无内核 FD / VFS 路线**：彻底移除内核 `p->ofile[]`、`file.c`、`pipe.c`、`vfs.c`、`vnode.c`、`sysfile.c`、`sleeplock.c`、过渡桥接层 `kfs_tmp.c` 及全部 15 个文件/管道/目录/挂载相关系统调用；由 `ulib` 通过 `src/abi/vfs_abi.h` 直连 `vfsd`。
- **`vfsd` 全状态托管与防饥饿卸载**：`vfsd` 统一维护每进程 FD 表与 `cwd`、全局打开文件表、内存管道、挂载表（`mtable`，含跨挂载点 `..` 穿越、繁忙检测与挂载点防 `unlink`）以及 `vnode` 缓存；针对单队列下高频并发 `open/read/close` 抢占 `umount` 的问题，通过基于 `close_gen` 的有界卸载排空退避门限（`VFS_EAGAIN`）消除卸载写者饥饿。
- **身份认证与生命周期同步**：内核在 IPC 请求中自动盖戳不可伪造的 `sender_pid`；通过通用、多订阅者的同步生命周期 Hook（`proc_hook_register` / `proc_hook_unregister`，投递 `PROC_HOOK_FORK` 与 `PROC_HOOK_EXIT`），保证 `fork` 时的 FD / `cwd` 继承以及正常/异常退出时的句柄、管道唤醒与 `vnode` 引用回收无竞态且不可被 `kill` 静默跳过。

### 4. 三大独立文件系统服务与私有 `bcache` 库
- **三进程故障与地址空间隔离**：`xv6fs`、`ext2`、`FAT32` 分别运行在独立的非特权服务进程 `xv6fsd`、`ext2d`、`fat32d` 中，各自静态链接同一份用户态 LRU 块缓存库（`src/user/bcache.c`），运行时地址空间与缓存实例完全隔离，不设全局共享 `bcache` 服务瓶颈；`xv6fsd` 在用户态完整保留物理重做日志（`xv6fs_log.c` WAL）与启动/重挂载崩溃恢复语义。
- **统一后端协议与精确 `nlookup` 契约（`src/abi/fs_abi.h`）**：`vfsd` 与三套后端通过统一的 14 个 `FS_OP_*` 操作码通信；采用类 FUSE 的精确 `nlookup` 引用计数模型（`FS_OP_MOUNT` / `LOOKUP` / `CREATE` / `MKNOD` 递增后端 `vfs_refs`，`vfsd` 淘汰 `vnode` 时批量发送 `FS_OP_FORGET(inum, nlookup)`），既严格保留 POSIX “打开后 `unlink` 仍可读写、最后关闭后再回收磁盘块”与孤儿回收语义，又避免了每次路径查找引发分布式引用计数抖动。

### 5. 用户态块驱动（`virtio_diskd`）、固定物理内存与硬件级分区隔离
- **固定物理内存原语（`pmem_alloc` / `pmem_free`）**：内核 `pmem.c` 为用户态驱动分配清零且钉住的 4 KiB 物理 RAM 页，映射至独立高位虚拟窗口 `[DEV_DMA_BASE, DEV_DMA_TOP)`（每段映射后带未映射保护页，位于 `p->sz` 之上、`DEV_MMIO_BASE` 之下），与 `fork`（`uvmcopy`）、COW 及 `sbrk` 堆彻底隔离；显式向用户态返回剥离直接映射掩码后的每页纯总线物理地址（`hal_kva_to_bus_pa`），不假设跨页物理连续，由驱动显式构造 Scatter-Gather 描述符链。
- **架构无关无缓存块驱动（`virtio_diskd`）**：零架构条件编译，通过 `devinfo(DEV_ID_BLK0, ...)` 动态识别 RISC-V `VirtIO-MMIO v2` 或 LoongArch64 `VirtIO-PCI Modern` 传输层，结合 `dvmmap`、`pmem_alloc`、`VIRTIO0_IRQ`（`irq_ack` 后重检 `used` 环防丢中断）与 `rcvid` 延迟应答并发处理多路块读写，内部不设任何块缓存。
- **基于能力 `badge` 的分区强隔离（`src/abi/blk_abi.h`）**：`init` 为三个文件系统服务分别派生盖有 `BLK_VOL_XV6`、`BLK_VOL_EXT2`、`BLK_VOL_FAT32` 不可伪造 `badge` 的发送能力；`virtio_diskd` 依据内核传入的 `req.badge` 强制执行分区起始扇区换算与容量越界拦截，并通过 `BLK_OP_INFO` 回报卷标识供挂载校验，使任一文件系统服务即使被攻破或逻辑出错也无法越界读写其他分区的磁盘块。

### 6. 中断路由、MMIO 映射、串口/终端分层与服务授权解耦
- **三层中断解耦与纯能力化独占授权**：纯软件 IPC（`ipc.c`）→ 中断能力与路由管理（`irq.c`）→ 双架构中断控制器 HAL（RISC-V PLIC / LoongArch64 LS7A APIC + EXTIOI）。中断管理拆分为正交原语（能力铸造 `irq_cap_create`、路由 `bind/unbind`、控制器开关 `enable/disable`、完成应答 `ack`）；`UART0_IRQ` 与 `VIRTIO0_IRQ` 由 `init` 通过 `irq_cap_create` 铸造独占 `CAP_TYPE_IRQ` 能力并在 `fork_svc` 时随句柄表直接授予驱动进程（零 PID 授权表、零 SMP 启动竞态），驱动崩溃退出关闭最后一个 `CAP_TYPE_IRQ` 引用时自动关中断、拆路由并释放独占权，与 `init` 保活通信端点完全正交。
- **正交服务创建与高位 MMIO 映射**：`fork_svc` 仅负责从预留服务池 `[0, NPROC_SVC)` 分配 `PFLAG_SERVICE` 进程，与具体设备或中断解耦；`dvmmap` / `dvmunmap` 将经 HAL 白名单校验的外设物理窗口映射至 `[DEV_MMIO_BASE, DEV_MMIO_TOP)`（LoongArch64 强制强序非缓存 `MAT_SUC` 并保留页内偏移），退出或 `exec` 时按 `do_free=0` 安全卸载，绝不混入 `kfree`。
- **串口与终端分层 + `early_uart` 兜底**：`uartd` 独占 16550A MMIO 与 `UART0_IRQ`，仅提供原始字节流收发；`consoled` 零硬件特权，仅负责规范行规程与 `Ctrl-P`（`SYS_procdump`）；内核仅保留无锁、仅发送的轮询 `early_uart` 用于开机早期打印与 `panic` 兜底。

### 7. 双架构底层基线、头文件分层与静态洁净门禁
- **清晰的源码与参数边界**：跨层协议头统一归位至 `src/abi/*_abi.h`（严禁架构条件编译与硬件物理地址字面量），用户态文件系统类型与配额统一归位至 `src/include/`（`fs_param.h`、`fs.h`、`file.h`、`stat.h`、`fcntl.h`），内核自身资源配额收敛于 `src/kernel/param.h`。
- **双架构一致机制与静态门禁**：COW 物理页引用计数、多核 SMP 引导（含 LoongArch64 副核在线探测与 IPI 启动）、逻辑时钟（10 Hz）、MMIO 非缓存映射及 LS7A 边沿/电平中断防丢失已在双架构对齐；`.github/scripts/check_repo.py` 自动对内核 IPC 头文件纯洁性、共享 ABI 平台无关性以及 **全部 8/8 类内核 ELF 禁用符号**（`ext2`、`fat32`、`vfs`、`xv6fs`、`bio`、`log`、`virtio`、`uart/console`）执行强门禁检查。
- **洁净基线锚点**：原始仓库基线的 57 项缺陷已全部前置修复，具体记录与双架构工程红线见 [基线缺陷清单](../baseline/bugs.md) 与 [工程陷阱手册](../baseline/traps.md)。

---

## 四、后续演进方向

核心存储栈与常规外设驱动已全部运行于用户态，后续工作聚焦于硬件级 DMA 安全收口、常驻服务崩溃监管自愈以及展示观测：

1. **驱动异常退出时的确定性硬件 DMA 停机与设备原语权限收紧**
   - 在 `pmem_cleanup` 释放驱动钉住的 DMA 物理页之前，补齐双架构**确定性硬件 DMA 停机/截断机制**（如 RISC-V 复位 VirtIO-MMIO 设备状态寄存器、LoongArch64 通过 PCI ECAM 清除 `PCI_COMMAND` 的 Bus Master 位），确认硬件 DMA 停止后再将物理页归还空闲链表；若停机确认失败则退化为 `do_free=0` 物理页隔离，严防无 IOMMU 环境下野 DMA 写坏内核或其他进程内存；
   - 将 `dvmmap` 与 `pmem_alloc` 的权限校验（`devmap_check_perm` / `pmem_check_perm`）随监管策略进一步收紧至 `PFLAG_SERVICE` 及显式设备能力授权范围。
2. **服务监管、新端点重绑定与诚实故障自愈**
   - 将 `/boot/init`（或独立监管进程）从启动期装配扩展为运行期常驻监管：监测常驻服务异常退出或失活，从只读 `/boot/*` 重新拉起崩溃服务，并为服务重启预留保底物理内存配额；
   - 引入**服务端点重绑定/能力热切换机制**（涵盖上游服务持有的后端发送能力以及内核 `exec_bind` 装载端点），使依赖服务在重连期间有界退避或平滑切换，无需级联重启整套用户态；
   - 坚守**诚实故障恢复边界**：`xv6fsd` 重启后依托磁盘 WAL 自动恢复元数据一致性；对无日志后端或写完成前中断的非幂等有状态句柄，通过会话代次（generation/epoch）明确失效报错，绝不静默重放半截写操作掩盖数据不一致。
3. **数据面按需加速、故障注入验证与可视化展示**
   - 后续如大块文件吞吐成为瓶颈，可在 `vfsd`、文件系统服务与 `virtio_diskd` 之间按需引入预映射共享内存缓冲池以进一步压缩跨服务拷贝开销；
   - 在双架构 `make verify-all`（22 项 QEMU 套件 + 全量 `usertests`）与双架构 `test-xv6.py crash` 回归底线之上，补齐面向驱动/文件系统/VFS 进程被杀或异常崩溃的故障隔离与自愈测试套件；
   - 开展与宏内核基线的关键负载对比，并升级 `web/` 控制台以实时呈现双架构微内核服务 DAG 拓扑、IPC 流量与故障自愈过程。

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
