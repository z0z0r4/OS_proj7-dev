# xv6 双架构微内核架构说明

本文档记录面向 **RISC-V 64** 与 **LoongArch64** 双架构、支持 **xv6fs（含 WAL） / ext2 / FAT32** 的 xv6 纯机制微内核总体架构、已落地的核心机制（含硬件级 DMA 静默隔离与 `/boot/init` 运行期服务监管自愈），以及后续可选增强方向。具体数据结构、操作码与实现细节以源码为准，本文档仅约束架构边界与演进方向。

---

## 一、核心设计原则

1. **纯机制微内核**：内核只保留进程调度、虚存与保护、陷阱与中断路由、纯 IPC 传输与能力授权、受控设备资源映射（MMIO / 固定 DMA 物理页与硬件静默）以及抽象自举装载机制；文件系统、VFS、块缓存与常规外设驱动的策略和状态全部运行在用户态独立地址空间中。内核严禁耦合任何文件系统、块设备或终端业务语义，也不硬编码业务端点。
2. **原语正交、语义纯粹**：不同职责拆分为独立系统调用与独立消息结构，不复用字段或魔数哨兵表达多种含义，避免把本可解耦的机制绑死在一起。
3. **用户态直连服务，拒绝扭曲的内核代理层**：POSIX 文件描述符、管道、终端、目录命名空间与挂载管理调用全部由用户态 `ulib` 通过 IPC 直连用户态 `vfsd`，内核不保留 `ofile`、VFS 或路径转发系统调用。
4. **单默认启动路径与严格无环拓扑**：始终保持一条默认构建/启动路径；所有常驻服务组成严格单向依赖有向无环图（DAG），按最小权限持有端点能力并在双架构持续回归验证。

---

## 二、总体分层与当前拓扑

当前系统已完成 **单根监管进程引导（内核仅装载 PID 1 `init`，8 个核心服务 CPIO 归档完全迁入 `init` 用户态冷启动装载）、双架构 COW、能力化纯 IPC（含 `CAP_N` 正交异步通知、`CAP_GRANT_R/W` 分权、随调用内存授权、`FROZEN` 预启动具名能力注入 `ipc_cap_grant`、合并 `ipc_reply_recv` 循环与非阻塞 `ipc_acall` / `ipc_areap`）、统一每进程特权描述符（`struct proc_priv`：64 位 `syscall_mask` 系统调用入口门控 + `irq_mask` + `dev_mask`，经 `init` `proc_set_priv` 预启动一次性独占委派）门控的中断路由、用户态 MMIO 映射与固定物理内存（`pmem`）及双架构确定性硬件 DMA 静默、独立用户态进程管理服务（`procd`，含进程树、`fork` / `proc_fork_cfg`、`wait`、`kill`、`findpid` 与基于 Linux `point_of_no_return` 原地重置语义的流式 ELF64 装载）、全功能用户态 `vfsd`（FD / 管道 / 挂载表 / 树形 `dcache` 与 `vnode` 缓存 / 命名空间）、串口/终端分层（`uartd` 中断驱动收发 + `consoled` 行规程）、无缓存 VirtIO 块驱动（`virtio_diskd`）、三大独立文件系统服务（`xv6fsd` / `ext2d` / `fat32d` + 用户态 `bcache` 库），以及 `init` 运行期常驻服务监管、崩溃退避自愈与非根卷事务式自动恢复**。内核中所有文件系统、块缓存、VFS、常规驱动、CPIO 引导归档解析、`exec.c` 以及向用户态发起的逆向同步回调（`proc_hook`、`exec_bind` 与 `ipc_kcall*`）已彻底清零，并通过 `check_repo.py` 全部 9 类内核 ELF 禁用符号门禁校验与双架构 `microkernel` 自动化回归套件。

```mermaid
flowchart TB
    subgraph Apps["用户态应用层 (ulib 将进程管理直连 procd、FD/命名空间/挂载直连 vfsd)"]
        INIT["init (PID 1，防 kill 保护，内嵌 8 服务 CPIO)\n端点保活监管 / proc_create 冷任务 ELF64 装载与 proc_set_priv 最小权限注入\n常驻 wait 监测服务崩溃重启与退避熔断 / 拉起 sh"]
        USER["sh / mount / umount / fsck / usertests / fscktest / svcrecovertest / vfsrecovertest 等"]
    end

    subgraph Services["用户态常驻服务层 (NPROC_SVC 预留槽位，严格单向 DAG)"]
        PROCD["procd (tier=105，防 kill 用户态 TCB)\n进程表与父子树 / fork+proc_fork_cfg 原子 FROZEN 装配\nwait / kill / findpid / 流式 ELF64 point_of_no_return 装载"]
        VFSD["vfsd (tier=110，零 procd 能力)\n每进程 FD 表与 cwd / 打开文件表 / 内存管道\n挂载表 (mtable) / 树形 dcache 与 vnode 缓存 / VFS_OP_PM_* 协同"]
        CONS["consoled (tier=120，零硬件特权)\n终端行规程 (回显 / 退格 / ^U / ^D / ^P)"]
        UART["uartd (tier=130，独占 UART0 硬件)\n16550A MMIO (dvmmap) + RX/TX 中断驱动与 4 KiB TX 环形缓冲"]
        XV6FS["xv6fsd (tier=120)\n用户态 WAL 重做日志 + 私有 bcache + VFS 重启重挂载回收"]
        EXT2["ext2d (tier=120)\n独立 ext2 服务 + s_state 脏位自愈 / FS_OP_FSCK + 私有 bcache"]
        FAT32["fat32d (tier=120)\n独立 FAT32 (含 VFAT LFN) 服务 + FAT[1] 脏位自愈 / FS_OP_FSCK + 私有 bcache"]
        BLK["virtio_diskd (tier=130，无缓存纯块 I/O 驱动)\nVirtIO-MMIO / VirtIO-PCI (devinfo + dvmmap)\n固定 DMA 页 (pmem_alloc) + VIRTIO0_IRQ + Badge 分区隔离"]
    end

    subgraph Kernel["xv6 纯机制微内核 (TCB — RISC-V Sv39 / LoongArch64 4级页表，零向上 RPC 回调)"]
        K_PROC["任务调度 / 共享 uvm.c 与 COW / NPROC_SVC 服务槽位 / init+procd 防杀\n每进程 proc_priv (64位 syscall_mask 入口门控 + proc_set_priv 独占委派) 与零分配 dead_queue (pm_bind + proc_reap)\n显式正交任务控制 (proc_create / proc_resume / proc_abort / proc_kill / proc_set_tier) 与装载原语 (proc_vm_*)"]
        K_IPC["纯 IPC 引擎 (Endpoint + Capability + Badge + Call-Scoped Grant\nEIPC_TOPO 拓扑截断 / ipc_cap_grant / ipc_reply_recv / ipc_acall+ipc_areap)"]
        K_DEV["默认拒绝 IRQ 路由与独占授权 (irq.c: proc_priv::irq_mask 门控 UART0_IRQ / VIRTIO0_IRQ)\n单设备独占授权 (proc_priv::dev_mask) 门控 MMIO (dvmmap) + 固定 DMA 页 (pmem) 与硬件 DMA 静默"]
        K_BOOT["单根进程自举 (userinit 装载唯一 PID 1 init ELF) + 无锁轮询 early_uart (早期打印与 panic)"]
    end

    USER -->|"CAP_NAME_PROCD"| PROCD
    USER -->|"CAP_NAME_VFSD"| VFSD
    PROCD -->|"非阻塞 ipc_acall (VFS_BADGE_PM)"| VFSD
    PROCD -->|"fork_frozen / proc_* / ipc_cap_grant"| K_PROC
    K_PROC -.->|"非阻塞 PM_NOTIFY_EXIT"| PROCD
    VFSD -->|"同步 ipc_call"| CONS
    CONS -.->|"异步 ipc_notify (CAP_N)"| VFSD
    VFSD -->|"统一 fs_abi (nlookup 契约)"| XV6FS
    VFSD -->|"统一 fs_abi (nlookup 契约)"| EXT2
    VFSD -->|"统一 fs_abi (nlookup 契约)"| FAT32
    CONS -->|"同步 ipc_call"| UART
    UART -.->|"异步 ipc_notify (CAP_N)"| CONS
    XV6FS -->|"BLK_VOL_XV6"| BLK
    EXT2 -->|"BLK_VOL_EXT2"| BLK
    FAT32 -->|"BLK_VOL_FAT32"| BLK
    UART -->|"dvmmap / irq_*"| K_DEV
    BLK -->|"dvmmap / pmem_alloc / irq_*"| K_DEV
```

