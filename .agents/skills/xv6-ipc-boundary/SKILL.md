---
name: xv6-ipc-boundary
description: "Architecture-independent IPC ABI, capability boundary, and service crash-recovery contracts for an xv6 microkernel. Use when designing or modifying kernel IPC transport, service lifecycle hooks, user-space service protocols, or crash recovery policy. Do not use for RISC-V/LoongArch hardware register, PTE, or IRQ-controller quirks, or single-backend filesystem logic."
---

# xv6 IPC & Service Boundary

Keep IPC transport clean, decoupled, and fault-isolated while enforcing strict separation between kernel mechanism and user-space service policy.

## 1. Mechanism vs. Policy & Low Coupling

- **Kernel owns mechanics**: scheduling, VM/protection (including COW and unified `CREATED`/`EXEC_WIP` VM load primitives), traps, per-process syscall/IRQ/device privilege gating (`struct proc_priv` via pre-start `proc_set_priv`), generic IPC transport and endpoint/capability/grant authorization, cold/forked pre-start task creation (`proc_create` / `fork_frozen`), non-blocking task exit notification (`dead_queue` + `pm_bind` / `proc_reap`), IRQ routing, device MMIO mapping, single-image root supervisor (`init`, PID 1) bootstrap, and emergency polling output (`early_uart_putc`).
- **User services own policy and state**: supervisor service CPIO archive and cold service ELF loading (`init`), process management (`procd`: process tree, `fork`/`proc_fork_cfg`, `wait`, `kill`, `findpid`, streaming ELF64 loader), FD tables, pipes, UART/console, filesystem, and block policy/state live in user space—zero FS, FD, block, console, CPIO parser, or upward lifecycle-hook RPCs in the kernel.
- **Explicit, orthogonal interfaces**: Cross-boundary communication uses fixed-width message headers, separate request/reply structs without field overloading, and capability-checked endpoints; avoid hidden global state, kernel proxy layers, or cross-layer callbacks.
- **IPC-EP-only capabilities**: Capabilities (`ipc_cap` / `CAP_*`) strictly represent communication rights to an IPC endpoint (`CAP_R`, `CAP_W`, `CAP_N`, `CAP_GRANT_R`, `CAP_GRANT_W`, and unforgeable `badge`). Never overload `ipc_cap` with generic kernel object types (e.g., task, VSpace, IRQ, or device capabilities); keep non-IPC kernel authority orthogonal in `struct proc_priv` (`syscall_mask` + `irq_mask` + `dev_mask`, delegated write-once pre-start via `proc_set_priv` with global exclusivity masks) and bind async event delivery to ordinary endpoints via `CAP_R`.
- **Control-plane port liveness**: Supervisors and brokers retain pure control-plane `CAP_GRANT_R | CAP_GRANT_W` (no permanent `CAP_R` or data-plane `CAP_W`/`CAP_N`). Endpoints track uniform per-right reference counts `cap_refs[NCAP_RIGHTS]`, and receiver no-producer `EIPC_DEAD` fires only when `!ep_has_potential_producers_locked(ep)` (`cap_refs[CAP_BIT_W] == 0 && cap_refs[CAP_BIT_N] == 0 && cap_refs[CAP_BIT_GRANT_W] == 0 && ksources_refs == 0`), keeping resident service ports open across zero-client windows while preserving immediate EOF once all senders/notifiers and `CAP_GRANT_W` authorities close (whereas `do_ipc_send()` still fails fast with `EIPC_DEAD` whenever `ep->receiver == 0`, even if `cap_refs[CAP_BIT_GRANT_R] > 0`).

## 2. Wire ABI & OOM Progress

- **Pointer-free, fixed-width ABI**: Never pass kernel pointers, locks, or internal kernel structs across the boundary; lock wire layouts with `_Static_assert`.
- **Allocation-free hot path & teardown**: IPC send/receive/reply, close, and crash-cleanup paths must make progress under zero free pages without calling `kalloc()`.
- **Service resource reservations**: Reserve dedicated process slots and minimum physical pages for core services and the supervisor so user-space fork/memory bombs cannot starve recovery.

## 3. Concurrency & Wait Interruptibility

- **Cross-address-space transfer safety**: Never hold a spinlock across user-memory copies or RPCs. Pin active cross-address-space grants (`in_use` refcount) until completion before reusing or freeing their slots.
- **Downward-only lifecycle coordination**: Process lifecycle (`VFS_OP_PM_FORK`, `VFS_OP_PM_EXIT`) and ELF streaming (`VFS_OP_PM_EXEC_*`) flow strictly downward from `procd` (tier 105) to `vfsd` (tier 110) over non-blocking `ipc_acall` / `ipc_areap` authenticated via `VFS_BADGE_PM`; the kernel never issues upward synchronous RPCs (`ipc_kcall*`) into user services.
- **Killable waits**: Blocking IPC and service waits must check `killed()` so terminated clients and services exit promptly (non-interruptible exit-cleanup hooks still unwind cleanly on `EIPC_DEAD`).

## 4. Service Fault Isolation & Recovery Policy

- **No blind RPC replay**: Never silently replay uncertain non-idempotent writes across a service restart.
- **Generation invalidation**: Invalidate stale endpoints/handles across service restarts so old sessions fail cleanly instead of silently re-opening reused paths, and drain in-flight requests before a restarted service resumes I/O.
- **Fail-stop DMA page quarantine**: Return pinned device-DMA physical pages to the allocator or restart a DMA-capable service only after the architecture HAL confirms hardware DMA quiescence; otherwise fail-stop the device and quarantine those pages permanently.
- **Valid fault-injection triggers**: Because xv6 maps user `.text` readable at VA `0x0`, fault-injection tests must provoke an illegal **write** (e.g., write to VA `0x0` or an unmapped address), not a NULL read.

## Verification

Verify both kernel targets serially, run the repository static check (including kernel-IPC and shared-ABI purity), and run the dual-architecture `microkernel` runtime suite (covering `ipctest`, `fdtest`, `constest`, `bcachetest`, `vfsrecovertest`, and 2× `svcrecovertest`):

```bash
make -C src ARCH=riscv kernel/kernel && make -C src ARCH=loongarch kernel/kernel
python3 .github/scripts/check_repo.py
make microkernel && make run && make loongarch_microkernel && make run
```
