# xv6 双架构微内核深度审计与分阶段改造方案

- **审计基线**：`c9ecda5`（`main`，已完成双架构纯微内核迁移、硬件 DMA 静默、`init` 运行期监管自愈、非根卷自动恢复及无锁原子 COW / ASID TLB / 延迟 I-cache / `bcache` 哈希链优化）
- **审计范围**：全仓库核心实现代码（~28,429 LOC：内核 9,367 + 用户态服务 13,603 + 用户库/命令 3,020 + ABI/公共头/mkfs 2,439）及双架构测试编排（12,766 LOC）
- **问题统计**：Critical 4 项 / High 12 项 / Medium 13 项 / Low 10 项
- **代码精简目标**：在**零架构退化、零新增耦合、双架构全绿回归**前提下，预计净削减 **~2,800–3,500 LOC**（核心实现代码缩减 **11%–14%**），同时消除多处因代码副本漂移造成的隐患

---

## 一、总体评估与安全改造红线

### 1.1 已核实稳固的核心机制（改造期间严禁破坏）

以下机制经逐行核对未发现缺陷，任何重构均须完整保留其不变量：

- **无锁原子 COW 引用计数**（`src/kernel/mm/kalloc.c`、`src/kernel/mm/uvm.c`）：`kfree` 的 `__ATOMIC_ACQ_REL` 递减与 `cow_alloc_inner` 的 `__ATOMIC_ACQUIRE` `kref_get() == 1` 同步关系严格成立。
- **64 位 `mm_gen` ASID 防 ABA**（`src/kernel/mm/uvm.c`、`src/kernel/core/proc.c`、`src/kernel/core/exec.c`）：`allocproc`/`kexec`/`kexit`/`freeproc` 均正确推进代次并失效槽位。
- **`ipc_grant_copy` 跨地址空间页表钉住**（`src/kernel/ipc/ipc.c`）：`drain_and_clear_grants_locked()` 使用 `while(self->ipc_grant_in_use > 0)` 循环抵御并发 `kill()` 虚假唤醒。
- **LoongArch `kernelvec.S` 精简中断帧与调度器 Dekker 屏障**（`src/kernel/arch/loongarch/kernelvec.S`、`src/kernel/core/proc.c`）：LP64S 调用约定与 `SEQ_CST` 唤醒配对正确。
- **`virtio_diskd` 分区 `badge` 越界与溢出校验**（`src/user/srv/virtio_diskd.c`）、`initramfs.c` 边界校验、`vfsd` 管道/终端延迟应答（`VFS_DEFERRED` + `ipc_loop`）均正确。

### 1.2 防引入新问题的工程铁律

1. **修复与重构严格分批解耦**：Phase 1–3 只做高确定性 Bug 修复与最小边界加固；Phase 4–6 在全绿基线上分模块推进结构性瘦身，**绝不在同一提交里混杂行为变更与大规模代码搬迁**。
2. **严守仓库核心不变量**：
   - 内核 IPC 纯洁性（零 FS/驱动头文件与业务语义）；
   - `ipc_cap` 严格仅表示 IPC 端点通信权限，IRQ/设备归属继续使用独立正交内核表（绝不引入 `CAP_IRQ`/`CAP_DEV`）；
   - 热路径与退出路径零 `kalloc()`，单默认启动路径，`check_repo.py` 全部 8/8 类禁用符号与 ABI 洁净门禁保持 0 违规；
   - 严守锁序：`wait_lock -> p->lock`、`irq_lock -> ep->lock -> p->lock -> (irq_auth_lock / dev_auth_lock / plic_lock)`，多进程锁恒由 `lock_two_procs()` 按地址升序获取。
3. **代码简洁与适当注释标准**：
   - **单一职责与短函数**：新抽取的公共辅助函数控制在 20–50 行内，避免层层套娃或用宏掩盖控制流；合并重复逻辑优先用清晰的 C 结构体/函数参数，不做过度泛化。
   - **只写高信息量注释**：在锁序要求、并发竞态窗口、硬件寄存器语义、错误回滚契约、跨层协议不变量处保留 1–3 行精炼注释；禁止为显而易见的逐行 C 语句堆砌废话注释，也禁止残留已过时的注释。
4. **双架构增量门禁与二击回滚**：每个 Phase 完成后必须双架构编译 + `check_repo.py` + 对应 Tier 1 并发回归通过，再进入下一 Phase；若同一问题连续两次修复失败，立即回退至干净状态重新分析根因。

---

## 二、已核实缺陷总览（按优先级）

### 2.1 Critical（4 项）

| 编号 | 模块 | 位置 | 根因与危害 | 对应阶段 |
| :---: | :--- | :--- | :--- | :---: |
| **C-01** | 内核 IPC / 进程 | `src/kernel/core/proc.c:518-543`, `src/kernel/ipc/ipc.c:795-798, 1675-1690` | `do_fork()` 持 `np->lock` 调 `ipc_proc_fork()` 获取 `ep->lock`（`p->lock -> ep->lock`）；`sys_ipc_grant_cap()` 按用户 `rcvid` 解码任意 `proc[idx]` 后先锁 `ep->lock` 再 `lock_two_procs`（`ep->lock -> p->lock`）。普通用户即可稳定触发双核关中断 AB-BA 死锁。 | Phase 1 |
| **C-02** | 用户态 VFS | `src/user/srv/vfs_mount.c:519-556`, `src/user/srv/xv6fsd.c:1304` | `vfs_remount_root()` 在 `fs_attach()`/`d_alloc_root()` 之前先改写 `root->gen = ++mount_gen_seq`，失败回滚时既未恢复 `old_gen` 也未卸载 `xv6fsd`；下次重试遇 `FS_ERR_BUSY` 又错把 `root->dead` 清零，导致 `/` 永久不可访问且永不重挂。 | Phase 3 |
| **C-03** | ext2 / fsck | `src/user/srv/ext2d.c:906, 982, 1021, 1544, 2289-2304` | 目录遍历与 `ext2_fsck_volume()` 均采用 32 位 `uint off += block_size`。损坏目录 `i_size > 0xfffffc00U` 时回绕归零，导致 `ext2d` 与 `fsck` 永久死循环。 | Phase 2 |
| **C-04** | FAT32 | `src/user/srv/fat32d.c:1036-1047` | `fat32_alloc_dir_slots()` 遇 `0x00` 目录终止符后若后随合法的陈旧非零字节，会清零 `run` 并越过 `0x00` 继续分配槽位，将新建长文件名写在 `0x00` 之后，文件彻底隐形且下次 `fsck` 会回收其簇链。 | Phase 2 |

### 2.2 High（12 项）