- **严格单向依赖（DAG）与零向上内核回调（`EIPC_TOPO`）**：全系统形成严格无环偏序 `init / 用户应用 (tier 0..99) -> procd (tier 105) -> vfsd (tier 110) -> {consoled, xv6fsd, ext2d, fat32d} (tier 120) -> {uartd, virtio_diskd} (tier 130) -> Kernel (TCB)`。上层服务向下层发起 IPC（其中 `procd -> vfsd` 全程采用非阻塞 `ipc_acall` / `ipc_areap` 投递盖有不可伪造 `VFS_BADGE_PM` 的 `VFS_OP_PM_*` 消息，永不阻塞于磁盘或 `vfsd`；`vfsd` 对 `procd` 零能力持有、零反向回调），下层及内核向上层**仅投递非阻塞异步通知位图**（`CAP_N` `ipc_notify` 与内核 `dead_queue` 的 `PM_NOTIFY_EXIT`）；同时 `SYS_exit` 保持直接向下陷入内核（统一主动 `exit()` 与异常页错误 `kexit(-1)` 收尾路径，使 `tier 110..130` 服务退出时无需向上调用 `procd`）。拓扑层级唯一绑定在 `struct proc::topo_tier` 上并实行**预启动一次性写入锁定（Write-Once）与高低权限域硬隔离**：`0`（`PROC_TIER_FREE`）为未分层进程，`[1..99]`（`PROC_TIER_USER_MAX`）仅允许经 `procd` `proc_fork_cfg` 在子进程 `FROZEN` 预启动阶段一次性锁定，`[100..255]`（`PROC_TIER_SVC_MIN..PROC_TIER_MAX`）严格仅允许 `initproc`（PID 1）对预启动服务子进程（`CREATED` / `FROZEN`）一次性锁定（运行期禁止自定级或改级，从出生起保证 `child->tier >= parent->tier` 恒成立，彻底杜绝运行期自抬层级引发的逆向 `wait()` 环路）；任何 `caller->topo_tier >= ep->receiver->topo_tier` 的逆向/同层阻塞或异步调用 IPC 一律以 `EIPC_TOPO` 快速截断。
- **最小权限能力装配、64 位 `syscall_mask` 入口门控与监管端点保活**：`/boot/init` 通过 `ipc_ep_create()` 私自保留 8 个纯控制面监管端点句柄（`CAP_GRANT_R | CAP_GRANT_W`，既不持 `CAP_R`，也不常驻持数据面 `CAP_W` / `CAP_N`），在服务崩溃时令 `ep->receiver` 立即清空返回 `EIPC_DEAD`，同时在零客户端窗口保持服务端点存活。内核将全部 44 个系统调用紧凑收敛至 `1..44` 并在 `syscall()` 分发入口统一按 `p->priv.syscall_mask` 执行 O(1) 位掩码门控（特权永远不跨 `fork_frozen` 继承，`SYSCALL_MASK_ROOT` / `proc_set_priv` 严格仅 `initproc` 持有且不可委派）：跨进程任务控制与装载原语（`SYSCALL_MASK_TASK`：`proc_create`、`fork_frozen`、`proc_resume`、`proc_abort`、`proc_kill`、`proc_set_tier`、`ipc_cap_grant`、`proc_vm_*`）仅 `initproc` 与 `procd` 持有，`dead_queue` 收割原语（`SYSCALL_MASK_PM`：`pm_bind`、`proc_reap`）仅 `procd` 独占持有，硬件 IRQ / MMIO / DMA 原语仅由对应驱动按需持有；普通非特权进程与纯软件服务（`consoled`、`*fsd`、`vfsd`）仅持有 `SYSCALL_MASK_BASE`（`sbrk`、`exit`、`getpid`、`pause`、`uptime` 与纯端点 IPC；进程目录与层级查询统一经 `procd` `PM_OP_PROCLIST` / `proclist()` 获取），其 `fork()` 与自定义能力派生创建 `proc_fork_cfg()` 统一由 `procd` 在服务端原子完成 `FROZEN` 克隆、定级、从调用方 `rcvid` 派生能力、`VFS_OP_PM_FORK` 与 `proc_resume`；普通用户进程跨 `fork()` 天然只继承连接 `procd`（`CAP_NAME_PROCD`）与 `vfsd`（`CAP_NAME_VFSD`）的纯发送能力。

