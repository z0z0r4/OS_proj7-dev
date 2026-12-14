# xv6 双架构微内核项目问题审计报告

- **审计目标**：`suxinlan98/OS_proj7-dev`（RISC-V 64 / LoongArch64 双架构微内核）
- **基线 Commit**：`2e9222b`
- **问题总数**：20 项（Critical 4 / High 11 / Medium 5）
- **整改状态**：**已全部闭环修复（20/20）**，对应修复合并于 PR #27 ~ #30（`5d52fa4` ~ `00d95e9`），并通过双架构 `microkernel` 与全量回归验证。本文件作为历史审计归档保留。

## 概览与优先级分布

| 类别 | Critical | High | Medium | 小计 | 编号范围 |
| :--- | :---: | :---: | :---: | :---: | :--- |
| 1. Bug 与内核稳定性 | 2 | 6 | 1 | 9 | `XV6-BUG-001` ~ `009` |
| 2. 架构设计与容错 | 0 | 1 | 0 | 1 | `XV6-ARCH-001` |
| 3. 安全与权限隔离 | 2 | 1 | 0 | 3 | `XV6-SEC-001` ~ `003` |
| 4. 性能与资源开销 | 0 | 1 | 2 | 3 | `XV6-PERF-001` ~ `003` |
| 5. 测试覆盖与文档同步 | 0 | 1 | 1 | 2 | `XV6-QUAL-001` ~ `002` |
| 6. 代码重构与去重 | 0 | 1 | 1 | 2 | `XV6-REF-001` ~ `002` |
| **合计** | **4** | **11** | **5** | **20** | — |

### 建议修复顺序

1. **优先修复稳定性与隔离底线**：`XV6-BUG-001`、`XV6-BUG-002`、`XV6-BUG-004`、`XV6-SEC-001`、`XV6-SEC-002`、`XV6-SEC-003`、`XV6-BUG-006`、`XV6-BUG-008`
2. **补齐赛题核心要求与测试**：`XV6-ARCH-001`（服务故障隔离与恢复及对应测例）、`XV6-QUAL-001`、`XV6-BUG-003`、`XV6-BUG-005`、`XV6-BUG-007`
3. **性能优化与工程收尾**：`XV6-PERF-001`、`XV6-REF-002`、`XV6-PERF-002`、`XV6-PERF-003`、`XV6-REF-001`、`XV6-BUG-009`、`XV6-QUAL-002`

---

## 1. Bug 与内核稳定性

### XV6-BUG-001 `[Critical]` `kexit()` 先 `proc_notify_exit()` 再 `ipc_proc_exit()` 存在 AB-BA 死锁

- **位置**：`src/kernel/proc.c:590-593`（`kexit()`）
- **问题分析**：进程退出时，`kexit()` 先同步调用 `proc_notify_exit(p->pid)` 向已订阅服务（如 `vfsd`）发送 `PROC_HOOK_EXIT` 并阻塞等待回复，之后才调用 `ipc_proc_exit(p)` 清理该进程持有的端点、关闭未完成 IPC 会话。如果退出进程本身是某个服务端（或恰好在 `vfsd` 反向等待它的调用链上），`vfsd` 在处理退出通知前可能正阻塞等待退出进程持有的端点，而退出进程又在 `proc_notify_exit()` 中等待 `vfsd` 回复，形成 AB-BA 死锁。
- **修复建议**：调整 `kexit()` 顺序，先执行 `ipc_proc_exit(p)` 释放该进程持有的端点与挂起会话、唤醒所有等待它的对端，再调用 `proc_notify_exit(p->pid)` 通知订阅者清理进程态资源。

### XV6-BUG-002 `[Critical]` 双架构 `walkaddr()` / `copyin()` / `copyinstr()` 未拦截 `DEV_MMIO_BASE` 以上地址

- **位置**：
  - `src/kernel/vm.c:120-137`（`walkaddr()`）、`421-445`（`copyin()`）、`452-490`（`copyinstr()`）
  - `src/kernel/arch/loongarch/vm.c:69-86`（`walkaddr()`）、`394-415`（`copyin()`）、`418-452`（`copyinstr()`）