| 编号 | 模块 | 位置 | 根因与危害 | 对应阶段 |
| :---: | :--- | :--- | :--- | :---: |
| **H-01** | 内核调度 | `src/kernel/core/proc.c:151-152, 307, 832-858` | `initproc` 位于 `proc[8]`（`NPROC_SVC`），服务占 `proc[0..7]`。`sup_ready` 为真时硬编码 `start = 0`，若 `proc[0]` 持续就绪会永久饿死 `initproc` 与全部用户进程。 | Phase 1 |
| **H-02** | RISC-V PLIC | `src/kernel/dev/irq.c:182-191, 291-316`, `src/kernel/arch/riscv/plic.c:70-103`, `src/kernel/arch/riscv/trap.c:203-219` | SMP 下 Hart 1 `plic_claim()` 后、进 `irq_dispatch()` 前，Hart 0 `plic_disable_irq()` 清零所有核心 `PLIC_SENABLE`；随后 Hart 1 写 `PLIC_SCLAIM` 因未使能被 PLIC 静默忽略，中断网关永久卡死。`irq_disable_locked()` 先 `complete` 再 `disable` 也制造同一窗口。 | Phase 1 |
| **H-03** | 内核 IPC / IRQ | `src/kernel/ipc/ipc.c:525-532, 729-751, 822-831`, `src/kernel/dev/irq.c:313` | `ipc_ep_notify()` 不校验 `ep_gen`，`ipc_close_slot()` 放锁后才解绑 IRQ，窗口期内可向新代次或复用该 `ep` 的无关进程注入旧 IRQ 位；`ep_reset_receiver_image()` 二次清零 `notify_pending` 会丢弃新代次合法通知。 | Phase 1 |
| **H-04** | `init` 监管 | `src/user/srv/init.c:633-668` | `recover_one_service()` 先自增 `svc_crash_streak`、判断熔断关闭端点并休眠，最后才检查 `service_deps_ready()`，底层服务多轮恢复时会误杀从未拉起的健康上层服务。 | Phase 3 |
| **H-05** | VFS 挂载 | `src/user/srv/vfs_mount.c:699-710, 947-982`, `src/user/srv/vfs_dcache.c:415-435` | `vfs_do_mount()` 未调用已实现的 `d_subtree_has_mount()`，允许在含子挂载点的祖先目录上重叠挂载，使子挂载永久失联；`..` 未沿 `d_mounted` 下钻，会穿回被遮蔽底层目录。 | Phase 3 |
| **H-06** | VFS 缓存 | `src/user/srv/vfs_fs.c:45-73`, `src/include/fs_param.h:10-13` | 活跃句柄 + 3 挂载点 LRU dentry 上限达 332 > `NVNODE`(288)，但 `vget()` 满时不淘汰空闲 LRU dentry，造成虚假 `FS_ERR_NOMEM` 并触发 C-02。 | Phase 3 |
| **H-07** | VFS 边界 | `src/user/srv/vfsd.c:175-186, 244-255, 327-353, 674-679`, `src/user/srv/vfs_fd.c:383-386` | 未校验下游服务返回字节数 `status <= chunk`，异常后端可导致 `vfsd` 越界拷出 BSS 内存并触发 32 位 `n - total` 下溢。 | Phase 3 |
| **H-08** | VFS / `init` | `src/user/srv/init.c:682-688`, `src/user/srv/vfs_mount.c:484-500` | `virtio_diskd` 与 `ext2d`/`fat32d` 并发崩溃时，若 FS 先重启并通知 `vfsd`，`FS_OP_MOUNT` 因块驱动未就绪失败，随后 `virtio_diskd` 重启却不再触发重试，非根卷永久 `dead`。 | Phase 3 |
| **H-09** | `bcache` | `src/user/lib/bcache.c:200-209, 252-255, 319-323, 389-397` | 写回失败将 `valid` 置 0 却保留 `dirty=1` 且留在哈希表（`c9ecda5` 改为 `valid \|\| dirty` 留表），后续读会用旧盘覆写脏数据；且 LRU 尾脏块写回失败不跳过，导致全部后续未命中队头死锁。 | Phase 2 |
| **H-10** | `xv6fsd` WAL | `src/user/srv/xv6fs_log.c:267-272`, `src/user/srv/xv6fsd.c:1164-1232` | `xv6_log_end()` 提交 `write_head()` 失败未设 `needs_recover = 1`，可能丢失已落盘提交事务；`xv6_op_write()` 按编译期 `LOGBLOCKS` 而非盘上 `sb.nlog` 切块，且 `bcache` 失败会提交半分配块。 | Phase 2 |
| **H-11** | `ext2d` / `fat32d` | `src/user/srv/ext2d.c:1072-1092, 1137-1182, 1611-1663, 2459-2496`, `src/user/srv/fat32d.c:766-770, 1067-1093, 2437-2477` | `ext2` 未对齐目录 `i_size` 触发 `dir_add` 清空 block 0、`s_first_data_block==0` 覆写超级块、`fsck` 放行 `name_len==0` 幽灵项；`fat32` 放行 `0xE5` 首字节文件；两者 `op_write` 首块分配后失败跳过 `sync` 却 `commit_flush` 刷出孤儿并膨胀内存 `size`。 | Phase 2 |
| **H-12** | 驱动服务 | `src/user/srv/virtio_diskd.c:411-416, 512-573`, `src/user/srv/consoled.c:89-141`, `src/user/srv/uartd.c:100-124, 175-183` | `virtio_diskd` PCI cap 遍历无界且未校 `pci_notify` BAR 边界；`consoled` 满 512B 后继续抽干 `uartd` 并静默丢字节；`uartd` `tx_buf` 满时不探活已死 `pending_tx_rcvid` 导致新调用方遭 `EIPC_BUSY`。 | Phase 2 |

### 2.3 Medium / Low 关键项（一并纳入对应 Phase 闭环）

- **内核（Phase 1）**：RISC-V 开启 ASID 后新建页表/叶映射缺 `SFENCE.VMA`（M-01）；`printf()` 与并发 `panic()` 锁不对称（M-02）；`sys_pmem_free()` 隔离页永久泄漏且 `devmap_exit_cleanup()` 在无 `pmem_maps` 时未静默 DMA（M-03）；LoongArch `hal_dev_quiesce_dma()` 仅清 `PCI_COMMAND_MASTER` 及 `hal_irq_complete_on_hart()` 忽略 `hart`（M-04）；`topo_tier` 子进程 `BLOCKED_REPLY` 环路绕过（M-05）；`kfindpid()` 命中 `USED` 进程（M-06）；`growproc()` 负数下溢返回成功与 `sys_sbrk()` 模式校验（M-07）；`sys_exec`/`sys_execve` `argv[MAXARG]` 差一、`uargv==0` 读 `.text` 及 `STRVEC_MAX_PAGES`（L-01）；`copy*`/`uvm_resolve_kva` 先 `PGROUNDDOWN` 绕过页内 `p->sz`（L-02）；`ipc.c` 自调用错误码统一与 `sys_ipc_reply_recv` 先校 `unext_req`（L-03）；`kexec` 写 `p->name` 加锁、`forkret` 检 `killed(p)`、`printf.c` `LLONG_MIN` UB（L-04）。
- **存储与驱动（Phase 2）**：`xv6fsd` `xv6_log_recover_pending()` 后未执行 `xv6_ireclaim()`、超级块 `ninodes <= 65536`/重叠校验、WAL 禁止覆盖 `0..1` 及日志区、`xv6_op_write`/`trunc` 与 `ext2_op_trunc` 拒绝对 `T_DIR` 操作（M-08）；`fat32d` `op_unlink` 忽略 `fat32_free_chain` 错误、`op_trunc` 同步失败虚构全零读、`fsck` 漏校 `..`、`nclus < 0x0ffffff5U` 上限、FAT 写保留高 4 位（M-09）；`virtio_diskd` `MAX_WAITERS` 改为 2 的幂（128）与 DMA 指针 `volatile`、`uartd` 补 `io_fence()`、`consoled` `PING` 先 `ipc_loop_flush()`（M-10）。
- **VFS 与 `init`（Phase 3）**：`init.c` 将可选 `ext2d`/`fat32d` 与 `vfsd` 强依赖解耦及 `reopen_init_stdio()` 重试（M-11）；`handle_getdents()` 对 `n ∈ [1..16]` 返回 `-1`、`vfs_do_umount()` 在 `FS_ERR_BUSY` 时保留 `mtable` 状态、`handle_exec_read()` 32 位 `off + n` 溢出检查、`handle_hook_fork()` 避免对已死根卷做冗余重挂和旧 `cpid` FD 泄漏（M-12）；`vfsd` 拒收 `rcvid == 0` 单向请求、补齐 `ROOTDEV == BLK_VOL_XV6` 等 `_Static_assert`（M-13）。

---

## 三、分阶段详细改造方案

> 建议每个 Phase 对应 1 个独立 PR（或 1–2 个原子提交），严格按 **Phase 1 → Phase 2 → Phase 3 → Phase 4 → Phase 5 → Phase 6** 顺序推进。

---

### Phase 1：内核并发、中断、调度与 VM 边界止血

**目标**：消除内核级死锁、调度饿死、PLIC 中断卡死、跨代次 IRQ 注入及 VM/syscall 边界漏洞。**不做结构性大搬迁**。

#### 具体改动设计

1. **修复 C-01（`do_fork` AB-BA 死锁）** — `src/kernel/core/proc.c:536-545`
   - 将 `ipc_proc_fork(p, np)` 移至 `release(&np->lock)` 之后、`proc_notify_fork(p->pid, pid)` 之前。
   - **安全性证明**：此时 `np->state == USED` 且 `np->parent == 0`，不会被调度器选中；`do_ipc_grant_cap()` 即使按猜测的 `rcvid` 锁住 `np` 也会因 `np->state != BLOCKED_REPLY` 立即返回 `EIPC_DEAD` 且不触碰 `np->ipc_caps[]`；`p == myproc()` 单线程不会并发修改自身能力表。
   - 保留 2 行注释说明 `ep->lock -> p->lock` 锁序约束。

