# 项目优势与创新点分析

- **项目名称：** xv6 双架构纯机制微内核（xv6-riscv rev5 与 2026 北航扩展版的微内核化重构）
- **代码快照：** `80efa3c14560190aaa41ebea4bcc0ac9c449daf4`（`main`）
- **研究范围：** 当前 `main` 已合并、源码已完成的实现；不纳入未完成的内存管理、进程管理改动、新旧 Web 控制台、尚未实施的审计整改计划和未合并方案。
- **证据原则：** 源码实现、测试设计、历史测量和实际运行结果分开陈述。本文未在当前快照上执行构建、静态检查或 QEMU，因此不把测试源码、脚本断言或历史日志写成当前版本的通过结论。

## 1. 项目定位与总体优势

本项目并非离开既有教学内核重新编写操作系统，而是在 xv6-riscv rev5 和 2026 北航扩展版的基础上做微内核化重构：保留进程调度、虚存、陷阱、时钟和最小设备机制等基础能力，把文件系统、VFS、块缓存、块驱动、串口和终端从内核中迁出，改由 `init` 和七个常驻用户态服务组成的 I/O 栈承担。项目同时面向 RISC-V64 与 LoongArch64，并在用户态接入 xv6fs、ext2 和 FAT32 三类文件系统。

因此，项目关注的不是增加一组孤立系统调用，而是回答三个相互关联的问题：内核究竟应保留什么机制；服务之间凭什么权限通信、旧实例如何失效；某个服务崩溃后，哪些状态可以重建，哪些必须诚实丢弃。围绕这三个问题，项目形成了纯机制内核边界、端点能力与调用期数据传递、最小权限装配与同步拓扑、无 IOMMU 设备生命周期，以及跨服务差异化恢复五项核心设计特点。

![图 1：微内核边界与用户态 I/O 服务栈](assets/advantage-boundary.svg)

*图 1：只读启动镜像、内核机制边界、`init` 监管关系和七个常驻服务的真实同步/异步通信方向。*

## 2. 五项核心设计特点

### 2.1 纯机制内核与可检查的用户态服务边界

**解决的问题与约束。** 传统宏内核把文件系统、块缓存和驱动与调度、虚存放在同一地址空间，职责边界主要靠源码目录和人工约定维持；即使把部分代码移入用户态，只要启动仍依赖磁盘上的服务镜像，或内核仍残留后端符号，边界就可能在后续迭代中被重新穿透。

**设计选择。** 项目保留进程调度、虚存、陷阱、IPC、ELF 加载，以及设备、IRQ、DMA 授权等必要机制，把文件系统和常规设备功能整体放到用户态。`init` 与 `uartd`、`consoled`、`virtio_diskd`、`xv6fsd`、`ext2d`、`fat32d`、`vfsd` 共八个 ELF 被封装进内核只读镜像，启动时由内核加载，因此引导过程不依赖待启动的文件系统服务自身。用户态代码与内核通过共享 ABI 和受控系统调用交互。

**本项目的具体实现差异。** 边界不只体现在“把文件系统源码搬到 `src/user/srv`”：只读嵌入式启动镜像、固定服务集合和静态门禁共同把职责划分变成了可启动、可重启、可检查的结构。`.github/scripts/check_repo.py` 同时检查内核 IPC 源文件是否包含文件系统或驱动头文件、共享 ABI 头是否混入平台常量，以及内核 ELF 是否重新出现八类被迁出的功能符号。