---

## 三、已落地核心机制与关键取舍

### 1. 单根进程自举、`init` 用户态冷服务装载与 `procd` 流式 `point_of_no_return` ELF64 装载
- **内核零 CPIO / 零 `exec.c` 与 `init` 用户态冷任务装载**：内核彻底移除 `initramfs.c`、`exec.c` 与 `SYS_exec_boot`，仅嵌入唯一根监管进程 `init`（PID 1）并在 `userinit()` 直接完成初始装入；其余 8 个常驻服务（`procd`、`uartd`、`consoled`、`virtio_diskd`、`xv6fsd`、`ext2d`、`fat32d`、`vfsd`）统一打包为标准 SVR4 `cpio (newc)` 归档嵌入 **`init` 自身用户态 `.rodata`**，由 `init` 在用户态通过 `proc_create()` 创建空 `CREATED` 服务任务（内核按 `caller == initproc` 自动从预留服务池 `[0, NPROC_SVC)` 分配，零父进程 COW 页复制），直接复用 `proc_vm_alloc` / `proc_vm_write` / `proc_set_priv` / `proc_resume(pid, &commit)` 完成服务冷启动与崩溃重启。
- **用户态流式 ELF64 装载与原地虚存重置（`procd.c` + `src/abi/pm_abi.h`）**：普通磁盘程序 `exec` / `execve` 完全迁出内核：`ulib` 在调用方用户态校验 `argv` / `envp` 栈布局上限并序列化（`<= 512 B` 走零分配栈快路径以保障零空闲页 `execout` 进展，`> 512 B` 按需临时 `sbrk` 并在失败时退回），连同 `path` 经 `PM_OP_EXEC` 内存授权提交给 `procd`。`procd` 以 `VFS_BADGE_PM` 异步调用 `vfsd`（`VFS_OP_PM_EXEC_OPEN` 返回精确文件大小，首块 `8 KiB` `VFS_OP_PM_EXEC_READ` 一次性覆盖绝大多数小工具 ELF 头、程序头表与代码段），在跨越不可逆分界线（`point_of_no_return`）前完整校验 ELF64 头、`PT_LOAD` 段对齐/边界/文件截断与入口点（任一步失败直接返回 `-1`，原进程毫发无损）；校验通过后调用 `proc_vm_reset(rcvid)` **原地清空并回收目标任务旧用户页表及低半区页表子树**（零游离 `VSpace` 暂存池、峰值内存从双份镜像降至单份新镜像），再按 `8 KiB` 分块（完整支持后端短读续传）经统一的受控任务装载接口 `proc_vm_alloc(pid, ...)` / `proc_vm_write(pid, ...)` 写入段数据与双架构 16 字节对齐初始用户栈，最后以 `proc_resume(pid, &commit)` 原子提交 `trapframe` 唤醒目标进程（不可逆点之后若遇极端 OOM 或磁盘读错则关句柄并调 `proc_abort(pid)` 终结目标任务；`proc_vm_alloc` / `proc_vm_write` 面向 `CREATED` 冷创建任务与 `EXEC_WIP` 重装任务，`proc_resume` / `proc_abort` 统一覆盖 `CREATED` / `FROZEN` / `EXEC_WIP` 状态）。

### 2. 纯内核 IPC、能力授权与数据面传输
- **Endpoint + Capability 正交分权与唯一接收权模型**：进程通过私有能力表（`ipc_cap`）持有端点权限（数据面 `CAP_R` / `CAP_W` / `CAP_N` 与控制面 `CAP_GRANT_R` / `CAP_GRANT_W`）及不可伪造的 `badge`：
  - **架构红线：CAP 严格仅代表 IPC Endpoint 通信权限**：`ipc_cap` / `CAP_*` 只表达对 IPC Endpoint 的通信与派生权限，**绝不扩展为通用内核对象能力**（严禁向能力表引入 `CAP_TASK`、`CAP_VSPACE`、`CAP_IRQ`、`CAP_DEV` 等非端点对象类型）；系统调用范围、硬件中断、设备资源与进程管理权限等非 IPC 内核授权统一由正交的每进程特权描述符 `struct proc_priv`（`syscall_mask` + `irq_mask` + `dev_mask`）配合全局独占位图（`claimed_pm` / `claimed_irqs` / `claimed_devs`）管理，仅在需要异步事件投递时绑定普通端点的 `CAP_R`；
  - **纯控制面工厂、`CAP_GRANT_W` 端口保活与唯一 `CAP_R`**：端点按权限位统一维护每权引用计数 `ep->cap_refs[NCAP_RIGHTS]`，`ipc_ep_create()` 返回纯控制面句柄 `CAP_GRANT_R | CAP_GRANT_W`（计入 `ep->refcnt` 及 `cap_refs[CAP_BIT_GRANT_R]` / `cap_refs[CAP_BIT_GRANT_W]`，不占用接收者 `CAP_R`、数据面 `CAP_W` / `CAP_N` 或代次级内核源计数 `ksources_refs`）；接收端无生产者 `EIPC_DEAD` 严格门控在 `!ep_has_potential_producers_locked(ep)`（即 `cap_refs[CAP_BIT_W] == 0 && cap_refs[CAP_BIT_N] == 0 && cap_refs[CAP_BIT_GRANT_W] == 0 && ksources_refs == 0`：只要任一监管者或动态 Broker 仍持有 `CAP_GRANT_W` 可签发未来 `CAP_W` / `CAP_N`，常驻服务即可跨越零客户端窗口持续阻塞监听；一旦所有 `CAP_W` / `CAP_N`、`CAP_GRANT_W` 与内核源全部归零，立即以管道式 EOF 返回/唤醒 `EIPC_DEAD`；而发送端 `do_ipc_send()` 即使在 `cap_refs[CAP_BIT_GRANT_R] > 0` 时仍对 `ep->receiver == 0` 立即返回 `EIPC_DEAD` 以保持有状态服务崩溃隔离）；每个端点全系统同一时刻最多只允许存在 **1 个** `CAP_R`（绑定唯一 `ep->receiver` 与全局单调递增的 `ep->receiver_epoch`，有剩余 `CAP_R` 时重复签发返回 `EIPC_BUSY`），在唯一 `CAP_R` 关闭或接收进程执行 `kexec()` 切换镜像时立即清空/推进 `receiver_epoch`、归零代次级 `ksources_refs`、清理旧 `BLOCKED_REPLY` 与定向 `ipc_kcall` 并解绑硬件中断路由（`proc_hook` 与 `exec_bind` 无需跨层回调、凭 `EIPC_DEAD` / `!ipc_ep_epoch_alive` 被动回收），彻底杜绝跨服务重启的 ABA 串台；
  - **数据面正交与 Badge 单调性**：`CAP_W` 对应同步阻塞发送/调用，`CAP_N` 仅允许非阻塞 `ipc_notify`（分别独立计入 `cap_refs[CAP_BIT_W]` 与 `cap_refs[CAP_BIT_N]`，下层向上层仅持 `CAP_N` 物理杜绝上行同步阻塞成环）；`CAP_R` 与 `CAP_GRANT_R` 强制 `badge == 0`，仅 `badge == 0` 的 `CAP_GRANT_W` 可盖上新身份戳，已带非零 `badge` 的句柄严禁改戳；
  - **`fork()` 最小权限继承、每进程私有具名能力检索与 `FROZEN` 预启动 `ipc_cap_grant` 注入**：每进程私有能力表槽位支持可选的进程局部唯一字符串标签（`ipc_cap_set_name` / `ipc_cap_get_name` / `ipc_cap_find`，内核仅做纯字符串匹配而不解释任何业务名称，亦不设全局服务端点表）；`fork()` 仅复制纯数据面发送/通知能力（`CAP_W` / `CAP_N` 及其槽位标签，且跨 `exec` / `execve` 原样保留）并继承父进程当前 `topo_tier`（`topo_tier` 一旦非零终生不可修改，且系统服务段 `100..255` 仅允许 `init` 一次性设定），`CAP_R` 与 `CAP_GRANT_R` / `CAP_GRANT_W` 一律不跨 `fork()` 继承；父进程配置子进程专属能力与拓扑层级统一在 `fork_frozen()` 产出的 `FROZEN` 初生未调度阶段完成（`ipc_cap_grant` 直接向 `FROZEN` 子进程派生注入具名或匿名槽位，配合 `proc_resume` 激活，严禁对已运行进程远程注入能力或篡改 `topo_tier`），`init` 与全部常驻服务、`ulib` 均通过进程局部能力名解耦槽位编号与位置化 `argv` 参数。