2. **修复 H-01（`scheduler` 饿死 `initproc`）** — `src/kernel/core/proc.c:854-860`
   - 将 `if(sup_ready) start = 0;` 改为 `if(sup_ready) start = (int)(initproc - proc);`。
   - 逻辑极简（1 行改动），且若 `initproc` 恰好被他核抢走，循环仍会自然顺延扫完整个 `proc[]`，不引入任何新锁。

3. **修复 H-02（RISC-V PLIC SMP 中断永久卡死）** — `src/kernel/arch/riscv/plic.c`、`src/kernel/dev/irq.c:182-191`
   - `plic_disable_irq(irq)`：先置 `*(volatile uint32 *)(PLIC + irq * 4) = 0; io_fence();`，再清所有已启动核的 `PLIC_SENABLE`（阻止在清 `SENABLE` 过程中被他核新认领）。
   - `plic_complete_on_hart(hart, irq)` 与 `plic_complete(irq)`（统一转发给 `plic_complete_on_hart(cpuid(), irq)`）：
     - 在 `plic_lock` 保护下检查 `(plic_enabled_mask & (1ULL << irq)) == 0`。
     - 若该 IRQ 已被禁用：确保其 `PLIC_PRIORITY == 0`（`0 > threshold(0)` 恒为假，任何核都无法再 `claim`），临时打开 `PLIC_SENABLE(hart)` 对应位 -> `io_fence()` -> 写 `PLIC_SCLAIM(hart) = irq` -> `io_fence()` -> 调 `plic_sync_hart_locked(hart)` 恢复禁用位。
     - 若处于启用态：直接写 `PLIC_SCLAIM(hart) = irq`。
   - `irq_disable_locked(irq)`：调整为**先 `hal_irq_disable(irq)`，再 `hal_irq_complete_on_hart(claimed_hart, irq, 0)`**。双架构语义一致（LoongArch 先掩码再清挂起位且 `reenable=0`），彻底关闭二次认领窗口。
   - 锁序校验：`irq_lock -> plic_lock`（叶子锁），`devintr()` 调 `plic_complete()` 无外层锁直接取 `plic_lock`，无环。

4. **修复 H-03（`ipc_ep_notify` 跨代次注入与 `exec` 丢通知）** — `src/kernel/ipc/ipc.c:525-532, 809-831`、`src/kernel/dev/irq.c:313`、`src/kernel/include/defs.h`
   - 将 `ipc_ep_notify(ep, bits)` 改为 `ipc_ep_notify(struct ipc_endpoint *ep, uint64 ep_gen, uint64 bits)`，在 `ep->lock` 内校验 `ep_gen != 0 && ep->receiver != 0 && ep->receiver_epoch == ep_gen`。
   - `irq_dispatch()` 传入 `irq_routes[irq].ep_gen`。
   - 删除 `ep_reset_receiver_image()` 末尾（`ipc.c:828-831`）第二次加锁清空 `ep->notify_pending = 0` 的冗余代码（旧代次 IRQ 已被 `ep_gen` 物理隔离，不再误清合法的新代次 `CAP_N` 通知）。

5. **内核边界与硬件可移植性加固（M-01 ～ M-07、L-01 ～ L-04）**：
   - **RISC-V ASID 新建映射屏障（M-01）**：在 `uvm_walk_l0()` / `walk()` 分配新中间页表页写 `*pte = PA2PTE(pt) | PTE_V` 前后或新叶映射完成后，在 `arch/riscv/riscv.h` 中将 `hal_tlb_notify_map(p, va)` 设为必要时的 `sfence.vma va, asid`（或在 `uvm_walk_l0` 发布新中间页表后标记 `tlb_stale_cpus` / 执行 `sfence.vma`），并在 `arch/riscv/trap.c` 补 8 行只读校验的 stale-TLB 刷新兜底（对称于 LoongArch `la_refresh_stale_tlb`），以最小开销保证真实弱序 RV64 硬件正确性。
   - **`printf()` 锁对称性（M-02）**：`src/kernel/core/printf.c:77, 137` 用局部变量 `int locking = (__atomic_load_n(&panicking, __ATOMIC_ACQUIRE) == 0);` 配对加解锁；`printint` 改 `buf[24]` 与 `x = -(unsigned long long)xx;`。
   - **DMA 静默与隔离页回收（M-03 / M-04）**：
     - `devmap_exit_cleanup(p)` 在撤销 `DEV_ID_BLK0` 时无条件调 `hal_dev_quiesce_dma()`（幂等）。
     - `pmem.c` 为每进程新增固定数组记录 `sys_pmem_free()` 暂缓释放的物理页（上限 `PMEM_MAX_PAGES`，无需动态分配，且计入已用配额防 DoS 耗尽内存），在最后一个映射释放或 `pmem_cleanup()` 确认 `hal_dev_quiesce_dma() == 0` 时一并 `kfree()`。
     - LoongArch `hal_dev_quiesce_dma()` 在清除 `PCI_COMMAND_MASTER` 的基础上，若能识别已配置的 VirtIO PCI common-cfg BAR（或记录 PCI 设备位置），优先尝试复位并保持原有 ECAM 静默兜底（同时扫描多 function）；在 `hal_irq_complete_on_hart()` 注释并限定仅当前核清 `COREISR`（防未来多核路由误用）。
   - **进程与系统调用边界（M-05 ～ M-07、L-01 ～ L-04）**：
     - `kproc_set_tier(child_pid, tier)`（M-05）：限制仅 `initproc` 可为子进程定级（普通用户多进程子拓扑走各自 `pid == 0` 自定级，彻底杜绝父持 `BLOCKED_REPLY` 构造环路；需核对 `ipctest` 中 `[14/14]` 是否测试非 `init` 调 `proc_set_tier(child_pid, ...)`——若测试覆盖该用法，则改为在 `do_ipc_send`/`kwait` 拒绝目标正 `BLOCKED_REPLY` 等待自己的边，仅需 4 行且不破坏既有测试！）。
     - `kfindpid()` 增加 `&& p->state != USED`（M-06），并在 `kexec()` 更新 `p->name` 时持 `p->lock`（L-04）。
     - `growproc()` 在 `n < 0 && dec > sz` 时返回 `-1`；`sys_sbrk()` 校验 `t == SBRK_EAGER || t == SBRK_LAZY`（M-07）。
     - `sys_exec` / `sys_execve` 修正 `argv[MAXARG + 1]`、校验 `uargv != 0`、`STRVEC_MAX_PAGES` 改为 `(2 * USERSTACK)`（L-01）。
     - `copyin`/`copyout`/`copyinstr`/`uvm_resolve_kva` 向 `vmfault`/`vmfault_proc` 传未取整 `va` 而非 `va0`（L-02）。
     - `do_ipc_send()` 先检 `ep->receiver == self` 再检 `topo`（统一返 `EIPC_BUSY`）；`sys_ipc_reply_recv()` 在派发 reply 前先校验 `unext_req != 0`（L-03）；`forkret()` 返回用户态前加 `if(killed(p)) kexit(-1);`（L-04）。

#### 验证与新增回归用例

- 在 `src/user/tests/ipctest.c` 新增：
  1. 并发 `fork()` + `ipc_grant_cap()` 猜测 `rcvid` 压力测试（回归 C-01，确保不死锁）；
  2. `ipc_reply_recv(..., unext_req=0)` 与自调用错误码校验。
- 在 `src/user/tests/usertests.c`（或 `envtest`/`fdtest`）校验 `sbrk(-huge) == SBRK_ERROR`、`exec(path, 0) == -1`、`32` 参数 `execve`。
- **门禁**：双架构 `kernel/kernel` + `fs.img` + `check_repo.py` + `make test-parallel SUITES="microkernel smp test_baseline error"`。

---

### Phase 2：存储引擎、块缓存与外设驱动止血

**目标**：彻底根除 `ext2d`/`fat32d`/`xv6fsd`/`bcache`/`virtio_diskd`/`consoled`/`uartd` 的数据损坏、死循环、丢字节和死锁问题。

#### 具体改动设计