- **问题分析**：`ipc_user_va_to_pa()` 已校验 `va0 >= DEV_MMIO_BASE`，但 `walkaddr()` 仅校验 `va >= MAXVA`。设备驱动通过 `dvmmap()` 映射的 MMIO 页位于 `[DEV_MMIO_BASE, DEV_MMIO_TOP)` 且带有 `PTE_U` / `PTE_PLV` 权限。若进程将 MMIO 虚拟地址传给 `copyin()`、`copyout()` 或 `copyinstr()`（例如 `exec` 参数或系统调用指针），内核会直接把 MMIO 物理地址当成普通 RAM 读写，可能触发设备副作用（如清中断状态寄存器）或总线上异常。
- **修复建议**：在双架构 `walkaddr()` 入口将上界收紧为 `va >= DEV_MMIO_BASE`（或在 `copyin`/`copyout`/`copyinstr` 统一拒绝 `[DEV_MMIO_BASE, MAXVA)` 区间），确保内核通用拷贝函数只访问普通用户 RAM。

### XV6-BUG-003 `[High]` `vfsd` 写普通文件部分失败时丢弃已写字节数

- **位置**：`src/user/vfsd.c:1740-1761`（`handle_write()`）
- **问题分析**：写入普通文件按 `STAGE_SZ` 分块循环调用 `fs_write()`。当某次分块返回 `w != chunk`（例如磁盘空间不足或底层短写）时，代码先执行了 `if(w > 0) vf->off += (uint)w;`，随后却无条件执行 `reply_status(req->rcvid, -1, 0);`，把此前已成功落盘的 `done`（以及本次的 `w`）全部丢弃，导致文件偏移前进、磁盘数据已修改，而调用方收到的却是 `-1`。同函数上方的管道和控制台分支均正确返回 `(done > 0) ? (int)done : -1`。
- **修复建议**：分块写入遇到 `w < 0` 或 `w < (int)chunk` 时，先累加 `if(w > 0) done += (uint32)w;`，再返回 `(done > 0) ? (int)done : -1`，保持与控制台/管道分支一致的 POSIX 部分写语义。

### XV6-BUG-004 `[High]` `init` 先 `spawn_service()` 再 `irq_grant()`，SMP 下与驱动 `irq_bind()` 竞态

- **位置**：
  - `src/user/init.c:146-151`（`start_uartd()`）、`202-207`（`start_virtio_diskd()`）
  - `src/user/uartd.c:247`、`src/user/virtio_diskd.c:903`
- **问题分析**：`init` 先调用 `spawn_service()` 拉起 `uartd` 或 `virtio_diskd`，再调用 `irq_grant(pid, irq)` 授予硬件中断权限。在多核（SMP）下，子进程可能在另一个核心上立即执行到 `irq_bind()`，早于父进程完成 `irq_grant()`，从而因无权绑定直接失败退出，导致启动偶发失败。
- **修复建议**：采用以下任一确定性方案：
  1. 扩展服务创建原语（或在 `kfork_service()` 参数中携带初始 IRQ 授权），在子进程置为 `RUNNABLE` 前完成 `irq_authority_grant()`；
  2. 或在 `uartd` / `virtio_diskd` 初始化前通过端点等待 `init` 发送启动同步消息（或仅在 `init` 完成 `irq_grant()` 后再发 `INIT_GO`）。

### XV6-BUG-005 `[High]` `pmem_cleanup()` / `sys_pmem_free()` 未静默硬件 DMA 即归还物理页

- **位置**：`src/kernel/pmem.c:38-50`（`pmem_cleanup()`）、`185-206`（`sys_pmem_free()`）
- **问题分析**：当持有 DMA 缓冲区的驱动异常崩溃或主动释放 `pmem` 时，内核直接调用 `uvmunmap(pt, pm->va, pm->npages, 1)` 将物理页归还给 `kalloc` 空闲链表，而未先重置或停用对应设备的 DMA 队列。若此时 VirtIO 仍在向该物理页写入磁盘数据，会导致随后分配到该页的内核结构或其它用户进程内存被静默踩坏（DMA UAF）。
- **修复建议**：在 `pmem_cleanup()` 释放物理页前，先对关联设备执行硬件 DMA 静默/复位（如通过平台钩子写 VirtIO `STATUS = 0`）；若无法确认设备已停止 DMA，则暂不调用 `kfree`（设置 `do_free = 0` 隔离该页），防止破坏内核内存池。

### XV6-BUG-006 `[High]` RISC-V `plic.c` 多处 MMIO 寄存器访问缺少 `volatile`