**关键证据。** 服务分层与真实调用方向见图 1。启动镜像由 `src/Makefile:224-226` 以 `.incbin` 嵌入内核 `.rodata`，经 `initramfs_lookup()`（[initramfs.c](../src/kernel/core/initramfs.c#L145)）和 `exec_load_from_initramfs()`（[exec.c](../src/kernel/core/exec.c#L263)）加载。静态规则见 [check_repo.py](../.github/scripts/check_repo.py#L75)，IPC 与 ABI 纯洁性检查见同文件 `:222` 起。代表性提交包括 `3cf7290`（UART 能力与 IRQ 隔离）、`437be4e`/`ea01d04`（串口与终端服务迁移）、`c350c80`（块驱动迁移）和 `bb62c7b`（中心 VFS 服务）。测试设计方面，`check_repo.py` 提供静态门禁规则，microkernel 和 fsck 套件从用户态调用服务并验证跨服务结果；这些均是源码与测试设计证据，不是当前版本的实跑结果。

**已知限制。** 静态符号检查可以发现显式残留和 ABI 污染，却不能形式化证明不存在间接调用或共享数据结构耦合；内核仍保留 HAL、DMA、设备授权、IRQ 路由和 IPC 机制，不能把“纯机制”理解为内核与硬件完全无关。嵌入式镜像也意味着内核 ELF 的体积包含只读服务镜像，而非把这些代码从系统镜像中抹去。

### 2.2 端点能力生命周期与显式数据传递模型

**解决的问题与约束。** 服务化以后，调用者需要把“谁能向哪个端点发送”“谁有权接收或转授”与管理数据的缓冲区访问分开处理；同时，接收进程退出、执行新镜像或服务被新实例替换后，旧发送者可能仍持有指向已失效接收者的句柄，简单依赖 PID 或长期共享页会使旧请求与新实例发生混淆。

**设计选择。** 项目用 `CAP_R`、`CAP_W`、`CAP_N`、`CAP_GRANT_R`、`CAP_GRANT_W` 描述 IPC 端点权限，并规定每个端点最多一个活动 `CAP_R` 接收者。接收权安装时分配单调的 `receiver_epoch`。接收者执行新镜像或清理镜像时，`ep_reset_receiver_image()` 推进代次，取消发送队列中携带旧 `ipc_wait_gen` 的定向内核 RPC，并把旧代次的内核输入源计数清零、解绑对应 IRQ 路由；普通用户 send/call 入队时 `ipc_wait_gen` 为 0，不因该函数被取消，而是在端点失去接收者时由 `ep_wake_dead_queues()` 以 `EIPC_DEAD` 唤醒。IRQ 路由以 `ep_gen` 记录绑定代次，并在绑定前检查端点代次是否仍存活；回复身份另由 rcvid 中的回复代次位与调用者 `ipc_caller_gen` 的匹配校验，与 `receiver_epoch` 不是同一机制。`fork()` 只继承数据面 `CAP_W`/`CAP_N` 和拓扑层级，`CAP_R` 与控制面授予权不自动继承，必须通过显式能力传递交付。此外，`init` 为每次启动的 `vfsd` 分配单调递增的 VFS 会话 badge，随发给文件系统后端的 `CAP_W` 传递；它用于区分 `vfsd` 新旧会话，与 `virtio_diskd` 用 badge 选择磁盘卷区间是不同端点上的两套标识。

**本项目的具体实现差异。** 项目区分 **Capability Grant** 与 **Memory Grant**。前者是端点权限和能力句柄的授予，如启动期 `ipc_call_caps()` 配合父进程 `ipc_grant_cap()` 安装服务能力；后者是单次同步调用内的受限数据窗口：调用者通过 `ipc_call_grant()` 提交最多四个 grant 槽位，内核在调用方进程的 grant 表中保存 `struct ipc_grant { va, len, flags }` 描述，服务端只看到槽位长度、权限标志和 `rcvid`，不获得调用者 VA，也不会把调用者缓冲区映射进服务端地址空间；服务端以 `rcvid` + 槽位 + 偏移 + 长度请求 `do_ipc_grant_copy()`，由内核在调用者地址空间与服务端缓冲区之间执行复制。调用者还提供请求中的 `tag`/`data` 字段；`do_ipc_send()` 校验描述符的 flags 与 va/len 范围后，把长度和标志写入请求消息的 `grant_len[]`/`grant_flags[]`，并由内核填写 `badge`、`rcvid` 和 `sender_pid`；调用者 VA 只保存在调用方进程的 grant 表中，不写入服务端收到的消息。服务端复制数据时，`do_ipc_grant_copy()` 校验 rcvid 指向的调用者仍处于 `BLOCKED_REPLY`、`ipc_replier` 为当前服务且 `ipc_caller_gen` 匹配，再校验槽位、方向、偏移、长度和 flags 后执行内核复制。这使服务重启后“旧句柄失效”和“本次调用数据被谁访问”具有不同且明确的语义（见图 2）。

**关键证据。** `NIPC_GRANTS=4` 见 [ipc.h](../src/kernel/include/ipc.h#L8)，权限位见 [同文件](../src/kernel/include/ipc.h#L24)，请求/回复布局见 [同文件](../src/kernel/include/ipc.h#L49)。控制面端点创建与能力派生见 `sys_ipc_ep_create()`（[ipc.c](../src/kernel/ipc/ipc.c#L1320)）、[check_cap_derive()](../src/kernel/ipc/ipc.c#L1361) 和 `sys_ipc_cap_mint()`；接收者代次与清理见 `ep_reset_receiver_image()`（[ipc.c](../src/kernel/ipc/ipc.c#L804)）、`ipc_proc_clear_image()` 和 `ipc_proc_close_caps()`，定向内核 RPC 的入队代次见 `ipc_kcall_grant_common()`（[ipc.c](../src/kernel/ipc/ipc.c#L665)）；`fork` 继承边界见 `ipc_proc_fork()`（同上 `:780`）；Memory Grant 的发送校验位于 `do_ipc_send()`（`:940` 起），核心复制校验位于 `do_ipc_grant_copy()`（同上 `:1556`），启动期能力注入位于 `do_ipc_grant_cap()`（同上 `:1659`，系统调用入口为 `sys_ipc_grant_cap()`）。代表性提交包括 `40e403a`（拆分接收/发送授予权）、`e82324c`（单接收者与 epoch）、`3f7debe`/`255e313`（`ipc_grant_cap` 与调用方显式启用）、`3179106`（服务会话 badge）以及早期 grant 机制提交 `239612b`。`ipctest` 的设计覆盖权限与 badge、fork、多槽位嵌套读、grant 守卫、接收者 epoch ABA 和 `CAP_R` 唯一性等场景；它说明测试意图，不构成当前 PASS 证据。

**已知限制。** 这不是可以封装任意内核对象的通用 capability 系统，`CAP_*` 只作用于 IPC 端点；设备所有权、IRQ 和物理页由独立内核表管理。系统也没有提供通用的任意时刻 capability revoke，而是依靠代次、关闭、退出和会话替换形成受限失效语义。这些机制降低了旧引用误用风险，但本文未提供其不存在竞态或能力滥用的形式化验证结果。

### 2.3 最小权限服务装配与同步 IPC 拓扑约束

**解决的问题与约束。** 仅靠架构文档维护一张“谁调用谁”的 DAG，无法阻止运行中的下层服务反向同步调用上层服务；若启动时一次性给服务全部能力，依赖方向也无法在运行期生效。另一方面，服务又必须获得接收权、后端入口和硬件授权，授权时点必须与子进程尚未开始执行业务代码的阶段对齐。

**设计选择。** `init` 为每个服务创建只含控制面工厂权限的端点，通过一次性 `boot_cli` 启动子进程。子进程关闭除启动端点外的继承能力，调用父进程并阻塞在 `BLOCKED_REPLY`；父进程校验调用者身份后，在回复前设置其一次性 Tier，分派设备和 IRQ 权限，通过 `ipc_grant_cap()` 注入该服务需要的端点能力，再回复并关闭启动端点。这样子进程获得的第一批运行期权限已经是最小集合。同步调用路径要求调用者的 Tier 数值小于接收者的 Tier 数值，即 `caller_tier < receiver_tier`；不满足时返回 `EIPC_TOPO`。

**本项目的具体实现差异。** 项目把启动期最小权限装配与运行期同步阻塞调用方向约束接在一起。当前真实装配为 `vfsd=110`；`xv6fsd`、`ext2d`、`fat32d`、`consoled=120`；`virtio_diskd`、`uartd=130`。由此形成 `vfsd → consoled → uartd` 和 `vfsd → 三个 fsd → virtio_diskd` 的同步调用方向。Tier 写一次并在 `fork` 时继承，避免普通进程通过重建层级绕过约束；需要自底向上传递的异步通知走独立的非阻塞路径（见图 2）。

**关键证据。** Tier 常量与分配规则见 [init.c](../src/user/srv/init.c#L43)，启动握手见 `spawn_service()`（同上 `:306`），子进程阻塞与能力注入见同名文件 `:342-390`，`kproc_set_tier()` 的写一次和 `BLOCKED_REPLY` 约束见 [proc.c](../src/kernel/core/proc.c#L592)。内核检查见 [ipc.c](../src/kernel/ipc/ipc.c#L542) 及发送路径 `:998`。代表性提交为 `3563e5a`（Tier 与 `EIPC_TOPO` 截断）、`ea01d04`（服务引导）、`0cdb524`（`fork_svc` 与 IRQ 授权解耦）。`ipctest` 的拓扑截断阶段和 `init.c` 的依赖检查构成对应的测试设计依据。

**已知限制。** Tier 是同步调用拓扑刻度，不是调度优先级，也不推导优先级继承或全局活性。无层级调用者不参与该检查；`sys_ipc_notify()` 明确绕过同步拓扑；`ipc_kcall_teardown()` 在确认进程已无能力后以受控例外代发退出通知。因此不能据此宣称系统对所有 IPC、中断和资源等待都不存在死锁。

### 2.4 无 IOMMU 条件下的设备授权与 DMA 生命周期管理

**解决的问题与约束。** 块驱动和串口驱动迁到用户态后，服务既能直接发起 MMIO 和 DMA，也可能在退出、执行新镜像或异常终止时留下仍指向已释放物理页的设备状态。项目没有采用 IOMMU，硬件不会替内核阻断越界 DMA，因此只能通过软件约束谁可以获得设备、哪些窗口可映射、何时允许释放 DMA 页，以及释放失败时如何避免物理页被复用。

**设计选择。** 设备所有权按可委托设备和进程划分，当前仅覆盖 `UART0`、`BLK0`，且由 `init` 分配给服务进程。IRQ 默认拒绝，绑定请求必须同时满足 IRQ 授权、可委托范围和接收端点当前 epoch；MMIO 映射受 HAL 提供的设备窗口白名单约束；块服务通过 `pmem_alloc()` 获取按页记录的固定 DMA 页，并由驱动以 scatter-gather 方式使用。不同释放路径需要区分：`kexit()` 先执行 `ipc_proc_clear_image()`、`ipc_proc_close_caps()`，再依次执行 `irq_proc_exit()`、`pmem_cleanup()`、`devmap_cleanup()`、`devmap_exit_cleanup()`，最后才调用 `proc_notify_exit()`；`exec()` 替换镜像时清理 IPC 镜像，并在切换页表后对旧页表调用 `pmem_cleanup()`、`devmap_cleanup()`，不在此路径调用 `irq_proc_exit()`；`sys_pmem_free()` 只释放当前进程中 `va` 与 `npages` 精确匹配的活动 pmem 映射，并扫描当前进程的 `p->pmem_maps[]` 统计其他有效槽位，不按设备号比较（`pmem_check_perm()` 只允许持有 `DEV_ID_BLK0` 所有权的进程分配，但 `struct pmem_map` 本身不含设备号字段）。仅当没有其他有效 pmem 映射时才调用 `hal_dev_quiesce_dma()`，且仅在 quiesce 返回成功时以 `do_free=1` 解除映射；存在其他有效 pmem 映射时跳过 quiesce，无法确认 quiesce 成功时也使用 `do_free=0`。`do_free=0` 下 `uvmunmap()` 仍清除 PTE 并使当前进程 TLB 失效，但不调用 `kfree()`，物理页从该进程映射中移除后不归还分配器，按源码注释作为隔离页保留。`pmem_cleanup()` 在进程仍持有任一 DMA 映射时调用 `hal_dev_quiesce_dma()`，确认设备静止后才归还物理页，无法确认则以 `do_free=0` 隔离页面。

**本项目的具体实现差异。** 重点不是单独实现“DMA quiesce”这一动作，而是把设备归属、IRQ 授权、MMIO 白名单、DMA 分配、进程退出和失败隔离串成由内核执行的生命周期。RISC-V 平台确认 VirtIO 设备并写 `status=0`、执行栅栏后回读；LoongArch 平台扫描 PCI ECAM 中厂商/设备号 `0x1af4:0x1042`，清除 Bus Master 位后执行栅栏和回读。`sys_pmem_free()` 在释放一个 pmem 映射前检查同一进程中是否仍有其他活动 pmem 映射；只要仍有其他活动映射，就不调用全局 `hal_dev_quiesce_dma()`，而是以 `do_free=0` 解除当前映射并保留物理页，避免为释放单个映射而停掉可能仍在使用的设备（见图 3）。

**关键证据。** 设备可委托范围与映射检查见 [devmap.c](../src/kernel/dev/devmap.c#L34)（`dev_delegatable()`）、`dev_authority_grant()`、`sys_dvmmap()`（同上 `:230`）；IRQ 可委托范围与授权见 [irq.c](../src/kernel/dev/irq.c#L59)、`irq_authority_grant()`（`:103`），默认拒绝对应 `proc_irq_authorized()`（`:164`），绑定见 `sys_irq_bind()`（`:319`），退出清理见 `irq_proc_exit()`（`:216`）；DMA 分配、释放与清理见 [pmem.c](../src/kernel/mm/pmem.c#L129)、`pmem_check_perm()`（`:69`）、`sys_pmem_free()`（`:197`）和 `pmem_cleanup()`（`:39`）；`pmem_map` 结构见 [proc.h](../src/kernel/include/proc.h#L160)，`uvmunmap()` 的 `do_free` 分支见 [uvm.c](../src/kernel/mm/uvm.c#L241)；`kexit()` 的清理顺序见 [proc.c](../src/kernel/core/proc.c#L675)，`exec()` 对旧页表的 PMEM/设备映射清理见 [exec.c](../src/kernel/core/exec.c#L396)。驱动侧映射、IRQ、固定 DMA 页和 scatter-gather 见 [virtio_diskd.c](../src/user/srv/virtio_diskd.c#L444)、`:852`、`:906` 和 [scatter-gather 描述符构建](../src/user/srv/virtio_diskd.c#L691-L740)。平台实现见 [riscv/hal.c](../src/kernel/arch/riscv/hal.c#L137) 和 [loongarch/hal.c](../src/kernel/arch/loongarch/hal.c#L223)。代表性提交包括 `1ce018e`（每设备所有权）、`8f43e13`（退出前 IRQ/DMA 清理）和 `8626637`（存在其他活动映射时不重置设备）。`svcrecovertest` 的驱动重启场景提供了部分测试设计；`constest` 则覆盖权限、边界、init 杀进程保护与并发写者，不包含驱动重启场景。`dvmmaptest`、`pmemtest` 只有源码与编译项，未注册到当前 microkernel 命令清单，不能作为当前注册覆盖。

**已知限制。** 没有 IOMMU 时，软件授权不能阻止已获授权设备或恶意硬件主动发出越界 DMA。`hal_dev_quiesce_dma()` 的确认只说明设备控制状态已停止或设备不存在，不能证明此前发出的磁盘请求全部完成、数据已经落盘或事务已经提交。隔离页避免的是释放后被复用导致的内存破坏，不等同于恢复设备侧未完成操作。

### 2.5 跨服务会话隔离与差异化故障恢复

**解决的问题与约束。** 服务故障并非一种统一状态：后端进程崩溃时，`vfsd` 中的挂载表和未崩溃文件系统的引用仍在；`vfsd` 自身崩溃时，其 FD 表、管道、工作目录和非根挂载表随进程内存一起消失。根卷又依赖 WAL 重放和孤儿 inode 回收，非根 ext2/FAT32 依赖脏位 fsck，块驱动和终端服务则主要涉及能力重新装配与资源授权。若把所有故障画成一条“自动恢复”路径，就会掩盖无法恢复的进程状态。

**设计选择。** `init` 作为固定服务监督者记录服务退出：`note_child_exit()` 匹配到退出的服务 pid 后调用 `notify_vfs_service_down()`，后者经 `notify_vfs()` 向 `vfsd` 发送通知，并对 `xv6fsd`、`ext2d`、`fat32d` 分别发送文件系统后端退出事件 `ROOT_DOWN`、`EXT2_DOWN`、`FAT32_DOWN`。`CONSOLE_RX`（源码宏名 `VFS_NOTIFY_CONSOLE_RX`）是 consoled 发给 vfsd 的异步通知，用于提示控制台输入状态变化或唤醒等待者；它不同于 uartd 发给 consoled 的 `CONSOLE_NOTIFY_UART_RX`：正常路径由 `consoled` 在输入状态变化或 UART 调用失联时经 `ipc_notify()` 通知 `vfsd`，`vfsd` 收到后调用 `pump_console_waiters()`；它不是与上述文件系统后端退出事件并列的通知（源码中 `init` 的 `SVC_UART`/`SVC_CONSOLE` 退出分支也复用同一通知位唤醒控制台等待者，但该位语义是输入/控制台唤醒事件）。恢复计数从 1 起：`recover_one_service()` 以 `svc_last_restart[id]` 记录上一次恢复尝试时刻，若已有计数且当前 `uptime()` 与它之差小于 50 tick，则 `svc_crash_streak[id]` 递增，否则重置为 1；随后更新 `svc_last_restart[id]`。计数大于 1 时先睡眠 `(计数-1)*2` tick 退避，计数超过 5 时关闭该服务的监管端点并直接返回，不再退避或启动服务（即连续间隔小于 50 tick 的第 6 次恢复尝试触发）。每次启动或重启先由 `spawn_service()` 完成一次性启动能力装配握手（提交 `boot_cli`、阻塞 `BLOCKED_REPLY`、父进程设置 Tier/设备/IRQ 并注入能力后回复），随后对应启动函数用临时 `CAP_W` 向服务发送该服务的 `PING` 并等待 `status=0`，成功后才记录新 pid；当 `vfsd` 存活且重启的是 `xv6fsd`、`ext2d` 或 `fat32d` 时，就绪后由 `init` 向 `vfsd` 发送对应 RESTART 通知。文件系统后端以 `init` 生成的 VFS 会话 badge 隔离新旧 `vfsd` 实例，更高 badge 的挂载请求拆除旧会话并回收孤儿；这里的 VFS 会话 badge 不是 `virtio_diskd` 使用的磁盘卷 badge。`vfsd` 对挂载使用 generation 判断引用有效性：后端崩溃时先把挂载标为 dead；恢复成功后才提交新根、推进代次并使旧 FD 失效；恢复失败则回滚新根、保持 dead。根卷由 `vfs_remount_root()` 重挂并迁移根 cwd 与活动子挂载骨架，活跃的非根 ext2/FAT32 挂载由 `vfs_recover_mount()` 经 skeleton plan 的构建与提交来决定哪些嵌套挂载点仍可保留。

**本项目的具体实现差异。** 恢复策略按“故障对象”和“状态持久性”区分。后端崩溃且 `vfsd` 存活时，能够通过磁盘结构重建的元数据和嵌套挂载骨架被重建；`vfsd` 崩溃时，仅根卷由新实例自动挂载，非根卷必须显式重新 `mount`，旧 FD、管道、工作目录和旧挂载表直接失效；块驱动、`uartd` 和 `consoled` 重启不改变 `vfsd` 的挂载 generation，也不等于文件系统恢复。由此，项目对可重建状态、必须失效状态和需要人工重新发起的状态给出不同边界，而不是宣称透明恢复所有请求（见图 4）。

**关键证据。** 监管常量、退避和通知见 [init.c](../src/user/srv/init.c#L64)、`notify_vfs()`（`:80`）、`notify_vfs_service_down()`（`:92`）、`note_child_exit()`（`:114`）、`recover_one_service()`（`:633`）；`CONSOLE_RX` 的发送与分发见 [consoled.c](../src/user/srv/consoled.c#L143) 和 [vfsd.c](../src/user/srv/vfsd.c#L744)；启动装配握手见 `spawn_service()`（`:306`），就绪 PING 见 `ping_service()`（`:257`）；会话校验与挂载替换见 [fs_server.c](../src/user/srv/fs_server.c#L114)、`:159` 和 `fs_abi.h` 的会话约定（[fs_abi.h](../src/abi/fs_abi.h#L30)）；挂载 dead、根骨架迁移、skeleton plan、根重挂和非根恢复见 [vfs_mount.c](../src/user/srv/vfs_mount.c#L72)、`:270`、`:92`、`:221`、`:414`、`:501`；WAL 与孤儿回收见 [xv6fsd.c](../src/user/srv/xv6fsd.c#L639) 和 [xv6fs_log.c](../src/user/srv/xv6fs_log.c#L159)；ext2 洁净检查与 fsck 见 [ext2d.c](../src/user/srv/ext2d.c#L1873)、`:1451`，FAT32 洁净标志与 fsck 见 [fat32d.c](../src/user/srv/fat32d.c#L412)、`:1876`、`:1517`。代表性提交包括 `06b2904`（`xv6fsd` 接受新 VFS 客户端重新挂载并重建会话）、`423d708`（根卷 generation）、`a7f8872`（ext2/FAT32 活动挂载恢复）、`04654eb`/`e6cf896`（ext2/FAT32 洁净与脏位标志）、`325d651`/`3502f0a`（ext2/FAT32 fsck）以及 `f31c52a`（挂载隔离与嵌套骨架保留）。测试设计上，`svcrecovertest` 覆盖六个后端/驱动服务、回滚、延迟 RESTART 和清理状态；`vfsrecovertest` 四次 kill `vfsd`；`vfsinflighttest` 与 `vfsfullwritetest` 覆盖阻塞读写；`fscktest` 分五阶段覆盖 ext2/FAT32 自愈。

**已知限制。** VFS 的 plan/commit 是内存挂载树与 dentry 骨架的计划和提交，不是磁盘事务；它不能替代后端的 WAL 或 fsck。新 `vfsd` 只自动挂载根卷，ext2/FAT32 非根卷测试中由新实例显式 `mount` 重建。恢复失败时挂载保持 dead，尚未完成的请求可能返回错误；系统不保证任意掉电、介质损坏或所有在途请求的结果。显式卸载后到达的延迟 RESTART 也不会重新创建挂载。

![图 2：端点 Capability、Memory Grant 与启动期能力装配](assets/advantage-ipc.svg)

*图 2：能力权限、调用期 Memory Grant 与一次性启动握手的职责分离。*

![图 3：设备授权与 DMA 生命周期](assets/advantage-dma.svg)

*图 3：无 IOMMU 条件下的设备/IRQ 授权、固定 DMA 页、退出静默与失败隔离。*

![图 4：跨服务故障恢复边界](assets/advantage-recovery.svg)

*图 4：后端崩溃与 `vfsd` 崩溃的区别，以及驱动/终端重启的不同恢复范围。*

## 3. 三项工程贡献

### 3.1 双架构、三类文件系统的用户态 I/O 服务栈落地

**工程目标与复杂性。** 把文件系统和驱动迁出内核，同时不破坏 xv6 原有进程与文件语义，需要同时解决双架构启动、服务间协议、三类磁盘结构、设备访问路径和原有测试兼容性。服务数量本身不是难点，难点在于让它们在同一套边界下长期协同工作。

**实际完成的工程内容。** 当前启动镜像包含 `init` 加七个常驻服务共八个 ELF。`vfsd` 统一管理 FD、管道、挂载表和路径解析；`xv6fsd`、`ext2d`、`fat32d` 各自维护独立 `bcache` 和后端状态，通过共享 `fs_abi` 的 15 类操作对话；`virtio_diskd` 同时支持 RISC-V 的 VirtIO-MMIO 与 LoongArch 的 PCI Modern 路径，并按每个文件系统后端持有的磁盘卷 badge（`BLK_VOL_XV6`/`BLK_VOL_EXT2`/`BLK_VOL_FAT32`）限制其可访问的磁盘区间；该磁盘卷 badge 与 `vfsd` 的 VFS 会话 badge 是不同端点上的两套标识。三类后端保留各自的恢复路径：`xv6fsd` 在挂载时执行 WAL 重放并回收孤儿 inode；`ext2d` 检查 `s_state` 的 `EXT2_VALID_FS`/`EXT2_ERROR_FS` 状态，不洁净时运行 fsck；`fat32d` 检查 FAT 中的 `FAT32_CLN_SHUT_BIT`/`FAT32_HRD_ERR_BIT` 洁净标志，不洁净时运行 fsck 并在 fsck 中更新 FSInfo 提示。它们没有被包装成统一的事务或恢复层。`consoled` 负责终端行规程，`uartd` 负责 UART 设备与 IRQ，两者职责分开；`init` 负责启动、依赖检查、能力装配和重启监管。同一套用户态服务代码面向两种指令架构，而原有 xv6 基线、公共 VFS、ext2、FAT32 和崩溃恢复测试目标仍保留在测试目录中。

**关键源码与提交。** 统一分发框架见 [fs_server.c](../src/user/srv/fs_server.c#L288)，共享操作与错误码见 [fs_abi.h](../src/abi/fs_abi.h#L85)、`:104`；三套私有缓存实例分别位于 [xv6fsd.c](../src/user/srv/xv6fsd.c#L50)、[ext2d.c](../src/user/srv/ext2d.c#L145) 和 [fat32d.c](../src/user/srv/fat32d.c#L139)；块驱动卷解析见 [virtio_diskd.c](../src/user/srv/virtio_diskd.c#L922)。代表性提交包括 `437be4e`、`ea01d04`、`c350c80`、`bb62c7b`、`a7f8872`。

**测试与静态门禁依据。** [check_repo.py](../.github/scripts/check_repo.py#L75) 检查内核残留符号和 ABI 纯度；[tests/README.md](../tests/README.md#L44) 和 [run_parallel.py](../tests/runner/run_parallel.py#L26) 把基线、公共 VFS、ext2、FAT32、语义、挂载生命周期、崩溃恢复和 microkernel 等套件组织为双架构目标。源码和脚本说明集成范围，不代表当前构建已通过。

**完成状态与证据限制。** 该贡献的源码和服务协议已合并到当前 `main`；本轮没有重新编译两种架构，也没有运行原 xv6 与公共 VFS 套件。因此只能确认工程结构和测试设计已存在，不能给出当前快照的全套兼容性通过结论。

### 3.2 可重复的故障注入与整栈恢复测试体系

**工程目标与复杂性。** 服务化系统的恢复语义很难靠一次手工 kill 验证：测试还要覆盖旧 FD、旧会话、嵌套挂载、磁盘孤儿、回滚、资源耗尽和不同延迟重启。若多个 QEMU 用例共用同一磁盘镜像，前一个用例留下的脏状态还会污染后一个用例，使故障复现失去意义。

**实际完成的工程内容。** `run_parallel.py` 统一构建双架构镜像，静态检查和并行执行测试，并为每个 QEMU 会话从主镜像复制独立临时 `fs.img`。测试程序在控制点直接 kill 服务进程：`svcrecovertest` 覆盖 `ext2d`、`fat32d`、`consoled`、`uartd`、`virtio_diskd`、`xv6fsd` 六类服务，并设计挂载失败回滚、skeleton 计划失败回滚、延迟 RESTART 和最终清理状态；`vfsrecovertest` 四次 kill `vfsd`，覆盖三类后端挂载、重复重启、孤儿回收和旧 FD 失效；`vfsinflighttest` 在管道阻塞读中 kill `vfsd`；`vfsfullwritetest` 在写满 `PIPESIZE` 后的阻塞写中 kill `vfsd`；`fscktest` 用五阶段覆盖清洁检查、ext2/FAT32 孤儿回收和脏位自动 fsck。

**关键源码与提交。** 用例和断言见 [svcrecovertest.c](../src/user/tests/svcrecovertest.c#L206)、[vfsrecovertest.c](../src/user/tests/vfsrecovertest.c#L112)、[vfsinflighttest.c](../src/user/tests/vfsinflighttest.c#L428)、[vfsfullwritetest.c](../src/user/tests/vfsfullwritetest.c#L441)、[fscktest.c](../src/user/tests/fscktest.c#L154)。磁盘隔离见 [run_parallel.py](../tests/runner/run_parallel.py#L523) 和 [run_qemu_case.py](../tests/runner/run_qemu_case.py#L108)；测试注册见 [microkernel/cmds.sh](../tests/microkernel/cmds.sh) 与 [fsck/cmds.sh](../tests/fsck/cmds.sh)。代表性提交包括 `1f07639`（逐会话磁盘隔离）、`6bdb931`、`172baf5`、`f31c52a` 和 `479f6e5`。

**测试与门禁依据。** 必须区分四层事实：测试程序有源码、测试被命令清单注册、运行脚本设置了预期字符串或计数、特定环境产生了真实日志。本轮只核实了前两层及脚本中的判定条件。`tests/microkernel/run.sh` 的 `--expect`、`--expect-count` 和 `--reject` 是测试预期，不是当前 PASS；历史日志也不属于当前 `80efa3c`。

**完成状态与证据限制。** 故障注入、隔离磁盘和恢复断言已形成可复用体系，但当前 HEAD 没有绑定版本的实跑结果。`dvmmaptest`、`pmemtest` 虽已编译，却未注册到 microkernel 命令清单；测试也未穷尽所有并发竞态、硬件损坏或任意掉电组合。

### 3.3 微内核约束下的双架构性能与存储路径优化

**工程目标与复杂性。** IPC 和用户态服务会增加跨进程调用与消息复制，若虚存、页表、执行加载和块缓存仍沿用教学内核的简单结构，额外开销可能抵消服务化收益。性能工作因此必须同时覆盖双架构虚存、进程创建/退出路径、用户态缓存和存储写回，而不能只优化某一个循环。

**实际完成的工程内容。** 已完成的内核侧实现包括：以原子操作维护 COW 页引用计数；在 RISC-V64 与 LoongArch64 上使用硬件 ASID 标记并按 CPU 惰性失效 TLB；把用户 I-cache 同步从每次用户返回改为按 CPU 惰性处理；精简 LoongArch 中断入口帧，仅保存调用者保存寄存器，省略被调用者保存寄存器（`$fp`、`$s0–$s8`），将中断帧由 256 字节缩减为 160 字节；在 `uvmalloc`、`uvmunmap`、`uvmcopy` 中批量处理 L0 页表叶项；把 `argv`/`envp` 字符串收集到 `strvec_arena` 页。用户态存储路径包括块缓存哈希索引，以及此前合入的延迟脏写回、连续 IPC 合并、WAL 连续写和 ext2/FAT32 延迟写回。这些工作分布在虚存、执行参数、缓存和存储写回等不同层次，不能合并归因为单一机制，也不能用历史 benchmark 推导当前快照的收益比例。

**关键源码与提交。** COW 引用计数见 [kalloc.c](../src/kernel/mm/kalloc.c#L44)；ASID 与惰性 I-cache 见 [uvm.c](../src/kernel/mm/uvm.c#L61)；L0 批处理见同文件 `uvmunmap`、`uvmalloc`、`uvmcopy`（`:241`、`:285`、`:355`)；执行参数区见 [sysproc.c](../src/kernel/core/sysproc.c#L186)；bcache 哈希链见 [bcache.c](../src/user/lib/bcache.c#L38)。代表性提交为 `93d97d7`、`1872198`、`c17cda9`、`af62da8`、`840d3ee`、`da78328`、`c9ecda5`，以及早期存储优化 `6fa1887`、`42f0693`、`413b844`、`4e0e225`。

**测试与测量依据。** 功能覆盖仍依赖 microkernel、fsck、crash 及并行回归目标；`docs/benchmark.md` 记录的是 `7f7be24` 时点、基线 `c4efc2f` 的历史测量。该报告写作后主干又合入多项性能提交和 LoongArch SMP 修复（如 `1ef8923`），所以报告中的“当前 main”表述已不能代表 `80efa3c`，其中数字只能作为历史测量引用。

**完成状态与证据限制。** 上述代码均已进入当前 `main`，但本轮没有执行编译、基准或回归；历史 benchmark 不是当前 HEAD 实测，不能据此宣布当前提升了多少比例，也不能把功能测试存在当作性能无回退证明。

## 4. 成熟技术、常规实现与本项目差异

下表只比较机制思路和本项目具体实现，不引用未经核实的其他操作系统结论。表中所列微内核、能力、WAL、fsck 等均是成熟技术，本项目的价值在于具体组合、边界约束和与双架构 xv6 的集成。

| 技术方向 | 成熟技术基础 | 本项目的具体实现差异 |
| :--- | :--- | :--- |
| 微内核服务化 | 将文件系统、驱动和系统服务放在独立进程，通过消息通信 | 基于 xv6 双架构基线拆分出 `init` 与七个常驻服务，把启动 ELF 内嵌为只读 initramfs，并用内核 IPC/ABI 纯洁性和 ELF 残留符号规则检查边界。 |
| Capability | 用不可伪造句柄表达对象访问权限，分离权限与对象 | 本项目的 `CAP_R`/`CAP_W`/`CAP_N`/`CAP_GRANT_R`/`CAP_GRANT_W` 是 IPC 端点权限位，每端点最多一个活动 `CAP_R`；`receiver_epoch` 是内核维护的端点接收者代次字段，不是权限位；VFS 会话 badge 是 `init` 随 `CAP_W` 传给文件系统后端的会话标识，磁盘卷 badge（`BLK_VOL_*`）由 `virtio_diskd` 解释为卷区间选择，二者均为独立的 badge 字段，不是 `CAP_*` 权限位；不把它包装成通用对象能力系统。 |
| IPC 数据传递 | 通过消息、共享内存或授权窗口传递参数与数据 | 同步调用使用调用期 Memory Grant，最多四个槽位，内核校验调用者的回复身份以及槽位、方向和长度边界后复制数据，服务端看不到调用者 VA；Capability Grant 与 Memory Grant 分离。 |
| DAG / Tier | 用依赖图或分层约束调用方向 | 把服务依赖落实为父进程在子进程 `BLOCKED_REPLY` 时写一次的 Tier，并在内核同步 IPC 路径执行 `EIPC_TOPO` 截断；异步通知保留独立语义。 |
| WAL / fsck | 日志重放、脏位检测与文件系统一致性修复 | xv6fs 在挂载中重放 WAL 并扫描孤儿 inode；ext2 使用 `s_state` 的洁净/错误位，不洁净时运行 fsck；FAT32 使用 FAT 表项中的洁净/硬错误标志，不洁净时运行 fsck 并更新 FSInfo 提示；它们与 VFS 挂载恢复及 VFS 会话 badge 联用。 |
| DMA quiesce | 在释放设备缓冲前停止设备或等待安全状态 | 将设备所有权、IRQ 授权、MMIO 白名单、固定 DMA 页、退出清理和 quiesce 失败页隔离串联；RISC-V 与 LoongArch 分别实现状态回读和 PCI Bus Master 清除。 |
| 服务监督 | 由监管进程检测退出并按策略重启 | `init` 按依赖启动；每次恢复尝试若距上次恢复尝试不足 50 tick 则连续计数加一，否则重置为 1；计数超过 5 时关闭监管端点并直接停止重启（不再退避或启动）；每次启动/重启先做能力装配握手，再等待对应服务的 PING；仅对指定文件系统后端向 `vfsd` 发送 DOWN/RESTART，不把所有服务重启等同于挂载恢复。 |
| generation / 会话 | 用版本号或租约区分对象实例 | VFS 挂载 generation 控制 FD/骨架引用有效性；`fs_server` 用单调 VFS 会话 badge 区分 `vfsd` 会话并处理更高 badge 的替换；磁盘卷 badge 则只用于 `virtio_diskd` 的区间隔离；旧代次请求和旧孤儿有明确清理路径。 |
| 双架构 HAL | 用硬件抽象层隔离平台差异 | 同一套用户态服务和 `fs_abi` 面向 RISC-V64 / LoongArch64；HAL 适配设备枚举、MMIO 窗口、DMA 静默和中断控制器操作；ASID、TLB 刷新与 I-cache fence 等虚存特性位于架构头文件和架构 VM 代码，由共享 `uvm.c` 调用，不归入 HAL。 |
| 性能优化 | 缓存、哈希、批处理和惰性失效等常见方法 | 在既有 xv6 双架构基线上组合原子 COW 计数、ASID、惰性 I-cache、L0 批处理、arena、bcache 哈希以及延迟写回/连续 IPC，针对的是本项目新增的服务化开销与存储路径。 |

## 5. 证据体系与已知限制

| 证据类型 | 可以证明什么 |
| :--- | :--- |
| 当前源码、ABI 和 Git 提交 | 机制已实现、实际代码位置、接口约束以及相关修改确实进入当前历史。 |
| 测试源码和运行脚本 | 设计了哪些故障场景、判定条件和资源清理步骤，不代表已经运行成功。 |
| 当前版本实际日志 | 特定架构、环境和提交上真实执行过的结果；本次研究没有采集当前快照日志。 |
| 历史 benchmark | 特定历史版本、QEMU 参数和宿主机上的测量结果，不能直接外推到当前 HEAD。 |

本次研究只进行了文件和 Git 对象读取，没有执行构建、静态检查或 QEMU，也没有在当前 `80efa3c` 上运行任何测试。因此本文没有当前 HEAD 的实跑运行结果；所有“测试覆盖”均指测试设计和注册证据。主要限制如下：

- 测试脚本中的预期字符串、计数器和拒绝规则不是 PASS；历史分支或非干净工作区日志不能证明当前 `main`。
- `dvmmaptest`、`pmemtest` 只有源码和编译项，未注册到当前 microkernel 测试命令，不能计入已注册覆盖。
- 无 IOMMU 时不能阻止已授权设备或恶意硬件越界 DMA；DMA quiesce 只确认设备静止或缺席，不证明在途 I/O 完成、数据落盘或事务提交。
- VFS 的 skeleton plan/commit 是内存挂载骨架的计划与提交，不是磁盘事务；`vfsd` 重启只自动挂载根卷，旧 FD、pipe、cwd 和非根挂载表不会透明恢复。
- Tier 只约束同步调用路径，`notify` 和受控 teardown 有明确例外，不提供全局死锁自由保证；本文也未提供形式化验证结果。
- 静态符号和 ABI 检查不能证明不存在间接耦合；`docs/benchmark.md` 是历史测量，不是当前 HEAD 实测。

## 6. 总结

本项目的可辩护价值，在于把微内核职责边界、IPC 权限和实例生命周期、服务启动约束、硬件资源生命周期以及跨服务差异化恢复，落实为可检查的源码机制和测试设计。五项核心设计特点共同回答“边界在哪里、权限如何生效、故障后什么保留什么失效”；三项工程贡献则说明这些设计已在双架构、三类文件系统以及成体系的测试组织与故障注入设计中完成集成。

项目不声称重新发明微内核、能力或文件系统修复技术，也不声称所有性能、测试和安全目标都已完全验证。当前可以确认的是：相关机制已进入完成状态的 `main` 实现，关键边界有明确源码依据，恢复与故障场景有成体系的测试设计；当前尚不能确认的是当前快照的实跑通过率、任意硬件故障下的数据恢复能力，以及本文未提供形式化验证结果的安全或活性性质。这样的区分本身就是工程表达的一部分，也界定了后续评审和验证应当检查的范围。