1. **修复 H-09（`bcache.c` 写回失败状态机与 LRU 队头死锁）** — `src/user/lib/bcache.c`
   - 建立清晰单调的不变量注释：**任何 `dirty == 1` 的缓冲区必须始终保持 `valid == 1`**（缓存中保存的是最新待落盘数据），绝不允许出现 `valid == 0 && dirty == 1` 分裂态。
   - `bcache_get()` 淘汰循环（`L199-219`）：若 `b->dirty` 写回失败，保留 `b->valid = 1; b->dirty = 1;` 且 **continue 跳过 `b`**，继续向前找下一个 `refcnt == 0` 的干净（或可写回）槽位；仅当全表均不可淘汰时才返回 `0`。
   - `bcache_write()`（`L252`）与 `bcache_flush()`（`L319`）：
     - `bcache_flush()` 失败时保留 `b->valid = 1; b->dirty = 1;`（不擦除内存数据，由调用方置 `faulted` 并在卸载/重置时 `bcache_invalidate`）；
     - `bcache_write()` 失败时：若原本 `!b->dirty`（直写路径如 `xv6_log` `write_head`），置 `b->valid = 0; b->dirty = 0;` 并由 `bcache_relse` 移出哈希表放 LRU 尾；若原本 `b->dirty`，保留 `valid = 1, dirty = 1`。
   - `bcache_write_contig()` 失败路径（`L356-363`）：将已 unhash 的无效空闲槽位同时 `list_unlink` + `list_insert_tail` 放回 LRU 队尾，避免优先淘汰有效热块。

2. **修复 H-10 & M-08（`xv6fs_log.c` & `xv6fsd.c`）**
   - `xv6fs_log.c:267-272`：提交 `write_head(lg) < 0` 后，必须设置 `lg->needs_recover = 1; bcache_invalidate(lg->bc);`（与 `install_trans` 失败路径对称），确保已落盘提交头在驱动重启后必然重放。
   - `xv6fs_log.c:44`：`read_head()` 拒绝 `bno < 2` 或落在 `[lg->start, lg->start + lg->nlog)` 日志区内部的块号。
   - `xv6fsd.c`：
     - `xv6_op_write()` 中 `max_tx` 按 `min(LOGBLOCKS, sb.nlog - 1)` 计算；且在单块循环中若 `xv6_bmap()` 已分配块而后续 `bcache` 失败，将 `xlog.err = 1` 并中止提交（防半分配块落盘）。
     - `xv6_op_write()` 与 `xv6_op_trunc()` 校验 `xi->type == T_FILE`（拒绝对目录写/截断）。
     - `xi_ensure_valid()` / `xi_load()` 触发 `xv6_log_recover_pending()` 成功后追加一次 `xv6_ireclaim()`，防止提交后 `install_trans` 失败遗留 `nlink == 0` 孤儿 dinode（并在 `validate_superblock()` 校验 `ninodes <= 65536`、32 位无回绕、以及 `log`/`inode`/`bmap` 元数据区间互不重叠且 `>= 2`）。

3. **修复 C-03 & H-11a（`ext2d.c`）**
   - **消除 32 位偏移回绕（C-03）**：`ext2_find_dirent`、`ext2_check_dir_empty`、`ext2_dir_add`、`ext2_fsck_volume`、`ext2_readdir_to_grant` 全部改用 `uint64 off`（或按逻辑块号 `uint blk = 0; blk < nblks; blk++`）遍历目录，彻底根除 `i_size > 0xfffffc00U` 死循环。
   - **目录对齐与超级块校验（H-11）**：
     - `ext2_validate_super()` 强制 `sb->s_first_data_block == 1`（`block_size == 1024`）并在 `ext2_validate_group()` 禁止 `bg_block_bitmap`/`bg_inode_bitmap`/`bg_inode_table` 覆盖块 `1`（超级块）或块 `2`（组描述符）。
     - `ext2_dir_add()` 在追加新目录块前使用 `uint new_blk = (uint)(((uint64)dei->size + ext2fs.block_size - 1) / ext2fs.block_size);`，绝不覆盖已有 block 0；且失败时回滚 `dei->size` 并调用 `ext2_fail_metadata_io()`。
     - `ext2_fsck_volume()`：① 修复 `ddi.i_size % block_size != 0`（对齐到有效目录块边界并递增 `repairs`）；② 清除 `de->inode != 0 && de->name_len == 0` 幽灵目录项；③ 对缺失 `.` / `..` 仅在真实存在时计入 `fsck_nlink`（或直接写回/标记修复计数，不虚构 `nlink`）。
     - `ext2_op_trunc()` 增加 `if(ei->type != T_FILE) return FS_ERR_ISDIR;`。
     - `ext2_op_write()`：记录 `uint old_size = ei->size; int allocated = 0;`；仅在 `tot > 0` 且 `ext2_sync_inode(ei)` + `ext2_commit_flush()` 均成功后生效，失败时恢复 `ei->size = old_size`（在 `tot == 0 && allocated` 时直接调用 `ext2_fail_metadata_io()` 熔断并让下次 `fsck` 回收，绝不静默刷出孤儿位图）。

4. **修复 C-04 & H-11b & M-09（`fat32d.c`）**
   - **修复 `0x00` 哨兵越界分配（C-04）**：改造 `fat32_alloc_dir_slots()`：
     - 扫描期间若在遇到 `0x00` 之前找到连续 `count` 个 `0xe5` 槽位，直接复用返回（不触碰尾部哨兵）；
     - 一旦遇到第一个 `0x00` 槽位，将其视为**目录逻辑末尾**（不再被后续陈旧非零字节打断），将紧接的连续 `count` 个槽位（跨簇时按需 `fat32_append_cluster` 获取清零新簇）纳入 `offs_out[]`；
     - **关键防回归细节**：若分配消耗了原 `0x00` 槽且最后一个槽位位于该簇末尾之前，立即把紧随其后的下一个 32 字节槽首字节写成 `0x00`（保证原 `0x00` 之后的陈旧字节绝不会暴露为幻影文件！）。
   - **拦截 `0xE5` 首字节（H-11b）**：在 `fat32_name83()`（`L766`）或 `fat32_is_plain_lower83()` 中拒绝 `(uchar)name[0] == 0xe5`，使之走 LFN 路径并用纯 ASCII 短别名落盘。
   - **写/删/截断一致性与 `fsck` 补齐（H-11b / M-09）**：
     - `fat32_op_write()`：仅在 `fat32_sync_node()` + `fat32_commit_flush()` 成功后更新内存 `fn->size`，`tot == 0` 且已分配首簇失败时调用 `fat32_fail_metadata_io()`。
     - `fat32_op_unlink()`：检查 `fat32_free_chain()` 返回值，失败则调 `fat32_fail_metadata_io()` 并返回 `FS_ERR_IO`；`fat32_free_after()` 首步读写失败也同步置 `faulted`。
     - `fat32_op_trunc()`：`fat32_free_chain()` 已清零 `first_clus` 后若 `fat32_sync_node()` 失败，**不再恢复 `fn->size = old_size`**（保持 `size == 0` 防后续读出伪造全零）。
     - `fat32_parse_bpb()` 增加 `fs->nclus >= 0x0ffffff5U` 拒绝上限；`fat32_write_fat()`/`fat32_link_fat_pair()` 读改写保留高 4 位；`fat32_fsck_volume()` 增加 `..` 簇号校验修复（根目录子目录为 `0`，普通子目录为父簇号）。

5. **修复 H-12 & M-10（`virtio_diskd.c` / `consoled.c` / `uartd.c`）**
   - `virtio_diskd.c`：`pci_map_bar_cap()` 增加 `size` 参数校验 `off + size <= bar_sz[bar]`；`vt_notify_queue0()` 校验目标偏移在通知 BAR 内；PCI cap 遍历检查 `PCI_STATUS_CAP_LIST`、掩码 `cap & ~3U`、边界 `cap + 16 <= 0xff` 及最多 48 步上限；BAR 复用校验 `existing + map_sz >= existing` 且不与既有 `bar_pa[]` 重叠；`MAX_WAITERS` 改为 `128`（2 的幂）；`vq_used` / `meta_page` 关键字段加 `volatile`；`free_chain()` 加 `VQ_NUM` 步数上限。
   - `consoled.c`：`pull_uart_rx()` 先计算剩余空间 `avail = INPUT_BUF_SIZE - (console_e - console_r)`，若 `avail == 0` 立即停止拉取，并将单次 `grant.len` 限制为 `min(sizeof(raw), avail)`，同时在 `handle_read_poll()`/`handle_read_consume()` 消费数据腾出空间后尝试再拉取一次 `uartd` 残留输入；`CONSOLE_OP_PING` 在调 `pull_uart_rx()` 前先调 `ipc_loop_flush(&srv_loop)`；校验 `grant_len[0] <= 0x7fffffffU`。
   - `uartd.c`：`handle_write()` 在 `pending_tx_rcvid != 0` 且 `tx_buf` 已满时，执行 0 字节 `ipc_grant_read(pending_tx_rcvid, 0, stage, 0, 0)` 探活，遇 `EIPC_DEAD` 立即清理 `pending_tx_rcvid` 放行新调用方；在 `service_uart_hw()` 的 UART MMIO 读写与 `irq_ack()` 之间补 `io_fence()`；校验 `grant_len[0] <= 0x7fffffffU`。