- **位置**：`src/kernel/plic.c:45, 55, 85, 94, 102`（`plicinithart()`、`plic_enable_irq()`、`plic_claim()`、`plic_complete()`、`plic_complete_on_hart()`）
- **问题分析**：`plic_sync_hart_locked()` 已使用 `volatile uint32 *`，但上述 5 处对 `PLIC_SPRIORITY`、`PLIC + irq*4`、`PLIC_SCLAIM` 的解引用仍使用普通 `(uint32 *)`。在编译器优化（如 `-O2`、LTO 或内联）下，非 `volatile` 的 MMIO 读写可能被重排、合并或消除，引发中断丢失或无法完成 EOI。
- **修复建议**：将 `plic.c` 中所有 PLIC 寄存器访问统一改为 `*(volatile uint32 *)`（或封装 `plic_read32()` / `plic_write32()` 内联函数）。

### XV6-BUG-007 `[High]` 用户态 `printf.c` `printint()` 用 32 位 `uint` 截断 64 位整数

- **位置**：`src/user/printf.c:33-56`（`printint()`）、`92-113`（`vprintf()`）
- **问题分析**：`vprintf()` 已支持 `%ld`、`%lld`、`%lu`、`%llu`、`%lx`、`%llx` 并传入 `uint64`，但 `printint()` 内部局部变量 `x` 定义为 32 位 `uint`（第 37 行），赋值时直接截断高 32 位，且缓冲区 `buf[20]` 对带符号 64 位十进制最小值（最多 20 字符含负号）也处于临界边界。
- **修复建议**：将 `uint x;` 改为 `uint64 x;`，`char buf[20];` 扩为 `char buf[24];`，并对 `LLONG_MIN` 采用 `-(uint64)xx` 避免有符号溢出。

### XV6-BUG-008 `[High]` 双架构 TLB 刷新内联汇编缺少 `"memory"` clobber

- **位置**：
  - `src/kernel/riscv.h:358-362`（`sfence_vma()`）
  - `src/kernel/arch/loongarch/vm.c:13-19`（`tlbinit()`）
- **问题分析**：同文件紧邻的 `sfence_vma_va()`（`riscv.h:367`）已声明 `"memory"` clobber，但全量刷新的 `sfence_vma()` 和 LoongArch64 的 `invtlb 0x0,$zero,$zero` 均未带 `"memory"` clobber。编译器可将页表项（PTE）写操作重排到 TLB 刷新指令之后，导致 COW 分裂或取消映射后仍命中陈旧 TLB 项。
- **修复建议**：分别为两处汇编补齐 `: : : "memory"`。

### XV6-BUG-009 `[Medium]` 可视化追踪前端与后端仍硬编码已删除的内核文件路径

- **位置**：`web/src/traces.js:38-309`、`web/server/ai-trace.js:115`
- **问题分析**：`web/src/traces.js` 与 `web/server/ai-trace.js` 仍大量引用已删除的 `src/kernel/sysfile.c`、`src/kernel/vfs.c`、`src/kernel/fs.c`、`src/kernel/ext2.c`、`src/kernel/fat32.c`、`src/kernel/block.c`、`src/kernel/console.c`，导致演示界面跳转源码或 AI 链路追踪时指向不存在的文件。
- **修复建议**：将上述路径与调用节点同步更新为当前用户态服务文件（`src/user/vfsd.c`、`xv6fsd.c`、`ext2d.c`、`fat32d.c`、`virtio_diskd.c`、`consoled.c`、`uartd.c`、`src/user/ulib.c`），保障答辩演示完整可用。

---

## 2. 架构设计与容错

### XV6-ARCH-001 `[High]` `init.c` 缺少常驻服务崩溃监控与故障隔离恢复

- **位置**：`src/user/init.c:346-355`（`main()`）
- **问题分析**：当前 `init` 仅在循环中等待 `sh` 退出并重启 `sh`，对已拉起的 7 个常驻服务（`uartd`、`consoled`、`virtio_diskd`、`xv6fsd`、`ext2d`、`fat32d`、`vfsd`）没有任何崩溃识别、重启恢复或状态重挂机制。赛题明确要求编写测试验证“某个非核心服务崩溃不会导致内核崩溃且可恢复”。
- **修复建议**：在 `init` 中记录各常驻服务的 PID 与启动参数；在 `wait()` 循环中按 PID 分流处理，当非核心服务（如 `ext2d`、`fat32d`、`consoled`、`uartd` 等）异常退出时，保留既有端点能力（或向 `vfsd` 通知服务重建），自动重新拉起对应服务并验证 `PING` 就绪；配套编写独立的故障注入与恢复测试用例（如向指定服务发送 kill 后验证内核与其它服务正常运行、目标服务重启后功能恢复）。