- **消息分离、无限制延迟应答、单线程异步调用（`AsyncCall`）与循环合并**：请求与应答拆分为独立固定宽度结构（无字段语义重载）；单线程事件驱动服务（`vfsd`、`consoled`、`*fsd`、`virtio_diskd`）借助基于 `rcvid` 的延迟应答支持任意并发调用方的乱序应答，并通过共享头文件 `src/user/lib/ipc_loop.h` 将应答与下次接收合并为单次 `ipc_reply_recv` 陷入。内核进一步提供零 `kalloc` 静态槽池的非阻塞异步 RPC 原语 `ipc_acall` / `ipc_areap`（`NIPC_ASYNC = 128`、`NIPC_ASYNC_PER_PROC = 16`，统一 `bit 0` 区分同步/异步 `rcvid`，被调服务完全透明；完成项挂入 `reply_cap` 队列并置位 `IPC_NOTIFY_ASYNC` 电平重装通知，在 `exec`/`exit` 与 `ipc_close(reply_cap)` 时排空 `grant_in_use`，并在服务端崩溃时 1:1 投递 `EIPC_DEAD` 完成项；配合每进程 `proc::mm_lock` 保障并发跨地址空间授权拷贝安全）。
- **数据面策略（明确不采用 `ipc_forward`）**：
  - 小标量与元数据结果直接走应答内联词返回；
  - 变长缓冲区采用**随调用多槽内存授权（`ipc_call_grant` + `ipc_grant_copy`）**，仅在直接调用对之间当次有效且不暴露调用方原始虚地址，由内核共享用户虚存模块 `src/kernel/mm/uvm.c` 结合 `vmfault_proc` / COW 跨页表直接搬运（支持直接拷入/拷出驱动 `pmem_alloc` 物理页，零额外弹跳拷贝），拒绝 `DEV_MMIO_BASE+` 越界访问，并通过页表钉住防护并发 `kill` 悬空；
  - 明确放弃跨服务尾调用转发 `ipc_forward`，保证上层服务始终掌握真实返回字节数、文件偏移推进与挂载引用生命周期。