#### 验证与新增回归用例

- 在 `src/user/tests/bcachetest.c` 新增写回失败后 `bcache_get()` 跳过脏尾槽及不产生 `valid==0 && dirty==1` 的单元测试。
- 在 `src/user/tests/fscktest.c` / `fsioerrtest.c` 新增 FAT32 含尾随脏字节的 `0x00` 目录创建 LFN 文件、`ext2` 非对齐/超大 `i_size` 容错、写失败不膨胀 `size` 测试。
- **门禁**：双架构 `make test-parallel SUITES="microkernel fsck ext2 fat32 persist crash"`。

---

### Phase 3：用户态 VFS 与 `init` 监管自愈止血

**目标**：根除 `/` 永久锁死、`init` 误杀健康服务、重叠挂载失联、`vget` 虚假 OOM、`vfsd` 越界读及并发重启僵死。

#### 具体改动设计

1. **修复 C-02（`vfs_remount_root` 永久锁死）** — `src/user/srv/vfs_mount.c:501-573`、`src/user/srv/xv6fsd.c`
   - 保持 `root->gen` 在整个重挂准备阶段不变，改由 `recover_ctx` 承载候选 `new_gen`（与 `vfs_recover_mount_one` 对齐，为 Phase 6 合并做铺垫）。
   - 仅当 `new_root_vp` 和 `new_root` 全部构造完成后才原子提交 `root->root = new_root; root->gen = new_gen; root->dead = 0;`。
   - `FS_ERR_BUSY` 快速返回分支（`L519-523`）必须增加 `&& root->root->d_mnt_gen == root->gen` 校验，绝不对代次不匹配的旧 `old_root` 清除 `dead`。
   - 同步为 `xv6fsd.c` 补极简 `.unmount`（仅在所有 `vfs_refs == 0` 时允许，供重挂中途失败回滚时复位 `srv->mounted = 0`；正常业务路径 `vfs_do_umount` 仍拒绝卸载根挂载）。

2. **修复 H-04、H-08 & M-11（`init.c` 监管逻辑）** — `src/user/srv/init.c`
   - **依赖检查前置（H-04）**：在 `recover_one_service(id)` 入口、**递增 `svc_crash_streak[id]` 与退避休眠之前**，先检查 `if(!service_deps_ready(id)) return;`（并在 `service_deps_open(id)` 失败时才关端点）。彻底杜绝等待底层依赖期间消耗熔断额度。
   - **块驱动重启联动非根卷重试（H-08）**：当 `SVC_BLK` 成功重启且 `svc_pids[SVC_VFS] > 0` 时，若 `SVC_EXT2` 已存活则补发 `VFS_NOTIFY_EXT2_RESTART`，若 `SVC_FAT32` 已存活则补发 `VFS_NOTIFY_FAT32_RESTART`（且在 `vfs_recover_mount()` 中仅对 `mnt->dead == 1` 的挂载生效，对健康挂载天然幂等无副作用）。
   - **可选 FS 与 `vfsd` 解耦 + `stdio` 重试（M-11）**：`service_deps_open(SVC_VFS)` 仅强依赖 `SVC_CONSOLE` 与 `SVC_XV6FS`；`launch_vfsd()` 允许 `SVC_EXT2`/`SVC_FAT32` 为 `-1`（给 `vfsd` 传 `-1`，`vfs_fs.c:11-18` 已原生支持）；增加 `init_stdio_ok` 标记，若 `reopen_init_stdio()` 失败则在 `SVC_XV6FS` 恢复后及启动 `sh` 前自动重试。

3. **修复 H-05（禁止重叠挂载遮蔽子挂载 + `..` 穿越）** — `src/user/srv/vfs_mount.c:699-710, 947-982`
   - 在 `vfs_do_mount()` 校验挂载点时增加 `|| d_subtree_has_mount(mp)`，正式启用 `vfs_dcache.c:415` 既有的死函数。
   - 在 `namex_dentry()` 的 `is_dotdot` 分支获取 `par = dget(cur->d_parent)` 后，补上 `while(par->d_mounted != 0 && par->d_mounted->state == MOUNTED && par->d_mounted->root != 0)` 下钻循环，防止 `..` 落入被覆盖的底层目录。

4. **修复 H-06（`vget()` 满时淘汰空闲 LRU dentry）** — `src/user/srv/vfs_fs.c:45-73`、`src/user/srv/vfs_dcache.c`
   - 新增 12 行辅助函数 `d_evict_one_lru(struct mount *skip_mnt)`：从 `dentry_lru_head.d_lru_prev` 反向找第一个不属于 `skip_mnt` 的空闲叶 dentry 执行 `d_kill_leaf_cascade(d, 1, 1)`。
   - 当 `vget()` 首次扫描 `vtable[NVNODE]` 未找到空闲槽时，循环调用 `d_evict_one_lru(recover_ctx.active ? recover_ctx.mnt : 0)` 直到释放出至少一个空闲 `vtable` 槽或 LRU 彻底为空。
   - **严格兼容 `svcrecovertest` `[7b]`**：在 `[7b]` 测试中所有 288 个 dentry 均为被钉住的祖先/子进程 `cwd`（LRU 为空），因此 `[7b]` 依然确定性触发 `err=-17 queued=2 fresh=1` 并验证回滚，不破坏既有测试断言！

5. **修复 H-07、M-12 & M-13（`vfsd` 边界与生命周期）**
   - **下游字节数上限校验（H-07）**：`handle_getdents`、`handle_read`、`handle_write`（含控制台和常规文件）、`handle_exec_read`、`console_step_read` 在 `r > 0` 后一律校验 `(uint32)r <= chunk`（或 `<= ask`），超界直接视为后端 I/O 错误返回 `-1`。
   - **其余边界（M-12 / M-13）**：
     - `handle_getdents()`：当 `chunk <= FS_DIRENT_HDR_SIZE` 且 `total == 0` 时返回 `-1` 而非 `0`。
     - `vfs_do_umount()`：在调用 `fs_unmount_volume(mnt)` 成功（或 `mnt->dead`）之后再永久 `memset(mnt, 0)`；若后端异常返 `FS_ERR_BUSY`（说明仍有未回收 pin），不清空 `mtable[]` 而恢复挂载点链接并返回 `-1`（或先 `d_shrink_mount` 确保所有 dentry 已 `FORGET` 再调 `fs_unmount_volume`，使正常路径永不触发失同步）。
     - `handle_exec_read()`：`off > 0xffffffffULL || n > STAGE_SZ || off > 0xffffffffULL - n`（同时在 `src/kernel/core/exec.c:116, 171` 同步收紧）。
     - `handle_hook_fork()`：先查 `parent = find_proc(ppid)`，分配 `child` 槽时若已存在旧 `cpid` 先清理旧 `ofile[]`/`cwd`，且当 `parent != 0 && parent->cwd != 0` 时直接 `dget(parent->cwd)`，不再先调用 `vfs_root_dentry()` 触发多余的根卷重挂 IPC。
     - `vfsd.c` 主循环拒绝 `req.rcvid == 0` 的非通知单向请求；在 `vfs_internal.h` 增补 `ROOTDEV == BLK_VOL_XV6` / `EXT2DEV == BLK_VOL_EXT2` / `FAT32DEV == BLK_VOL_FAT32` 与操作码区间互不重叠的 `_Static_assert`。

#### 验证与新增回归用例