---

## 3. 安全与权限隔离

### XV6-SEC-001 `[Critical]` `sys_dvmmap()` 未校验进程权限，任意用户进程均可映射设备 MMIO

- **位置**：`src/kernel/devmap.c:41-47`（`devmap_check_perm()`）
- **问题分析**：`devmap_check_perm()` 仅检查目标物理地址是否在架构 MMIO 白名单内，完全忽略调用进程 `p`（`(void)p;`）。任意非特权用户进程均可调用 `dvmmap()` 映射 UART0 或 VirtIO 寄存器并直接篡改设备状态、窃取串口输入或发起恶意 DMA，破坏驱动隔离边界。
- **修复建议**：在 `devmap_check_perm()` 中至少强制校验 `(p->flags & PFLAG_SERVICE) || p == initproc`；更进一步，结合设备所有权或 `init` 授予的设备能力限制每个驱动仅能映射所属设备 MMIO。

### XV6-SEC-002 `[Critical]` `pmem_check_perm()` 无权限校验，任意进程可钉死固定 DMA 物理页

- **位置**：`src/kernel/pmem.c:57-62`（`pmem_check_perm()`）
- **问题分析**：`pmem_check_perm()` 仅检查 `p != 0` 即放行，任意普通用户进程均可调用 `pmem_alloc()` 申请不可换出的固定物理页并获取其真实物理地址（泄露内核物理内存布局，也可批量占用固定物理页导致内存耗尽 DoS）。
- **修复建议**：在 `pmem_check_perm()` 中与 `devmap_check_perm()` 同步启用 `(p->flags & PFLAG_SERVICE) || p == initproc` 校验（并可结合设备驱动标记/能力进一步收窄到需要 DMA 的驱动）。

### XV6-SEC-003 `[High]` `proc_irq_authorized()` 对非委派 IRQ 默认放行

- **位置**：`src/kernel/irq.c:165-177`（`proc_irq_authorized()`）
- **问题分析**：当 `!irq_delegatable(irq)` 时函数直接 `return 1`。虽然 `UART0_IRQ` 与 `VIRTIO0_IRQ` 受 `irq_auth_owner` 保护，但其它未纳入委派列表的合法编号中断（`0 <= irq < NIRQ`）对任意持有 `CAP_R` 端点的普通进程均开放绑定与使能权限，不符合最小权限原则。
- **修复建议**：改为默认拒绝（default-deny）：仅允许被显式 `irq_grant()` 授权的进程绑定对应硬件 IRQ；若测试需要软件模拟 IRQ，单独校验测试专用范围或通过 `init` 显式授权。

---

## 4. 性能与资源开销

### XV6-PERF-001 `[High]` 7 个常驻用户态服务均未采用 `ipc_reply_recv()` 合并系统调用

- **位置**：`src/user/vfsd.c:2264`、`consoled.c:252`、`uartd.c:268`、`virtio_diskd.c:1012`、`xv6fsd.c:1230`、`ext2d.c:1684`、`fat32d.c:1696`
- **问题分析**：所有常驻服务主循环均采用 `ipc_recv()` 后在分支内调 `ipc_reply()` 的两步模式，每次请求多出一次内核陷入与上下文切换。全用户态微内核下，一次磁盘文件读写需穿越 `app → vfsd → fsd → virtio_diskd` 多跳 IPC，额外陷阱开销会成倍放大。
- **修复建议**：对同步回复路径使用内核已提供的 `ipc_reply_recv()` 原语，将“回复上一个请求 + 阻塞等待下一个请求”合并为单次系统调用，显著降低高频 I/O 与 `usertests` 耗时。

### XV6-PERF-002 `[Medium]` 内核 `string.c` `memset()` / `memmove()` 为逐字节循环

- **位置**：`src/kernel/string.c:4-12`（`memset()`）、`31-51`（`memmove()`）
- **问题分析**：内核页分配清零（`kalloc` 4KB 清零）、IPC Grant 跨地址空间拷贝与 `copyin`/`copyout` 均高频调用 `memset()` / `memmove()`，目前均为逐字节循环，在 64 位双架构上吞吐低。
- **修复建议**：保持字节对齐前缀/后缀处理不变，中间主体按 `uint64`（8 字节）字宽读写，代码增量不到 30 行即可将页清零和大块 IPC 拷贝速度提升数倍。