### 3. 全用户态 VFS、命名空间与进程生命周期协同
- **无内核 FD / VFS 路线**：彻底移除内核 `p->ofile[]`、`file.c`、`pipe.c`、`vfs.c`、`vnode.c`、`sysfile.c`、`sleeplock.c`、过渡桥接层 `kfs_tmp.c` 及全部 15 个文件/管道/目录/挂载相关系统调用；由 `ulib` 通过 `src/abi/vfs_abi.h` 直连 `vfsd`（`ulib` 的 `gets()` 缓存标准输入设备类型以减少冗余 IPC）。
- **`vfsd` 全状态托管、树形 `dcache` 与单线程异步解耦**：`vfsd` 统一维护每进程 FD 表与 `cwd`、全局打开文件表、内存管道、挂载表（`mtable`，含跨挂载点 `..` 穿越、繁忙检测、禁止重叠遮蔽子挂载与挂载点防 `unlink`）、树形目录项缓存（`vfs_dcache.c`）以及 `vnode` 缓存；所有 `handle_*` 路径统一通过返回值状态与 `VFS_DEFERRED` 协作驱动延迟应答，并通过独立异步状态机模块 `vfs_async.c` 将后端文件读写（`VFS_OP_READ` / `VFS_OP_WRITE` / `VFS_OP_GETDENTS`）、`VFS_OP_PM_EXEC_READ`、`VFS_OP_FSTAT`、`VFS_OP_MOUNT` / `VFS_OP_UMOUNT` 与离线 `VFS_OP_FSCK` 基于 `ipc_acall` / `ipc_areap` 解耦，在常规文件部分写入时准确保留已写字节数，通过每打开文件 `io_busy`、每 `vnode` `write_busy` / `io_inflight` 与每卷 `fsck_busy` / `MOUNTING` 保证共享 FD 顺序与卷生命周期安全，同时避免慢卷或全盘 `fsck` 阻塞其他挂载卷、内存管道、控制台及 `procd` 进程生命周期协同。
- **单向无环生命周期协同与 PID 复用防线**：内核在 IPC 请求中自动盖戳不可伪造的 `sender_pid` 与 `badge`；`init` 仅为 `procd` 注入盖有 `VFS_BADGE_PM` 身份戳的 `vfsd` 发送能力，`vfsd` 严格凭 `req.badge == VFS_BADGE_PM` 门控 `VFS_OP_PM_FORK`、`VFS_OP_PM_EXIT` 与 `VFS_OP_PM_EXEC_*`（同时拒绝 `VFS_BADGE_PM` 调用普通客户端 `VFS_OP_*`，普通客户端无戳句柄调用 `VFS_OP_PM_*` 一律拒绝）。进程退出时，内核 `kexit()` 当场释放全部能力、硬件授权与用户物理页，将零页占用的 `ZOMBIE` 槽位挂入静态 `dead_queue` 并向 `procd` 投递非阻塞 `PM_NOTIFY_EXIT`；`procd` 经 `proc_reap` 一步收割退出事件并立即归还内核 `proc` 槽位（配合 31 位单调递增 PID 与 `procd` 存活表冲突守卫防复用串台），随后对普通用户进程异步投递 `VFS_OP_PM_EXIT`（常驻服务跳过 VFS 清理，零 `vfsd` 依赖），严格待 `vfsd` 释放 FD / 管道 / `cwd` 完毕后才置为 `PM_P_ZOMBIE` 并唤醒父进程 `wait()`。

### 4. 三大独立文件系统服务与私有 `bcache` 库
- **三进程故障隔离、异步流水线 `bcache` 与非阻塞 `fs_server`**：`xv6fs`、`ext2`、`FAT32` 分别运行在独立的非特权服务进程 `xv6fsd`、`ext2d`、`fat32d` 中，各自静态链接同一份用户态 LRU 块缓存库（`src/user/lib/bcache.c`），运行时地址空间与缓存实例完全隔离，不设全局共享 `bcache` 服务瓶颈；`bcache` 与 `xv6fs_log.c` 基于 `ipc_acall` / `ipc_areap` 在 `bcache_flush()`、`bcache_write_contig()`、`bcache_write_runs()` 与 WAL 同阶段内并发流水线提交最多 `BCACHE_PIPE_SLOTS = 8` 批块写请求以喂满 `virtio_diskd` 队列（严格保留 WAL 四阶段屏障顺序），同时支持 `B_READING` 去重、前瞻预取与临时 `B_ERROR` 状态，配合 `fs_server` 的 `FS_ERR_AGAIN` 延迟应答表与写屏障队列，使冷盘 `FS_OP_READ` / `FS_OP_LOOKUP` 异步推进而不阻塞缓存命中请求、`FS_OP_STAT` 或 `FS_OP_PING`。
- **统一后端协议与精确 `nlookup` 契约（`src/abi/fs_abi.h` + `fs_server`）**：`vfsd` 与三套后端通过统一的 15 个 `FS_OP_*` 操作码通信（由共享框架 `src/user/srv/fs_server.c` 统一完成会话 `badge` 门控、`BLK_OP_INFO` 几何/分区校验与消息编解码）；采用类 FUSE 的精确 `nlookup` 引用计数模型（`FS_OP_MOUNT` / `LOOKUP` / `CREATE` / `MKNOD` 递增后端 `vfs_refs`，`vfsd` 淘汰 `vnode` 时批量发送 `FS_OP_FORGET(inum, nlookup)`），既严格保留 POSIX “打开后 `unlink` 仍可读写、最后关闭后再回收磁盘块”与孤儿回收语义，又避免了每次路径查找引发分布式引用计数抖动。
- **非日志卷（`ext2` / `FAT32`）脏位挂载自愈与离线 `VFS_OP_FSCK -> FS_OP_FSCK` 修复**：`ext2d` 维护标准超级块 `s_state`（`EXT2_VALID_FS` / `EXT2_ERROR_FS`）与完整 32 字节块组描述符 `bg_used_dirs_count`，`fat32d` 维护 `FAT[1]` 洁净/硬件错误位（`ClnShutBit` / `HrdErrBit`）与 `FSInfo` 空闲簇提示。洁净卷挂载时仅以 O(1) 开销清除洁净位并落盘、正常 `umount` 时恢复洁净位；一旦运行期发生元数据写错误进入 `faulted` 只读熔断态，或守护进程崩溃导致“打开后 `unlink`”的孤儿 inode/数据块/FAT 簇链遗留磁盘，`umount` 绝不伪造洁净位（保持脏/错误标记），下次 `mount` 自动触发（或未挂载状态下通过用户态 `/fsck` 发起 `VFS_OP_FSCK -> FS_OP_FSCK`，已挂载卷在 `vfsd` `mtable` 与 `fs_server` 双重拦截）单块组 `ext2_fsck_volume()` 与簇链 `fat32_fsck_volume()` 完成目录连通性、VFAT LFN 链、零长度文件簇归零、位图/摘要计数及 `FAT0 -> FAT1` 镜像一致性自愈（由 `fsck` 套件与 `fscktest` 验证）。
- **基于能力 `badge` 的跨 `vfsd` 重启会话重建与孤儿回收**：`init` 每次启动或重启 `vfsd` 时，为其访问 `xv6fsd`、`ext2d`、`fat32d` 的 `CAP_W` 能力盖上严格单调递增的非零 64 位会话代次 `badge`（`init` 按需临时签发的 `PING` 句柄保持 `badge == 0`），三套后端统一按 `client_badge` 执行请求门控与同代重复挂载拒绝；当 `vfsd` 异常退出并由 `init` 重启后，新 `vfsd` 以更大的 `req.badge` 发起 `FS_OP_MOUNT` 时，`xv6fsd` 重放 WAL 并执行 `xv6_ireclaim()`，`ext2d` 与 `fat32d` 则在重建缓存前主动遍历旧内存表回收原 `vfsd` 崩溃前持有的“已 `unlink` 但未关闭（`nlink == 0`）”孤儿 inode/数据块与 FAT 簇链（由 `vfsrecovertest` 验证）。