- 在 `src/user/tests/svcrecovertest.c` / `tests/mount_lifecycle/cmds.sh` 新增：
  - 先挂 `/a/b` 再尝试挂 `/a` 必须被拒绝；
  - `getdents(fd, buf, 16) == -1`；
  - `NVNODE` 高压下同时保留空闲 LRU dentry 仍可正常 `open`/`lookup`；
  - 并发杀 `virtio_diskd` + `ext2d` 后挂载仍可自动恢复。
- **门禁**：双架构 `make test-parallel SUITES="microkernel mount_lifecycle semantics remount_io mount_storm fsck"`。

---

### Phase 4：文件系统与驱动服务大瘦身（净削减 ~1,000–1,250 LOC）

**前提**：Phase 1–3 已全绿合并。**本阶段原则：纯结构重构、零协议/行为变化**。

#### 具体瘦身蓝图

1. **增强共享 `fs_server` 框架（`src/user/srv/fs_server.{h,c}`）** — **净省 ~360–460 LOC**
   - **统一 `readdir` 分批器**（`struct fs_readdir_buf` + `fs_readdir_emit()` + `fs_readdir_finish()`）：收口 `xv6fsd.c` / `ext2d.c` / `fat32d.c` 三份完全相同的 `readdir_batch[BLK_BSIZE]`、`*_readdir_flush()`、`staged_off` 和越界判断（~150 LOC）。
   - **统一节点表头与公共操作**（`struct fs_node_hdr { int used; uint64 inum; uint64 vfs_refs; short type; short major; short minor; short nlink; uint size; }` 作为 `xv6_inode` / `ext2_inode` / `fat32_node` 首成员）：
     - 提供 `fs_node_find` / `fs_node_find_pinned` / `fs_node_alloc` / `fs_node_free` / `fs_node_fill` 与通用 `stat`/`forget` 回调包装，外加 `fs_server_main(argc, argv, &ops, &blk_cap)` 与公共 `fs_min_u` / `fs_bit_{test,set,clear}` 内联工具（~250 LOC）。
   - **共享非日志卷脏位生命周期引擎**（`fs_dirty_ops` 约 80 行，位于 `fs_server.c` 或独立小模块 `fs_dirty.c`）：
     - 统一 `ext2d.c` 与 `fat32d.c` 逐行雷同的 `mount`（载入元数据 -> 检洁净位 -> 必要时 `fsck` -> 挂根 -> 标脏 -> flush）、`unmount`（忙检 -> 回收 `nlink==0` -> 标洁净或错误 -> flush -> invalidate）、`teardown`、`fsck` 与 `fail_metadata_io` 状态机（~140 LOC）。
     - 同步去掉 `ext2_op_mount` / `fat32_op_mount` 末尾无意义的 `bcache_invalidate(&bc)`（保留热元数据缓存，降低首次访问 I/O）。

2. **`ext2d.c` 内部去重与拆出 `ext2_fsck.c`** — **净省 ~280–350 LOC，单文件由 2,579 行降至 ~1,500 行**
   - 用两个短小的深度参数化递归函数替代 5 处重复的 1/2 级间接块代码（436 行 -> ~180 行）：
     - `ext2_bmap_level(uint *slot_bno, uint idx, int depth, int alloc, int zero_data, uint *out)`（`depth = 0/1/2`）；
     - `ext2_free_level(uint bno, int depth)`（`depth = 0/1/2`）；
     - `ext2_fsck_walk_blocks(struct ext2_dinode *di, ..., int claim_and_repair)` 统一 `mark_reserved_inode` 与 `claim_inode_blocks`。
   - `ext2_op_create()` 的 4 处重复回滚合并为单一 `goto fail` 标签（~35 LOC）。
   - 将 `ext2_fsck_*`（~550 行）拆至 `src/user/srv/ext2_fsck.c`，与 `xv6fs_log.c` 保持一致的模块组织；在 `src/Makefile` 为 `_ext2d` 添加 `ext2_fsck.o` 并同步 `docs/compliance.md`。

3. **`fat32d.c` 内部去重与拆出 `fat32_fsck.c`** — **净省 ~160–200 LOC，单文件由 2,585 行降至 ~1,800 行**
   - 抽取 `fat32_next_clus(uint cur, uint *hops, uint *next_out)` 替代 6 处重复的 FAT 步进与环检测逻辑；淘汰仅 2 处调用的 `fat32_find_entry()`（并入短名扫描辅助函数）（~70 LOC）。
   - `fat32_fsck_volume()` 抽取 `fat32_fsck_drop_lfn()` 消除 7 处重复 LFN 清理样板（~35 LOC）。
   - `fat32_op_create()` 合并为单一 `goto fail`（~25 LOC）；`fat32_zero_cluster()` 改用 `static const uchar zero_block[BLK_BSIZE]` 避免在用户栈分配 1 KiB；删除 `T_DIR` 无用的 `dirent_off` 字段维护。
   - 将 `fat32_fsck_*`（~450 行）拆至 `src/user/srv/fat32_fsck.c` 并更新 `src/Makefile` 与 `docs/compliance.md`。

4. **驱动与 `bcache` / `xv6fsd` 轻量化** — **净省 ~140–180 LOC**
   - `virtio_diskd.c`：合并 32/64 位 BAR 探测、用循环统一 1/2 页 scatter-gather 描述符链、MMIO 队列配置复用 `write_reg64_split()`、删除未使用的 `pending_req.badge`（~60 LOC）。
   - `bcache.c`：删除 `bcache_flush()` 外层多余 `for(;;)` 二次全表扫描（~10 LOC，同时少扫一次表）。
   - `consoled.c` & `uartd.c`：抽取 5 行 `reply_status()` 消除 14 处重复 `struct ipc_reply_msg` 初始化（~40 LOC）。
   - `xv6fsd.c`：移除与 `fs_server.c` 重复的 `.`/`..` 判断，抽 `xv6_tx_abort()`（~25 LOC）。

- **验证门禁**：双架构 `make test-parallel SUITES="microkernel fsck ext2 fat32 persist crash public_vfs"` + `check_repo.py`。

---

### Phase 5：内核核心大瘦身（净削减 ~950–1,150 LOC）

**目标**：大幅降低内核 TCB 复杂度与重复维护面（`ipc.c` 1,809 → ~1,280 行；`proc.c` 1,217 → ~920 行；双架构 `vm.c` 公共部分收口至 `uvm.c`）。

#### 具体瘦身蓝图

1. **`src/kernel/ipc/ipc.c` 精简** — **净省 ~450–550 LOC（零 ABI 变更）**
   - **合并发送状态机**：删掉 `ipc_kcall_grant_common()` 中的死分支 `is_kgrant == 0`，抽取统一的 `ipc_send_core(self, ep, is_call, nonintr, check_topo, ep_gen, ngrants, max_caps)`（~85 行），由薄封装 `do_ipc_send()`（用户 `copyin`/`copyout`）和 `ipc_kcall_common()` 共享（~140 LOC）。
   - **合并唤醒与能力增减样板**：
     - 抽出 `wake_blocked_proc_locked(struct proc *p, int ret)` 替代 12 处复制的唤醒清场代码（~70 LOC）；
     - 合并 `ep_hold_caps_locked` + `ep_drop_caps_locked` 为 `ep_adjust_caps_locked(ep, rights, delta)`，并抽出 `ep_install_cap_locked()` 统一 `cap_mint` 与 `grant_cap`（~75 LOC）；
     - 统一 `do_ipc_recv_inner()` 7 处返回分支的 `handoff_peer` 清理（单出口，杜绝 `noff` 失衡，~35 LOC）；
     - 将 `sys_ipc_send/call/call_caps/call_grant` 收口到 `sys_ipc_send_common()`，并删掉仅单调用点的 `do_ipc_recv`/`do_ipc_reply` 包装（~65 LOC）；
     - 在 `struct proc` 中把可零初始化的 IPC 字段归入 `struct proc_ipc`（剔除单调 `ipc_reply_gen`），删除与 `ipc_nonintr` 严格冗余的 `ipc_kgrant` 字段，新增 `ipc_proc_exit(p)` 避免 `kexit()` 先 `ep_reset_receiver_image` 再立刻 `close_caps` 的多余工作（~80 LOC）。
   - *可选增强（需确认是否愿意小调系统调用表）*：若允许把 `SYS_ipc_call` / `SYS_ipc_call_grant` / `SYS_ipc_call_caps` 合并为统一 6 参数 `SYS_ipc_call(cap, req, resp, grants, ngrants, max_caps)` 并在 `ulib.c` 保留既有 C 包装接口，可再省 ~110 LOC；**默认 Phase 5 采用零 ABI 变更版**。

