# AI 辅助的 xv6 微内核化重构：项目开发日志

**文档作者：** 项目开发团队  
**项目仓库：** [suxinlan98/OS_proj7-dev](https://github.com/suxinlan98/OS_proj7-dev)

项目开发围绕三条主线推进：将文件系统与设备 I/O 业务迁移到用户态；建立支撑服务协作的 IPC、Capability 和硬件资源管理机制；完善服务退出、崩溃恢复及双架构验证。各项工作经过多轮实现、问题修正和架构收敛逐步形成当前系统。

## 1. 基线诊断与微内核架构探索

**时间：2026-11-24 至 2026-11-25**

围绕 xv6 与 2026 BUAA 扩展环境开展基线诊断，形成微内核架构方案，明确将 VFS、文件系统、块缓存和常规设备 I/O 逐步迁移到用户态，内核保留进程、虚存、IPC、中断和硬件资源控制等基础机制。

针对 RISC-V 与 LoongArch64 的启动、中断、时钟、页表和 DMA 差异开展排查；通过 LoongArch64 最小探针验证副核唤醒路径，补齐 `hal_boot_secondary()`，并建立服务进程槽位预留、双架构构建隔离和 CI 工作流。

**代表性提交：** `e5fcf65f`（仓库初始化）、`d8ba077a`（LoongArch 副核启动）、`8dc9d7cd`（双架构构建隔离）、`de5ce897`（Agent 规范与静态检查）。PR [#1](https://github.com/suxinlan98/OS_proj7-dev/pull/1) 合入基线缺陷分阶段修复，合并提交为 `5b3e1532`。

## 2. IPC、Capability 与内存传递基础

**时间：2026-11-26 至 2026-12-02**

建立 IPC Endpoint、Capability、请求/回复队列和 IRQ 路由，使服务之间能够通过受控消息通信。引入 initramfs，为启动阶段的用户态程序提供内存镜像加载路径；引入双架构 COW，并通过 IPC Grant 为调用方缓冲区提供受控的跨地址空间读写能力。

期间还修复 WAL 并发写入中的事务准入饥饿问题，并加固崩溃测试驱动的输出读取与进程终止逻辑。IPC 数据传递设计最终采用调用方显式授权、内核执行受控搬运的方式，避免任意跨进程指针访问。

**代表性提交与 PR：** `bc1772fd`（WAL 公平准入）；PR [#2](https://github.com/suxinlan98/OS_proj7-dev/pull/2)（进程退出释放路径）、[#3](https://github.com/suxinlan98/OS_proj7-dev/pull/3)（IPC/Endpoint/IRQ）、[#4](https://github.com/suxinlan98/OS_proj7-dev/pull/4)（initramfs）、[#5](https://github.com/suxinlan98/OS_proj7-dev/pull/5)（COW）、[#6](https://github.com/suxinlan98/OS_proj7-dev/pull/6)（IPC Grant）。

## 3. 用户态设备驱动与中心化 VFS

**时间：2026-12-03 至 2026-12-06**

实现 `dvmmap` / `dvmunmap`，为用户态驱动提供受控的设备 MMIO 映射；抽离 `early_uart` 作为启动早期和 panic 输出通道，再将常规 UART/Console 驱动迁移到用户态 `consdrvd`、`uartd` 与 `consoled` 服务。

随后引入中心化 `vfsd`，由用户态统一管理 FD、共享偏移、cwd、pipe 和路径/挂载相关状态。为限制服务权限，补充 `service_fork()`、Capability 显式装配和 IRQ authority，并将权限门控接入 init 的服务启动流程。

**代表性提交与 PR：** PR [#11](https://github.com/suxinlan98/OS_proj7-dev/pull/11)（`dvmmap`）、[#12](https://github.com/suxinlan98/OS_proj7-dev/pull/12)（`early_uart`）、[#13](https://github.com/suxinlan98/OS_proj7-dev/pull/13)（用户态串口驱动）、[#14](https://github.com/suxinlan98/OS_proj7-dev/pull/14)（中心化 `vfsd`）；`3cf72905`（服务 Capability 与 IRQ authority）。

## 4. 文件系统与块 I/O 全栈迁移

**时间：2026-12-07 至 2026-12-08**

引入固定物理内存分配原语和用户态 `virtio_diskd`，建立用户态 `bcache`，并拆分 vnode 层次。随后逐步迁移 `xv6fsd`、`ext2d`、`fat32d` 三个文件系统后端及用户态 `vfsd`，移除内核中的普通文件系统、VFS、块缓存和相关代理业务。

同时建立统一文件系统 ABI 和抽象 ELF 字节流加载路径，使 `exec` 能通过 IPC 从文件服务读取程序内容；通过 ELF 符号门禁检查内核是否残留已迁出模块的代码。

**代表性提交与 PR：** PR [#16](https://github.com/suxinlan98/OS_proj7-dev/pull/16)（PMEM）、[#17](https://github.com/suxinlan98/OS_proj7-dev/pull/17)（`virtio_diskd`）、[#18](https://github.com/suxinlan98/OS_proj7-dev/pull/18)（`bcache`）、[#19](https://github.com/suxinlan98/OS_proj7-dev/pull/19)（vnode 分层）、[#20](https://github.com/suxinlan98/OS_proj7-dev/pull/20)（`xv6fsd`）、[#21](https://github.com/suxinlan98/OS_proj7-dev/pull/21)（`ext2d`）、[#22](https://github.com/suxinlan98/OS_proj7-dev/pull/22)（`fat32d`）、[#23](https://github.com/suxinlan98/OS_proj7-dev/pull/23)（用户态 VFS）。

## 5. 服务监督、IPC 生命周期与故障恢复

**时间：2026-12-09 至 2026-12-18**

第一轮集中审计后，将原本较大的审计修复拆分为内核稳定性、用户态 daemon I/O、服务恢复和文档等多个 PR；完善 init 服务监督、失败 spawn 清理、重启退避、IRQ/DMA 退出清理及恢复测试。

后续围绕服务重启和进程替换继续收敛 IPC 生命周期：引入单接收者 Endpoint 与 `receiver_epoch`，处理 `kexec()` 后旧 IPC 状态残留；通过 `topo_tier` / `EIPC_TOPO` 限制特定同步阻塞调用方向，并以 `ksources_refs` 管理内核通知源的生命周期。与此同时修复 pipe 写入死锁、LoongArch PCI DMA 复位顺序、Console 错误传播、嵌套卸载和 WAL abort 后缓存状态失效等问题。

**代表性提交与 PR：** PR [#27](https://github.com/suxinlan98/OS_proj7-dev/pull/27)–[#30](https://github.com/suxinlan98/OS_proj7-dev/pull/30)（审计修复拆分）；[#31](https://github.com/suxinlan98/OS_proj7-dev/pull/31)–[#33](https://github.com/suxinlan98/OS_proj7-dev/pull/33)（Grant 权限方向与通知权限）；[#44](https://github.com/suxinlan98/OS_proj7-dev/pull/44)（VFS 客户端重挂载）；[#47](https://github.com/suxinlan98/OS_proj7-dev/pull/47)–[#59](https://github.com/suxinlan98/OS_proj7-dev/pull/59)（IPC 生命周期、拓扑和服务恢复修正）。

## 6. 文件系统恢复、架构清理与性能优化

**时间：2026-12-18 至 2026-12-22**

补齐 `execve`、环境变量和 PATH 搜索；针对 ext2/FAT32 的异常状态增加 dirty-bit 自愈与 fsck v2。随后通过堆叠 PR 推进 clean-arch、dcache、并行测试 runner、目录模块化、文件 I/O 错误传播和 IPC 端口保活，并移除旧版 Web 控制台代码。

性能工作覆盖 pipe direct grant、IPC local-hart handoff、批量文件 I/O、ASID/TLB、COW 引用计数、页表遍历、argv/envp 内存布局和 bcache 查找。同步适用的 2026 xv6-riscv 上游修复，并补充 ext2/FAT32 后端崩溃后的非根挂载自动恢复。

**代表性提交与 PR：** PR [#61](https://github.com/suxinlan98/OS_proj7-dev/pull/61)、[#62](https://github.com/suxinlan98/OS_proj7-dev/pull/62)、[#64](https://github.com/suxinlan98/OS_proj7-dev/pull/64)；堆叠 PR #65–#72（架构清理、dcache、测试并行化、fsck v2 等）；PR #73–#78（性能优化）；PR [#79](https://github.com/suxinlan98/OS_proj7-dev/pull/79)（上游同步）、[#80](https://github.com/suxinlan98/OS_proj7-dev/pull/80)（IPC 自调用拒绝）、[#81](https://github.com/suxinlan98/OS_proj7-dev/pull/81)（ext2/FAT32 自动重挂）。

## 7. 审计修正、能力具名查找与陷入路径优化

**时间：2026-12-23**

对 `c9ecda5` 审计计划中的 Phase 1–3 问题进行源码复核，修复确认成立的内核、存储驱动、VFS 和 init 缺陷；对不成立或依据不足的判断予以修正，不因审计报告列出就直接认定为 Bug。

引入 IPC Capability 名称设置和查找接口，降低服务代码对固定槽位编号的依赖；优化双架构 trap/ecall 通用路径，减少重复的进程查找、关中断状态维护和 trapframe 初始化工作。同期完成优势分析、Web 控制台方案和答辩材料相关文档。

**代表性提交与 PR：** PR #82（Capability 具名查找）、[#83](https://github.com/suxinlan98/OS_proj7-dev/pull/83)（优势分析）、[#84](https://github.com/suxinlan98/OS_proj7-dev/pull/84)–[#87](https://github.com/suxinlan98/OS_proj7-dev/pull/87)（审计修复与文档校正）、[#88](https://github.com/suxinlan98/OS_proj7-dev/pull/88)（trap/ecall 优化）。

## 8. Console 异步 TX、mm_lock 与 AsyncCall

**时间：2026-12-24**

针对大块 Console 写入在 `vfsd → consoled → uartd` 多级同步调用中阻塞的问题，将 TX 路径改为非阻塞状态与低水位 `CAP_N` 通知，由 vfsd 延迟完成原始请求。PR #89 合入提交 `03467786350e5a8bbec978180857727fee5c6f05`。

为支持异步 IPC 期间调用方继续运行，引入每进程 `mm_lock`，保护跨进程逐页解析、映射和拷贝与 `fork`、`exec`、`exit` 等地址空间操作之间的并发关系。PR #90 合入 `e99407d0f959e720cee16dd53882a8f9b709e09b`。

随后实现纯消息 `AsyncCall`，提供 `ipc_acall` / `ipc_areap`，并将异步处理扩展到 bcache、WAL、`fs_server` 和 `vfs_async` 的文件读写、目录、执行文件读取、挂载及 fsck 路径。PR #91 合入 `f0be166f77919cbe3749f04ad689ed0ed2ca5ca1`。答辩 PPT 最终由提交 `f60400075e2703cb9d904f1dd9b6b345c2d9aa1e` 加入主线。

## 9. 阶段性测试与运行记录

**GitHub Actions：** Run [51485433854](https://github.com/suxinlan98/OS_proj7-dev/actions/runs/51485433854) 对应提交 `03467786350e5a8bbec978180857727fee5c6f05`，6/6 个 job 成功。RISC-V 与 LoongArch64 各运行 12 项 VFS/SMP suite，另完成两架构 Baseline Quick。该次 CI 早于 PR #90、#91 和最终 PPT 提交。

**本地 QEMU：** 在 RISC-V 64、`-smp 1`、提交 `0346778` 上，`constest`、`svcrecovertest` 和 `vfsinflight` 的 runner 日志均为 PASS；串口日志分别出现 `constest: ALL_OK`、`svcrecovertest: ALL_OK` 和 `vfsinflighttest: ALL_OK`。

上述运行记录对应 `0346778`，不能用来替代对后续 `f604000` 的完整双架构回归。PR #90、#91 中报告的全量测试结果属于各 PR 的验证记录，本阶段未附加独立的完整运行日志。