### 5. 用户态块驱动（`virtio_diskd`）、固定物理内存、确定性 DMA 静默与权限收紧
- **固定物理内存原语（`pmem_alloc` / `pmem_free`）与单设备独占授权**：内核 `pmem.c` 为用户态驱动分配清零且钉住的 4 KiB 物理 RAM 页，映射至独立高位虚拟窗口 `[DEV_DMA_BASE, DEV_DMA_TOP)`（每段映射后带未映射保护页，位于 `p->sz` 之上、`DEV_MMIO_BASE` 之下），与 `fork`（`uvmcopy`）、COW 及 `sbrk` 堆彻底隔离；显式向用户态返回剥离直接映射掩码后的每页纯总线物理地址（`hal_kva_to_bus_pa`），不假设跨页物理连续，由驱动显式构造 Scatter-Gather 描述符链。内核通过统一每进程特权描述符 `struct proc_priv`（`proc_set_priv(pid, &priv)` 一次性独占委派 `SYSCALL_MASK_DEV` / `SYSCALL_MASK_DMA` 与 `dev_mask`，不污染 IPC 端点 `CAP`），将 `dvmmap`（`devmap_check_perm`）、`devinfo` 与 `pmem_alloc`（`SYSCALL_MASK_DMA` 强制要求持有 `DEV_ID_BLK0` 且经 `pmem_check_perm` 复核）收紧至对应设备驱动进程，普通用户进程与其他服务在 `syscall()` 入口即直接拒绝（由 `dvmmaptest` / `pmemtest` 验证）。
- **确定性双架构硬件 DMA 静默与失败隔离（`hal_dev_quiesce_dma`）**：在 `pmem_cleanup()`（进程退出/销毁）及 `sys_pmem_free()` 释放进程最后一个活跃 DMA 映射前，内核先调用平台 HAL 停机原语——RISC-V 向 `VirtIO-MMIO` 设备状态寄存器写 `0` 并回读确认复位；LoongArch64 通过静态 `PCI ECAM` 扫描 VirtIO 块设备并清除 `PCI_COMMAND` 的 Bus Master 位（bit 2）并回读确认。仅当硬件确认静默后才按 `do_free = 1` 将物理页归还 `kalloc()`；若停机确认失败（或 `sys_pmem_free()` 时该进程仍有其他活跃 DMA 映射以避免重置在途 I/O），自动退化为 `do_free = 0` 物理页隔离，严防无 IOMMU 环境下野 DMA 踩踏内核或其他进程内存。
- **架构无关无缓存块驱动（`virtio_diskd`）**：零架构条件编译，通过 `devinfo(DEV_ID_BLK0, ...)` 动态识别 RISC-V `VirtIO-MMIO v2` 或 LoongArch64 `VirtIO-PCI Modern` 传输层，结合 `dvmmap`、`pmem_alloc`、`VIRTIO0_IRQ`（`irq_ack` 后重检 `used` 环防丢中断）与 `rcvid` 延迟应答并发处理多路块读写，内部不设任何块缓存。
- **基于能力 `badge` 的分区强隔离（`src/abi/blk_abi.h`）**：`init` 为三个文件系统服务分别派生盖有 `BLK_VOL_XV6`、`BLK_VOL_EXT2`、`BLK_VOL_FAT32` 不可伪造 `badge` 的发送能力；`virtio_diskd` 依据内核传入的 `req.badge` 强制执行分区起始扇区换算与容量越界拦截，并通过 `BLK_OP_INFO` 回报卷标识供挂载校验，使任一文件系统服务即使被攻破或逻辑出错也无法越界读写其他分区的磁盘块。

### 6. 中断路由、MMIO 映射、串口/终端分层与驱动预授权启动
- **三层中断解耦与默认拒绝独占授权**：纯软件 IPC（`ipc.c`）→ 中断路由与独占授权（`irq.c`）→ 双架构中断控制器 HAL（RISC-V PLIC / LoongArch64 LS7A APIC + EXTIOI）。中断管理拆分为正交原语（路由 `bind/unbind`、控制器开关 `enable/disable`、完成应答 `ack`）；`SYSCALL_MASK_IRQ` 与无锁 `proc_irq_authorized()` 对硬件中断实行默认拒绝，`UART0_IRQ` 与 `VIRTIO0_IRQ` 仅能由 `init` 通过 `proc_set_priv` 按全局独占位图 `claimed_irqs` 一次性授予对应驱动进程（`p->priv.irq_mask`），并在进程退出时先撤销硬件路由再释放独占位。
- **正交服务创建、高位 MMIO 映射与预启动一次性授权初始化**：`proc_create()` 按调用方身份（`caller == initproc`）自动从预留服务池 `[0, NPROC_SVC)` 分配零用户页、空白能力表、默认 `SYSCALL_MASK_BASE` 的冷 `CREATED` 进程，与具体设备或中断彻底解耦；`dvmmap` / `dvmunmap` 将经 `p->priv.dev_mask` 单设备归属与 HAL 白名单双重校验的外设物理窗口映射至 `[DEV_MMIO_BASE, DEV_MMIO_TOP)`（LoongArch64 强制强序非缓存 `MAT_SUC` 并保留页内偏移），退出或重置虚存时按 `do_free=0` 安全卸载，绝不混入 `kfree`。`init` 在 `launch_service` 的 `CREATED` 预启动阶段（`proc_resume` 前）即一次性完成用户态 ELF64 段与栈写入、`proc_set_tier`、`proc_set_priv` 与具名 `ipc_cap_grant` 注入，因此 `uartd` 与 `virtio_diskd` 在 `main()` 入口即可直接初始化硬件与绑定 IRQ，随后再通过 `PING` 向 `init` 确认就绪，无需一次性引导端点或额外 `hw_ready` `PING` 门控。
- **串口与终端分层 + `early_uart` 兜底**：`uartd` 独占 16550A MMIO 与 `UART0_IRQ`，内置 1 KiB RX 与 4 KiB TX 环形缓冲，提供永不阻塞的原始字节流收发（TX 缓冲满时立即返回 `UART_AGAIN` 并在排空至低水位后通过 `CONSOLE_NOTIFY_UART_TX` 异步唤醒上层）；`consoled` 零硬件特权，负责规范行规程及非阻塞输出透传（配合 `VFS_NOTIFY_CONSOLE_TX` 驱动 `vfsd` 的 `WAIT_CONSOLE_WRITE` 延迟应答队列，避免慢串口阻塞 `vfsd`）；内核仅保留无锁、仅发送的轮询 `early_uart` 用于开机早期打印与 `panic` 兜底。