2. **`src/kernel/core/proc.c`、`sysproc.c` 与死代码清理** — **净省 ~200–240 LOC**
   - 彻底清理 0 调用遗留函数与声明：`either_copyout` / `either_copyin`（`proc.c`）、`wakeup_idle_cpus`（`proc.c`）、`try_acquire`（`spinlock.c`）、`early_uart_puts`（`early_uart.c`）、`strncpy`（`string.c`）及 `riscv.h`/`loongarch.h` 中未使用的只读 CSR 封装（~130 LOC）。
   - `scheduler()` 去重两段完全相同的 `RUNNING`/`swtch`/清理块（~30 LOC）；抽 `proc_release_mm(p)` 统一 `freeproc()` 与 `kexit()`（~15 LOC）。
   - `proc_hooks` 抽取 `proc_hook_snapshot()` + `proc_hook_rpc()`（~55 LOC），并将约 115 行独立迁入 `src/kernel/core/proc_hook.c`（使 `proc.c` 保持单一职责且 < 950 行）。
   - `sysproc.c` 合并 `sys_exec` + `sys_execve` 为 `do_sys_exec(int has_env)`（~20 LOC），并将 `path[MAXPATH]`（512 B）移入 `strvec_arena`、压缩 `kexec` 栈上临时数组，为 4 KiB 内核栈直接腾出 **~800–1,000 B** 安全余量。

3. **正交权限表与 VA 区间分配器去重（`irq.c` / `devmap.c` / `pmem.c`）** — **净省 ~170–200 LOC**
   - 新增约 45 行的内部通用 `struct proc_auth_table`（可放在 `src/kernel/dev/devmap.c` 或独立小头），由 `irq.c`（`irq_auth` 实例）与 `devmap.c`（`dev_auth` 实例）各自持有独立正交表实例——既严格遵守"不污染 `ipc_cap`"红线与原锁序，又消除 ~110 行逐行拷贝代码。
   - 新增约 25 行共享带保护页 VA 区间分配器，替代 `devmap_alloc_va()`（41 行）与 `pmem_alloc_va()`（41 行），消除 ~55 行重复。
   - 收窄 `irq_route_bound()`/`irq_authority_grant()` 为 `static`，统一 `range_within()` 辅助宏。

4. **双架构 VM 彻底收口至 `src/kernel/mm/uvm.c`** — **净省 ~180–210 LOC**
   - 将 `arch/riscv/vm.c` 与 `arch/loongarch/vm.c` 高度重复的 `walk()`、`mappages()`、`freewalk()` 上收至 `uvm.c`（复用 `VM_PT_TOP_LEVEL`、`VM_PA2KVA` 与统一对齐检查），并合并 `uvm_walk_l0()` + `uvm_skip_unmapped()` 为单遍 `uvm_walk_l0_or_skip()`（~130 LOC）。
   - 统一 `copyin()`/`copyout()`/`copyinstr()` 与 `uvm_resolve_kva()`，消除多余 `vmfault()`/`cow_alloc()` 薄包装；`exec.c:426` 改用 `VM_PA2KVA(pa)` 消除 `#ifdef ARCH_LOONGARCH`；清理 `arch/loongarch/extioi.c` 冗余 `extioiinit` 包装；`kernel/core/string.c` 补 `u64_alias`（对齐 `ulib.c` 防严格别名隐患）（~65 LOC）。

- **验证门禁**：双架构 `kernel/kernel` + `fs.img` + `check_repo.py`（核验 8/8 内核 ELF 符号门禁 + ABI 纯洁性）+ `make test-parallel SUITES="microkernel smp test_baseline error"`。

---

### Phase 6：用户态 VFS、`init`、`ulib` 瘦身与文档同步（净削减 ~830–1,030 LOC）

#### 具体瘦身蓝图

1. **`vfs_mount.c` 合并双轨恢复与日志精简** — **净省 ~225–275 LOC**
   - 用单一事务式 `vfs_recover_mount_common(struct mount *mnt, int is_root)` 替代平行的 `vfs_remount_root()` + `vfs_migrate_root_skeletons()` 与 `vfs_recover_mount_one()` + `vfs_skel_plan_*`（同时修复 M-08 根骨架遇到瞬态错误永久降级 `DFLAGS_UNBACKED`）。
   - 抽取公共 `vfs_console_write(buf, len)` 供 `vfsd.c` 与诊断日志共享，精简 75 行手写字符串拼接为紧凑辅助函数，**严格保留 `tests/microkernel/run.sh:45` 断言的精确输出格式** `"vfsd: recover fail fstype=... dev=... stage=plan_build err=... queued=... fresh=..."`（零破坏测试）。

2. **`vfs_fs.c` / `vfsd.c` / `vfs_dcache.c` 样板压缩** — **净省 ~250–315 LOC**
   - `vfs_fs.c`：抽取 `fs_vnode_rpc()` 与 `fs_ctrl_rpc()` 收口 12 个高度重复的 RPC 包装（~150–190 LOC），顺手清理 `fs_read` 上无意义的 `FS_ERR_NOSPC` 重试。
   - `vfsd.c`：抽取 `lookup_vfile(pid, fd, req_readable, req_writable)` 替代 7 处重复校验，合并 7 个单路径薄处理函数（~75 LOC）。
   - `vfs_dcache.c`：移除冗余 `d_ensure_init()`（`main` 已先调 `dcache_init()`），合并重复的反向 LRU 扫描循环（~35 LOC）；删除 `src/include/file.h` 未使用的 `major`/`minor`/`mkdev`。

3. **`init.c` 改为表驱动监管** — **净省 ~180–230 LOC（784 → ~560 行）**
   - 用单一声明式 `struct svc_desc svcs[SVC_COUNT]` 收口 `svc_names[]`、`svc_tiers[]`、5 个 `launch_*()`、`launch_service_by_id()`、`notify_vfs_service_down()`、`service_deps_open()`、`service_deps_ready()` 及重启通知 `if` 链。
   - 依赖检查直接用位掩码（`req_deps_mask` / `opt_deps_mask`），使 7 服务的拓扑与能力装配在一张表里一目了然，删除重复 `if(console_alive())`（`L747-748`）及单点薄封装。

4. **`src/user/lib/ulib.c` VFS 客户端样板压缩** — **净省 ~175–210 LOC（598 → ~400 行）**
   - 抽取 3 个静态小助手：`vfs_call0(tag, d0)`、`vfs_call1_grant(tag, d0, d1, va, len, flags)`、`vfs_call2_grant(tag, d0, va0, len0, f0, va1, len1, f1)`，统一重写 `open`/`read`/`getdents`/`write`/`close`/`dup`/`fstat`/`pipe`/`chdir`/`mkdir`/`mknod`/`unlink`/`umount`/`link`/`mount`/`fsck`/`stat`。

5. **文档同步**
   - 同步更新 `docs/architecture/README.md` 中已过时的 4 处细节描述（单设备 `dev_grant` 已落地、`uartd` TX 环形缓冲中断发送、`virtio_diskd` 在 `spawn_service` 握手后直接初始化、`xv6fsd` 不再连 `consoled`）。
   - 同步更新 `docs/compliance.md` 新增原创源文件列表（如 `ext2_fsck.c`、`fat32_fsck.c`、`proc_hook.c`）。

---

## 四、整体量化收益与全量验证矩阵

### 4.1 预计精简汇总