### XV6-PERF-003 `[Medium]` 用户态 `gets()` 逐字节 `read(0, &c, 1)`，每字符跨 3 层服务

- **位置**：`src/user/ulib.c:338-355`（`gets()`）、`src/user/sh.c:135-145`（`getcmd()`）
- **问题分析**：`gets()` 每次循环调用 `read(0, &c, 1)`，在当前微内核架构下每读 1 个字节都要走一遍 `app → vfsd → consoled` IPC 链路。对于重定向脚本或大段命令输入，系统调用与 IPC 次数暴增。
- **修复建议**：在 `sh` 或 `ulib` 中为行读取提供轻量级局部读缓冲（单次 `read(0, buf, sizeof(buf))` 按换行切分，交互终端行缓冲模式下 `consoled` 同样会在 `\n` 返回，不会多阻塞）。

---

## 5. 测试覆盖与文档同步

### XV6-QUAL-001 `[High]` `tests/run_all.sh` 与 CI 未纳入微内核专项测试及 `bcachetest`

- **位置**：`tests/run_all.sh:9-13`、`.github/workflows/ci.yml`
- **问题分析**：当前 `tests/run_all.sh` 仅运行传统 VFS / 文件系统套件（`baseline`、`public_vfs`、`ext2`、`fat32` 等），未将仓库中已有的微内核专项测试（如 `ipctest`、`fdtest`、`constest`、`bcachetest` 及后续新增的服务故障恢复测试）纳入双架构自动回归与 CI，容易在重构中引入 IPC/能力/缓存回归而未察觉。
- **修复建议**：在 `tests/run_all.sh` 和 CI 中增加一个统一的 `microkernel`（及 `loongarch_microkernel`）测试入口，批量跑通所有微内核核心机制与故障恢复测例。

### XV6-QUAL-002 `[Medium]` `docs/compliance.md` 仍包含已删除文件且漏列新增用户态服务

- **位置**：`docs/compliance.md:45`
- **问题分析**：`docs/architecture/README.md` 已同步到纯微内核架构，但 `docs/compliance.md` 第 45 行的原创代码清单仍列着已删除的 `kfs_tmp.c`、`kfs_tmp.h`，同时漏列了新落地的 `src/user/xv6fsd.c`、`xv6fs_log.c`、`ext2d.c`、`fat32d.c`、`virtio_diskd.c`、`bcache.c` 及 `src/abi/*`。
- **修复建议**：更新 `docs/compliance.md` 中的源码清单，删除已移除文件并补齐所有新增原创用户态服务与 ABI 头文件，确保竞赛合规文档与仓库源码一一对应。

---

## 6. 代码重构与去重

### XV6-REF-001 `[High]` RISC-V 与 LoongArch64 两份 `vm.c` 存在大量重复逻辑

- **位置**：`src/kernel/vm.c`（679 行）、`src/kernel/arch/loongarch/vm.c`（602 行）
- **问题分析**：两套架构的 `uvmalloc`、`uvmdealloc`、`uvmcopy`、`cow_alloc`、`copyout`、`copyin`、`copyinstr`、`ipc_user_va_to_pa`、`uvmmap_dev` 等逻辑高度一致，仅页表标志位与物理地址直映方式（`PA2KVA`）存在差异。重复维护已导致同类修复（如 `XV6-BUG-002`、`XV6-BUG-008`）容易漏改另一架构。
- **修复建议**：在架构头文件抽象少量宏/内联函数（如 `PA2KVA(pa)`、`PTE_USER_RW`、`PTE_DEV_RW`、`hal_tlb_flush_all()`），将架构无关的页表遍历与用户态拷贝逻辑收口到共享文件，大幅减少代码量并消除双架构漂移。

### XV6-REF-002 `[Medium]` `vfsd.c` 中百余处 `reply_status()` 分散回复，不利于统一收口

- **位置**：`src/user/vfsd.c:1270-2333`（各 `handle_*` 函数）
- **问题分析**：`vfsd.c` 中 `reply_status()` 在各个 `handle_*` 分支内散落调用超过 100 次，既容易在新增错误分支时遗漏回复导致客户端永久挂死，也阻碍主循环向 `ipc_reply_recv()`（`XV6-PERF-001`）演进。
- **修复建议**：让同步型 `handle_*` 函数改为返回 `int status`（延迟阻塞型如 pipe/console waiter 返回特定哨兵值 `VFS_DEFERRED`），由主分发循环统一执行回复或 `ipc_reply_recv()`，既杜绝漏回复 Bug 又简化代码。