### 7. `/boot/init` 运行期服务监管与诚实故障自愈
- **用户态 TCB（`init` + `procd`）防杀保护与 7 服务常驻监管**：内核 `kkill()` 与 `procd` 显式拒绝杀死 `initproc`（PID 1）及持有 `SYSCALL_MASK_PM` 的 `procd`（二者共同构成不可杀的用户态控制面 TCB，避免无持久后备存储的易失进程树伪造重建）；`/boot/init` 在常驻 `wait()` 主循环中按服务 PID 追踪其余 7 个常驻服务（`uartd`、`consoled`、`virtio_diskd`、`xv6fsd`、`ext2d`、`fat32d`、`vfsd`），在预启动阶段通过 `PM_BADGE_INIT` 向 `procd` 注册服务生命周期，监测到任一服务异常退出时从自身用户态内嵌 CPIO 归档冷启动重建，重新授予所需设备/IRQ 特权与最小权限能力，并等待 `PING` 握手成功后通过 `PM_OP_PUBLISH_SVC` 对外发布就绪 PID。
- **统一镜像/退出清理序与 Crash-Loop 退避熔断**：内核将“当前执行镜像级 IPC 状态清理”与“进程级能力表销毁”正交拆分为 `ipc_proc_clear_image(p)`（排空调用方 `ipc_acall`、唤醒 `BLOCKED_REPLY` 调用方、推进保留 `CAP_R` 的 `receiver_epoch`、归零代次级 `ksources_refs` 并解绑旧代次 IRQ/PM 通知源）和 `ipc_proc_close_caps(p)`——`proc_vm_reset()` 切换镜像时仅调前者，`kexit()` 先后组合两者再严格按 `irq_proc_exit` → `pmem_cleanup` → `devmap_cleanup` → `devmap_exit_cleanup` → `priv_release_locked` → `dead_queue` 非阻塞 `PM_NOTIFY_EXIT` 回收全部内核资源（确保硬件 IRQ 停用与 DMA 静默严格先于释放 `claimed_irqs` / `claimed_devs` 独占位），零阻塞、零悬空 `rcvid`、零硬件资源泄漏。`init` 内置快速崩溃窗口检测（`SVC_RAPID_WINDOW_TICKS = 50`、`SVC_MAX_RAPID_RESTARTS = 5`）与线性退避；若服务陷入崩溃循环或重启失败，`init` 关闭其监管端点句柄并输出诊断，防止无限自旋。
- **诚实故障恢复边界（绝不静默重放半截写操作）**：
  - 无持久会话状态的底层服务（`uartd`、`consoled`、`virtio_diskd`）在既有端点上透明自愈，内核保证重启前完成 IRQ 回收与硬件 DMA 静默；
  - 独立文件系统后端（`xv6fsd`、`ext2d`、`fat32d`）崩溃隔离互不影响（例如 `fat32d` 或 `xv6fsd` 崩溃期间其余已挂载卷保持正常服务）；当根卷后端 `xv6fsd` 自身崩溃并由 `init` 重启时，`vfsd` 通过挂载代次（`mnt->gen` / `vp->mnt_gen` / `vf->mnt_gen`）与后端 `FS_ERR_UNMOUNTED` 状态码按需原地重挂载 `/`（触发 WAL 重放与 `xv6_ireclaim()`，位于 `/` 的进程 `cwd` 与子挂载点父引用天然保持有效），同时将崩溃前的旧文件句柄、旧目录句柄与非根子目录 `cwd` 诚实置为失效并抑制跨代 `FS_OP_FORGET`；当已挂载的非根卷后端（`ext2d` / `fat32d`）自身崩溃并由 `init` 重启后，`init` 通过 `VFS_NOTIFY_EXT2_RESTART` / `VFS_NOTIFY_FAT32_RESTART` 通知 `vfsd` 走事务式原地自动重挂载（由磁盘脏位自动触发 `fsck` 回收崩溃遗留孤儿块/簇并迁移嵌套挂载骨架，遇资源不足则完整回滚并保持诚实故障态），同时使崩溃前的旧文件/目录句柄诚实失效而不伪造一致性；
  - `vfsd` 作为核心有状态 FD/命名空间服务，崩溃后旧端点会话立即向 `procd` 及在途客户端返回 `EIPC_DEAD`，新 `vfsd` 凭 `init` 新派生的递增 `CAP_W` `badge` 接管并触发根卷（`xv6fsd`）及后续重新挂载卷（`ext2d` / `fat32d`）的会话重置与孤儿空间回收，`init` 重建自身 `stdio` 并继续服务后续 `sh`，而已运行进程的旧 FD 按设计诚实失效。
- **双架构自动化故障注入回归**：已将 `microkernel` / `loongarch_microkernel` 套件纳入顶层 `Makefile`、`tests/run_all.sh` 与 CI，串行覆盖 `ipctest`、`fdtest`、`constest`、`bcachetest`、`envtest`、`vfsrecovertest`、`svcrecovertest`（基于 `findpid` / `PM_OP_FINDPID` 动态定位服务 PID 并反复注入崩溃，验证全部 7 个受监管常驻服务 `ext2d` / `fat32d` / `consoled` / `uartd` / `virtio_diskd` / `xv6fsd` / `vfsd` 的全链路隔离、非根卷自动重挂载/回滚与自愈）、`vfsinflight` 与 `vfsfullwrite`。