| 阶段 | 覆盖模块 | 当前行数 | 预计净削减 | 核心收益 |
| :---: | :--- | :---: | :---: | :--- |
| Phase 1 | 内核并发/中断/调度/VM 修复 | — | 小幅净增 ~80 | 根治 C-01、H-01～H-03 与 11 项内核边界/硬件隐患 |
| Phase 2 | 存储引擎/缓存/驱动修复 | — | 小幅净增 ~90 | 根治 C-03、C-04、H-09～H-12 与 3 组存储一致性隐患 |
| Phase 3 | VFS 与 `init` 监管修复 | — | 小幅净增 ~50 | 根治 C-02、H-04～H-08 与 3 组恢复边界隐患 |
| Phase 4 | `fs_server` + 3 大 FS + 驱动瘦身 | ~8,900 | **-1,000～-1,250** | 消除跨后端/块树/簇链多份拷贝，拆分 `*_fsck.c` |
| Phase 5 | `ipc.c` + `proc.c` + `irq/devmap/pmem` + `uvm.c` | ~5,500 | **-950～-1,150** | 内核 TCB 显著收紧、内核栈余量 +0.9 KiB、清理全部死代码 |
| Phase 6 | `vfs_*` + `init.c` + `ulib.c` | ~5,080 | **-830～-1,030** | 恢复路径合一、`init` 表驱动、`ulib` 零样板重复 |
| **合计** | **全仓库核心代码** | **~28,430** | **净减 ~2,560～3,210** | **Bug 全闭环 + 代码更简洁直观 + 维护成本显著下降** |

### 4.2 分层验证门禁（每阶段必跑）

| 验证级别 | 执行命令 | 触发时机 |
| :--- | :--- | :--- |
| **Tier 0** | `make -C src ARCH=riscv kernel/kernel fs.img && make -C src ARCH=loongarch kernel/kernel fs.img && python3 .github/scripts/check_repo.py` | 每次代码改动后必跑 |
| **Tier 1（内核）** | `make test-parallel SUITES="microkernel smp test_baseline error"` | Phase 1 / Phase 5 |
| **Tier 1（存储/驱动）** | `make test-parallel SUITES="microkernel fsck ext2 fat32 persist crash public_vfs"` | Phase 2 / Phase 4 |
| **Tier 1（VFS/`init`）** | `make test-parallel SUITES="microkernel mount_lifecycle semantics remount_io mount_storm fsck"` | Phase 3 / Phase 6 |
| **Tier 2（终验）** | `make verify-all && bash tests/full_usertests.sh riscv && bash tests/full_usertests.sh loongarch` | Phase 3 里程碑及 Phase 6 全部完成后 |

---

## 五、Phase 1–3 逐项复核与误判/方案修正记录

在基于 `239b20b` 逐行复核并落地 Phase 1–3 期间，发现原审计报告中存在若干误判、遗漏及修复方案陷阱，现客观更正如下（供后续 Phase 4–6 参考）：

### 5.1 误判或与既有契约冲突的条目

1. **`M-07`（`growproc()` 负数下溢返回成功）— 误判**：`growproc()` 中 `if(dec <= sz)` 已阻止无符号下溢，而对 `sbrk(-(sz + 1))` 返回旧 `sz` 是上游 MIT `xv6-riscv` rev5 的显式契约（由 `src/user/tests/usertests.c` `lazy_copy` 直接断言）。故保留 `growproc()` 契约，仅修 `sys_sbrk()` 校验 `t == SBRK_EAGER || t == SBRK_LAZY`。
2. **`L-03` 前半（`do_ipc_send()` 调整自调用与拓扑检查顺序）— 误判**：PR #80（`f50f994`）与 `ipctest.c [14/15]` 明确规定分层自调用（`15 -> 15`）返回 `EIPC_TOPO`、未分层自调用（`0 -> 0`）返回 `EIPC_BUSY`。故保留 `do_ipc_send()` 检查顺序，仅修 `sys_ipc_reply_recv()` 在派发 reply 前校验 `unext_req != 0`。
3. **`M-04`（LoongArch `hal_dev_quiesce_dma()` 探测 VirtIO PCI BAR）— 驳回**：用户态 `virtio_diskd` 拥有 PCI ECAM 写权限；若其在 BAR 尺寸探测（`0xffffffff`）或清 `PCI_COMMAND_MEMORY` 时崩溃，内核解引用动态 BAR MMIO 将触发机器异常（违背 `xv6-dual-arch-pitfalls` 规范与微内核边界）。实装改为严格留在静态 ECAM 配置空间，扩展扫描 multi-function（`fn 0..7`）与全部 VirtIO 设备（`0x1af4`）并清 `PCI_COMMAND_MASTER`。
4. **`src/kernel/mm/uvm.c:317`（`if((start_a & PGSIZE) != 0)`）— 并非对齐掩码笔误，但属跨架构泄漏**：`start_a = PGROUNDUP(oldsz)` 已页对齐，改为 `& (PGSIZE - 1)` 将恒为假并破坏 LoongArch64 奇偶双页 TLB（`tlbrefill.S`）失效；其真正缺陷是无注释地把 LoongArch 奇偶页优化泄漏到公共 `uvm.c`，且会令 RISC-V `M-01` 漏掉偶数页与多页映射的 `SFENCE.VMA`。实装抽象为双架构 `hal_tlb_notify_alloc(p, start_a, newsz)` 宏并补齐注释。

### 5.2 修复方案陷阱与报告遗漏补全

- **Phase 1**：`H-01` 原 1 行方案（`start = init_idx`）会反向导致时间片耗尽的 `initproc` 饿死其他进程，已改为叠加 `c->last_idx != init_idx + 1` 判定；`M-05` 原 4 行回退方案无法拦截 3 节点环路，已改为在 `struct proc` 追踪 `ipc_inverted_wait` / 原子 `ipc_inverted_waiters`（持倒置等待边时出度归零，数学封闭 N 跳环路）；`M-03` 将隔离页池置于 `pmem.c` 单实例静态表（512 B 而非 `proc[]` 36 KiB）且逐页弹出释放（零内核栈数组开销）。
- **Phase 2**：`H-09` 补修 `bcache_write_contig()` 错误路径同样存在的 `valid=0 && dirty=1` 分裂态；`H-10` `xv6_log_end()` 写提交头失败必须先 `unpin_range()` 再 `bcache_invalidate()`；`M-08` 补修 `xv6fs_log.c:221`（`xv6_log_write()` 同样漏校 `bno < 2` 与日志区），且运行时 `xv6_ireclaim()` 必须跳过 `vfs_refs > 0` 的活态 unlinked-open inode；`C-03`/`H-11a` 补修 `ext2d.c:1091/2318/2324` 漏网 32 位回绕、`ext2_readdir_to_grant()` `*off` 截断回绕、目录扫描 `max_dir_blks` 上限与 `EXT2_ROOT_INO` `nlink >= 1` 保护；`C-04`/`H-11b`/`M-09` 补齐 `fat32_alloc_dir_slots()` 跨簇边界后继簇首槽补 `0x00`、`fat32_lfn_feed()` `w <= 0xff` 无损解码以支撑 `0xE5` 首字节 LFN 闭环，并用零额外 BSS 完成 `..` 校验；`H-12` 补修 `virtio_diskd.c:636` `free_chain()` 越界索引、PCI `VPCI_CAP_NOTIFY_CFG` `cap + 20 <= 256` 边界，以及 `consoled.c` 遇 `EIPC_BUSY` 退避重试。
- **Phase 3**：`C-02`（`vfs_mount.c:537`）采用 `recover_ctx` 暂存 `new_gen` 时，同步放宽 `vfs_gen_live()` 在 `recover_ctx.active` 下允许 `MOUNTING`（避免冷启动回滚漏发 `FS_OP_FORGET`），并确认 `L529` `d_shrink_mount(root, 0)` 在 `FS_OP_MOUNT` 返回 0 后执行本身无害；`M-11` 原基于 `argv` 的计划忽略了 `fmt_int()` / `spawn_service()` `uint8` / `vfsd.c` `atoi("-1") -> 0` 陷阱，在合并 PR #82 进程局部具名能力检索（`6f29c21`）后进一步简化为 `launch_vfsd()` 仅在可选 `SVC_EXT2` / `SVC_FAT32` 存活时注入 `CAP_NAME_EXT2D` / `CAP_NAME_FAT32D`，缺席时 `vfsd` 通过 `ipc_cap_find()` 自然得到 `EIPC_NOENT (< 0)`；`M-12` `vfs_do_umount()` 改为卸载前先 `d_shrink_mount` + 校验无残留 `vtable`/root 引用，避免破坏性清理后再试图回滚。
- **文档同步**：核实 `docs/architecture/README.md` 除报告列出的 4 处外，还存在另外 4 处过时描述（非根卷自动恢复已落地、已移除的 `close_gen`/`VFS_EAGAIN`、根目录 FD 失效范围及 `microkernel` 套件组成与服务拓扑层级号），已一并同步。