### 8. 双架构底层基线、头文件分层与静态洁净门禁
- **清晰的源码与参数边界**：跨层协议头统一归位至 `src/abi/*_abi.h`（严禁架构条件编译与硬件物理地址字面量），用户态文件系统类型与配额统一归位至 `src/include/`（`fs_param.h`、`fs.h`、`file.h`、`stat.h`、`fcntl.h`），内核自身资源配额收敛于 `src/kernel/include/param.h`；`src/Makefile` 在打包 `fs.img`、`services.cpio` 与根进程 `init` 镜像前自动对用户态 ELF 执行 `strip` 以控制磁盘与引导镜像体积。
- **双架构一致机制、静态门禁与全量回归**：COW 物理页引用计数、多核 SMP 引导（含 LoongArch64 副核在线探测与 IPI 启动）、逻辑时钟（10 Hz）、MMIO 非缓存映射、双架构 TLB 刷新内存屏障、`volatile` PLIC 访问及 LS7A 边沿/电平中断防丢失已在双架构对齐；`.github/scripts/check_repo.py` 自动对内核 IPC 头文件纯洁性、共享 ABI 平台无关性以及 **全部 9/9 类内核 ELF 禁用符号**（`ext2`、`fat32`、`vfs`、`xv6fs`、`bio`、`log`、`virtio`、`uart/console`、`procd/initramfs/ipc_kcall`）执行强门禁检查；顶层 `make verify-all` 并发覆盖 **28 项双架构回归目标（13 套 QEMU 套件 + WAL/孤儿 `crash` × 2 架构）**，配合双架构全量 `usertests`（`tests/full_usertests.sh`）持续回归。
- **洁净基线锚点**：原始仓库基线的 57 项缺陷与后续微内核首轮深度审计（`2e9222b`）的 20 项问题均已完成闭环修复，历史记录与双架构工程红线见 [基线缺陷清单](../baseline/bugs.md)、[工程陷阱手册](../baseline/traps.md) 与 [微内核审计归档](../audit/2e9222b_audit.md)。

---

## 四、后续可选演进方向

微内核主体架构、硬件级 DMA 静默隔离与 `/boot/init` 运行期服务监管自愈均已完成落地并通过双架构全量回归，后续可根据评测或性能需求按需推进以下增强项：

1. **服务物理内存保底配额**
   - 当前已通过 `NPROC_SVC` 预留服务进程槽位，并通过统一每进程特权描述符（`proc_set_priv` 独占授予 `proc_priv::dev_mask` / `irq_mask` 与 `SYSCALL_MASK_*`，不污染 IPC 端点 `CAP`）将 `dvmmap`、`devinfo`、`pmem_alloc` 与硬件 IRQ 权限细化到单设备（`DEV_ID_UART0` / `DEV_ID_BLK0`）；后续可在物理页分配器（`kalloc.c`）中增设服务重启保底物理内存池，以抵御极端内存耗尽场景。
2. **跨重启端到端显式卷代次标签与根卷/非根卷恢复路径统一**
   - 目前 `xv6fsd`、`ext2d`、`fat32d` 均已基于 `init` 派生的单调递增 `CAP_W` `badge` 实现跨 `vfsd` 重启的会话重置与孤儿回收，`vfsd` 也已基于内部挂载代次（`mnt->gen` / `vp->mnt_gen` / `vf->mnt_gen`）完成根卷 `xv6fsd` 与非根卷 `ext2d` / `fat32d` 崩溃后的自动重挂载与旧句柄诚实失效；后续可按需在 `fs_abi` 协议层进一步透传显式卷代次标签，并将根卷与非根卷恢复流程收敛为统一事务路径。
3. **数据面按需加速与宏/微内核量化性能对比**
   - 已有 `ipc_reply_recv` 循环合并、64 位字宽内核 `memset`/`memmove` 与 `ulib` `gets()` 缓存等优化；后续如大块文件吞吐成为瓶颈，可在 `vfsd`、文件系统服务与 `virtio_diskd` 之间按需评估预映射共享内存缓冲池，并开展与宏内核基线的关键负载（`vfsbench`、全量 `usertests` 等）双架构量化性能对比。

---

## 五、开源许可证与第三方源码来源说明

依据《2026年全国大学生计算机系统能力大赛操作系统设计赛中西部与华南区域赛章程》与《技术方案》第 3.2 节要求，本项目所有代码与设计文档的许可证及第三方来源均在仓库根目录许可证、设计文档与合规清单中明确说明：

- **项目许可证**：
  - 本队（`OS_proj7-dev` / `xv6-microkernel`）及基线团队新增/修改源码遵循 **BSD-2-Clause**（见 [LICENSE](../../LICENSE) 与 [BSD-2-Clause.txt](../../LICENSES/BSD-2-Clause.txt)）；
  - 设计文档、基线审计与 AI 提示词记录遵循 **CC-BY-SA-4.0**（见 [CC-BY-SA-4.0.txt](../../LICENSES/CC-BY-SA-4.0.txt)）。
- **上游基线与第三方源码来源**：
  1. **MIT `xv6-riscv` rev5**：https://github.com/mit-pdos/xv6-riscv/releases/tag/xv6-riscv-rev5 （`MIT`，见 [src/LICENSE](../../src/LICENSE)）；`src/user/tests/cowtest.c` 衍生自 MIT xv6-riscv labs 并适配双架构；
  2. **2026 北航扩展版（"颜值爆表"团队 `xv6-vfs-hal`）**：https://gitlab.eduxiji.net/educg-group-48534-3136859/T2026100069911110-2748 （代码 `BSD-2-Clause`，文档 `CC-BY-SA-4.0`），提供 VFS/ext2/FAT32/块层/HAL 与测试编排基线；
  3. **`xv6-loongarch-exp`**：https://github.com/SKT-CPUOS/xv6-loongarch-exp （`MIT` / xv6 衍生），为 `src/kernel/arch/loongarch/` 与 `src/user/lib/user_loongarch.ld` 移植层提供初始基础并经基线与本队重构；
  4. **`yanjun-wen/xv6-extend-vfs` 官方测例**：https://github.com/yanjun-wen/xv6-extend-vfs （commit `21a6ac6805e3f7309da5576423eb4feb0efc8566`，`GPL-3.0-only`，见 [GPL-3.0-only.txt](../../LICENSES/GPL-3.0-only.txt) 与 [VFS_TESTS_PIN.txt](../../tests/VFS_TESTS_PIN.txt)），包含独立用户态测试源码 `src/user/tests/test1.c`、`src/user/tests/test2.c`、`src/tests/hello.c` 与脚本 `src/tests/cmds.sh`。

完整逐文件来源与许可证清单见 [开源许可证与第三方源码合规说明](../compliance.md) 及仓库根目录 [NOTICE](../../NOTICE)。
