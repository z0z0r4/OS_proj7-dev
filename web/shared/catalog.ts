// SPDX-License-Identifier: BSD-2-Clause
// Hardware platform metadata, service diagnostics, curated src/ source map,
// and dual-architecture benchmark baseline data (synced with docs/benchmark.md).

import type { Arch, InvariantTestId, ServiceId } from './protocol.js';

export interface ArchProfile {
  id: Arch;
  shortLabel: 'RV64' | 'LA64';
  fullName: string;
  mmu: string;
  blkBus: string;
  irqCtrl: string;
  memory: string;
  tcbTextLabel: string;
  tcbTextShort: string;
  tcbDelta: string;
  dmaQuiesceShort: string;
  dmaQuiesceDetail: string;
  coldBootRefSec: number;
  virtioSubtitle: string;
  kernelBanner: string;
  halFile: string;
  halQuiesceLine: number;
}

export const ARCH_PROFILES: Record<Arch, ArchProfile> = {
  riscv: {
    id: 'riscv',
    shortLabel: 'RV64',
    fullName: 'RISC-V 64',
    mmu: 'Sv39 3级页表',
    blkBus: 'VirtIO-MMIO v2',
    irqCtrl: 'PLIC',
    memory: '128M',
    tcbTextLabel: '44.0 KiB (-15.4%)',
    tcbTextShort: '44K',
    tcbDelta: '-15.4%',
    dmaQuiesceShort: 'MMIO Status=0 回读确认',
    dmaQuiesceDetail: '写入 VirtIO-MMIO Status=0 并经 io_fence() 回读确认停机',
    coldBootRefSec: 0.18,
    virtioSubtitle: '无缓存 VirtIO-MMIO v2 块驱动 · 依内核盖戳 Badge 强隔离三分区 · 固定 DMA 页',
    kernelBanner: '纯机制微内核 TCB · RISC-V Sv39 & LoongArch64 4级页表 双架构 HAL',
    halFile: 'src/kernel/arch/riscv/hal.c',
    halQuiesceLine: 137,
  },
  loongarch: {
    id: 'loongarch',
    shortLabel: 'LA64',
    fullName: 'LoongArch64',
    mmu: '4级页表',
    blkBus: 'VirtIO-PCI Modern',
    irqCtrl: 'EXTIOI',
    memory: '1G',
    tcbTextLabel: '68.0 KiB (-15.0%)',
    tcbTextShort: '68K',
    tcbDelta: '-15.0%',
    dmaQuiesceShort: 'PCI BM=0 回读确认',
    dmaQuiesceDetail: '清除 ECAM PCI_COMMAND_MASTER 位并经 io_fence() 回读确认停机',
    coldBootRefSec: 0.16,
    virtioSubtitle: '无缓存 VirtIO-PCI Modern 块驱动 · 依内核盖戳 Badge 强隔离三分区 · 固定 DMA 页',
    kernelBanner: '纯机制微内核 TCB · LoongArch64 4级页表 & RISC-V Sv39 双架构 HAL',
    halFile: 'src/kernel/arch/loongarch/hal.c',
    halQuiesceLine: 225,
  },
};

export interface SourceLink {
  label: string;
  path: string;
  highlightStart: number;
  highlightEnd: number;
  anchor?: string;
  spanLines?: number;
  note: string;
}

export interface ServiceMetadata {
  id: ServiceId;
  displayName: string;
  tier: number;
  tierLabel: string;
  canRecoverLabel: string;
  canRecoverTone: 'ok' | 'warn' | 'protected';
  ipcBoundary: string;
  gateTitle: string;
  gateText: (arch: Arch) => string;
  recoverySteps: string[];
  crashLoopSafe: boolean;
  crashLoopWarning?: string;
  sources: (arch: Arch) => SourceLink[];
}

export const SERVICE_CATALOG: Record<ServiceId, ServiceMetadata> = {
  init: {
    id: 'init',
    displayName: '/boot/init',
    tier: 0,
    tierLabel: 'Tier 0 (PID 1)',
    canRecoverLabel: '内核防杀保护（拒绝终止）',
    canRecoverTone: 'protected',
    ipcBoundary: '纯控制面 CAP_GRANT_R|W',
    gateTitle: '内核进程保护',
    gateText: () => 'kkill() 显式拒绝 p == initproc',
    recoverySteps: ['收到 kill 1', 'kkill() 判据拦截', '返回 -1 保持原 PID 1'],
    crashLoopSafe: false,
    crashLoopWarning: 'PID 1 受内核 kkill() 硬保护，无法被杀死或触发崩溃熔断。',
    sources: () => [
      {
        label: 'init.c · 监管与熔断主循环',
        path: 'src/user/srv/init.c',
        highlightStart: 627,
        highlightEnd: 709,
        anchor: 'recover_one_service(',
        spanLines: 82,
        note: 'recover_one_service() 先校验依赖就绪、再按 5 秒窗 5 次阈值熔断并向 vfsd 重播恢复通知',
      },
      {
        label: 'proc.c · PID 1 防杀边界',
        path: 'src/kernel/core/proc.c',
        highlightStart: 1116,
        highlightEnd: 1142,
        anchor: 'kkill(int pid)',
        spanLines: 28,
        note: 'kkill() 显式拒绝终止 initproc，防止系统失去监管根进程',
      },
    ],
  },
  vfsd: {
    id: 'vfsd',
    displayName: 'vfsd',
    tier: 110,
    tierLabel: 'Tier 110',
    canRecoverLabel: '重建会话自愈（诚实边界）',
    canRecoverTone: 'warn',
    ipcBoundary: 'vfs_abi · 单调 Epoch Badge',
    gateTitle: '内核解绑与孤儿回收',
    gateText: () => '解绑 exec_bind / proc_hook',
    recoverySteps: ['EIPC_DEAD', '旧 sh 退出', '递增 Badge 重启', '回收孤儿块', '拉起新 sh'],
    crashLoopSafe: false,
    crashLoopWarning:
      '对 vfsd 触发连杀熔断将关闭统一 VFS 端点并中断当前 Shell 会话，需点击右侧 RESET 冷重启恢复。建议优先在 ext2d / fat32d 上体验单服务熔断隔离。',
    sources: () => [
      {
        label: 'vfsd.c · 主循环与挂接',
        path: 'src/user/srv/vfsd.c',
        highlightStart: 716,
        highlightEnd: 775,
        anchor: 'main(void)',
        spanLines: 60,
        note: 'vfsd 启动挂接 root、注册 proc_hook/exec_bind，并以非阻塞事件循环调度 AsyncCall 与服务重启通知',
      },
      {
        label: 'vfs_async.c · AsyncCall 非阻塞调度',
        path: 'src/user/srv/vfs_async.c',
        highlightStart: 190,
        highlightEnd: 248,
        anchor: 'async_acall_simple(',
        spanLines: 58,
        note: '通过单线程 AsyncCall (ipc_acall/ipc_areap) 解耦后端读写、挂载与 fsck，避免慢 I/O 阻塞主循环',
      },
      {
        label: 'vfs_abi.h · 统一 VFS 协议',
        path: 'src/abi/vfs_abi.h',
        highlightStart: 1,
        highlightEnd: 40,
        anchor: 'CAP_NAME_VFSD',
        spanLines: 40,
        note: '纯机制定宽 IPC ABI，不含任何架构地址与条件编译',
      },
      {
        label: 'init.c · 表驱动服务装配与代次递增',
        path: 'src/user/srv/init.c',
        highlightStart: 396,
        highlightEnd: 468,
        anchor: 'launch_service(',
        spanLines: 72,
        note: 'init 按声明式 svc_manifest 表重启 vfsd 时递增 vfs_client_epoch，并将 ext2d/fat32d 标为 CAP_TMPL_OPT 可选能力',
      },
    ],
  },
  xv6fsd: {
    id: 'xv6fsd',
    displayName: 'xv6fsd',
    tier: 120,
    tierLabel: 'Tier 120',
    canRecoverLabel: '根卷 WAL 自动自愈',
    canRecoverTone: 'ok',
    ipcBoundary: 'fs_abi · Badge: XV6',
    gateTitle: '根卷一致性门禁',
    gateText: () => 'WAL 重放 + 孤儿 inode 回收',
    recoverySteps: ['ROOT_DOWN', 'initramfs 原位重启', 'vfsd 原位重挂 /', 'WAL 重放', '子挂载存活'],
    crashLoopSafe: false,
    crashLoopWarning:
      '对根卷服务 xv6fsd 触发熔断将导致根文件系统不可用，需点击 RESET 恢复。建议优先在 ext2d / fat32d 上体验单卷熔断隔离。',
    sources: () => [
      {
        label: 'xv6fsd.c · 根卷后端入口',
        path: 'src/user/srv/xv6fsd.c',
        highlightStart: 1425,
        highlightEnd: 1454,
        anchor: 'static const struct fs_ops xv6_ops',
        spanLines: 30,
        note: '只通过带 BLK_VOL_XV6 Badge 的 CAP_W 向下调用 virtio_diskd，支持异步块管线与私有 bcache',
      },
      {
        label: 'xv6fs_log.c · WAL 崩溃恢复',
        path: 'src/user/srv/xv6fs_log.c',
        highlightStart: 1,
        highlightEnd: 95,
        anchor: 'xv6fs_log',
        spanLines: 80,
        note: '用户态预写日志提交与重启重放逻辑',
      },
    ],
  },
  ext2d: {
    id: 'ext2d',
    displayName: 'ext2d',
    tier: 120,
    tierLabel: 'Tier 120',
    canRecoverLabel: '自动重挂 + 脏位自愈',
    canRecoverTone: 'ok',
    ipcBoundary: 'fs_abi · Badge: EXT2',
    gateTitle: '磁盘一致性门禁',
    gateText: () => 's_state 脏位触发 ext2_fsck',
    recoverySteps: ['CAP_R 关闭隔离', 'init 原位重启', '自动重挂 /mnt', 's_state fsck 自愈'],
    crashLoopSafe: true,
    sources: () => [
      {
        label: 'ext2d.c · ext2 后端入口',
        path: 'src/user/srv/ext2d.c',
        highlightStart: 2705,
        highlightEnd: 2735,
        anchor: 'static const struct fs_ops ext2_ops',
        spanLines: 31,
        note: '独立地址空间与 128 块私有 LRU bcache，通过 BLK_VOL_EXT2 分区隔离',
      },
      {
        label: 'vfs_mount.c · 自动重挂恢复',
        path: 'src/user/srv/vfs_mount.c',
        highlightStart: 490,
        highlightEnd: 560,
        anchor: 'vfs_recover_mount(',
        spanLines: 70,
        note: 'vfs_recover_mount() 收到 EXT2_RESTART 通知后原位重建挂载代次与目录骨架',
      },
    ],
  },
  fat32d: {
    id: 'fat32d',
    displayName: 'fat32d',
    tier: 120,
    tierLabel: 'Tier 120',
    canRecoverLabel: '自动重挂 + 脏位自愈',
    canRecoverTone: 'ok',
    ipcBoundary: 'fs_abi · Badge: FAT32',
    gateTitle: '磁盘一致性门禁',
    gateText: () => 'FAT[1] 脏位触发 fat32_fsck',
    recoverySteps: ['CAP_R 关闭隔离', 'init 原位重启', '自动重挂 /fat', 'FAT[1] fsck 自愈'],
    crashLoopSafe: true,
    sources: () => [
      {
        label: 'fat32d.c · FAT32/LFN 后端入口',
        path: 'src/user/srv/fat32d.c',
        highlightStart: 2694,
        highlightEnd: 2724,
        anchor: 'static const struct fs_ops fat32_ops',
        spanLines: 31,
        note: '支持 LFN 长文件名与独立 128 块 bcache，通过 BLK_VOL_FAT32 严格分区隔离',
      },
      {
        label: 'vfs_mount.c · 自动重挂恢复',
        path: 'src/user/srv/vfs_mount.c',
        highlightStart: 490,
        highlightEnd: 560,
        anchor: 'vfs_recover_mount(',
        spanLines: 70,
        note: '非根卷后端重启后的透明重挂与失败回滚保护',
      },
    ],
  },
  consoled: {
    id: 'consoled',
    displayName: 'consoled',
    tier: 120,
    tierLabel: 'Tier 120',
    canRecoverLabel: '零特权透明自愈',
    canRecoverTone: 'ok',
    ipcBoundary: 'console_abi · CAP_N ↑',
    gateTitle: '最小权限边界',
    gateText: () => '零 MMIO / 零 IRQ / 零 DMA',
    recoverySteps: ['CAP_R 关闭', 'init 原位重启', 'PING 门控就绪', '规范行规程恢复'],
    crashLoopSafe: false,
    crashLoopWarning:
      '对 consoled 触发连杀熔断会永久关闭终端输入行规程端点，当前交互需点击 RESET 恢复。建议优先在 ext2d / fat32d 上体验单服务熔断隔离。',
    sources: () => [
      {
        label: 'consoled.c · 行规程与非阻塞 TX/RX',
        path: 'src/user/srv/consoled.c',
        highlightStart: 77,
        highlightEnd: 150,
        anchor: 'process_rx_char(',
        spanLines: 72,
        note: '处理 Ctrl-P / Ctrl-D / 退格回显，并通过非阻塞 CAP_N 异步通知 vfsd 输入就绪与 TX 水位唤醒',
      },
      {
        label: 'console_abi.h · 终端协议',
        path: 'src/abi/console_abi.h',
        highlightStart: 1,
        highlightEnd: 20,
        anchor: 'CAP_NAME_CONSOLED',
        spanLines: 20,
        note: 'consoled 与 vfsd 间的无硬件依赖定宽协议',
      },
    ],
  },
  virtio_diskd: {
    id: 'virtio_diskd',
    displayName: 'virtio_diskd',
    tier: 130,
    tierLabel: 'Tier 130',
    canRecoverLabel: '可原位透明自愈',
    canRecoverTone: 'ok',
    ipcBoundary: 'blk_abi · 3 卷 Badge',
    gateTitle: '硬件 DMA 门禁',
    gateText: (arch) => ARCH_PROFILES[arch].dmaQuiesceShort,
    recoverySteps: ['EIPC_DEAD', 'DMA 静默', '回收 IRQ & pmem', 'PING 上线'],
    crashLoopSafe: false,
    crashLoopWarning:
      '对块设备驱动 virtio_diskd 触发熔断将使所有磁盘卷不可访问，需点击 RESET 恢复。建议优先在 ext2d / fat32d 上体验单服务熔断隔离。',
    sources: (arch) => [
      {
        label: `hal.c (${ARCH_PROFILES[arch].shortLabel}) · 硬件 DMA 静默回读`,
        path: ARCH_PROFILES[arch].halFile,
        highlightStart: ARCH_PROFILES[arch].halQuiesceLine,
        highlightEnd: ARCH_PROFILES[arch].halQuiesceLine + 20,
        anchor: 'hal_dev_quiesce_dma(',
        spanLines: 22,
        note: ARCH_PROFILES[arch].dmaQuiesceDetail,
      },
      {
        label: 'virtio_diskd.c · 三卷 Badge 分区隔离',
        path: 'src/user/srv/virtio_diskd.c',
        highlightStart: 955,
        highlightEnd: 1002,
        anchor: 'resolve_volume(',
        spanLines: 45,
        note: '依据内核不可伪造的 Capability Badge 将 I/O 扇区严格裁剪至对应分区',
      },
      {
        label: 'blk_abi.h · 块设备 ABI',
        path: 'src/abi/blk_abi.h',
        highlightStart: 1,
        highlightEnd: 39,
        anchor: 'CAP_NAME_BLKD',
        spanLines: 39,
        note: '定义 BLK_VOL_XV6 / EXT2 / FAT32 分区 Badge 与零拷贝授权读写协议',
      },
    ],
  },
  uartd: {
    id: 'uartd',
    displayName: 'uartd',
    tier: 130,
    tierLabel: 'Tier 130',
    canRecoverLabel: '回收 IRQ 后透明自愈',
    canRecoverTone: 'ok',
    ipcBoundary: 'uart_abi · CAP_N RX/TX ↑',
    gateTitle: '设备与中断门禁',
    gateText: () => '回收 UART0_IRQ & MMIO 映射',
    recoverySteps: ['回收 IRQ & MMIO', 'init 原位重启', '重授 DEV_ID_UART0', 'PING 恢复收发'],
    crashLoopSafe: false,
    crashLoopWarning:
      '对 uartd 触发连杀熔断会关闭串口驱动端点，终端输入输出将停止，需点击 RESET 恢复。建议优先在 ext2d / fat32d 上体验单服务熔断隔离。',
    sources: () => [
      {
        label: 'uartd.c · RX/TX 中断驱动与 4 KiB 缓冲',
        path: 'src/user/srv/uartd.c',
        highlightStart: 92,
        highlightEnd: 125,
        anchor: 'service_uart_hw(',
        spanLines: 34,
        note: '通过 dvmmap 映射 UART0 MMIO 并以 RX/TX 中断驱动与 4 KiB TX 环形缓冲向 consoled 异步通知',
      },
      {
        label: 'uart_abi.h · 串口 ABI',
        path: 'src/abi/uart_abi.h',
        highlightStart: 1,
        highlightEnd: 14,
        anchor: 'CAP_NAME_UARTD',
        spanLines: 14,
        note: '最小化 UART 非阻塞收发与低水位唤醒协议',
      },
    ],
  },
};

export const TOPO_SOURCE_LINK: SourceLink = {
  label: 'ipc.c · EIPC_TOPO 单向拓扑截断',
  path: 'src/kernel/ipc/ipc.c',
  highlightStart: 909,
  highlightEnd: 928,
  anchor: 'ipc_check_topo_locked(',
  spanLines: 20,
  note: 'caller_tier >= recv_tier 直接返回 EIPC_TOPO，从内核机制彻底消除服务间同步循环死锁',
};

export const SH_SOURCES: SourceLink[] = [
  {
    label: 'sh.c · 用户态 Shell 主循环',
    path: 'src/user/bin/sh.c',
    highlightStart: 295,
    highlightEnd: 327,
    anchor: 'main(void)',
    spanLines: 33,
    note: '普通用户进程仅持有经 init 剥离后的命名 CAP_VFSD 能力，无任何硬件或监管权限',
  },
  {
    label: 'init.c · 剥离主控端点拉起 sh',
    path: 'src/user/srv/init.c',
    highlightStart: 771,
    highlightEnd: 798,
    anchor: 'CAP_NAME_VFSD',
    spanLines: 28,
    note: 'fork() 后在 execve("/sh") 前调用 close_all_except_list() 仅保留命名 CAP_VFSD',
  },
];

export const KERNEL_SOURCES = (arch: Arch): SourceLink[] => [
  TOPO_SOURCE_LINK,
  {
    label: 'ipc.c · AsyncCall 非阻塞 IPC 原语',
    path: 'src/kernel/ipc/ipc.c',
    highlightStart: 2512,
    highlightEnd: 2558,
    anchor: 'sys_ipc_acall(void)',
    spanLines: 46,
    note: '提供 ipc_acall / ipc_areap 非阻塞请求与收割原语，支撑单线程服务异步并发管线',
  },
  {
    label: `hal.c (${ARCH_PROFILES[arch].shortLabel}) · 硬件 DMA 静默`,
    path: ARCH_PROFILES[arch].halFile,
    highlightStart: ARCH_PROFILES[arch].halQuiesceLine,
    highlightEnd: ARCH_PROFILES[arch].halQuiesceLine + 20,
    anchor: 'hal_dev_quiesce_dma(',
    spanLines: 22,
    note: ARCH_PROFILES[arch].dmaQuiesceDetail,
  },
  {
    label: 'devmap.c · 受控 MMIO 设备映射',
    path: 'src/kernel/dev/devmap.c',
    highlightStart: 241,
    highlightEnd: 285,
    anchor: 'sys_dvmmap(void)',
    spanLines: 44,
    note: '仅允许经 init 显式 proc_set_priv() 授予 SYSCALL_MASK_DEV 与 dev_mask 的驱动进程通过 dvmmap() 映射指定外设 MMIO 页',
  },
  {
    label: 'proc.c · 进程退出硬件资源自动清理',
    path: 'src/kernel/core/proc.c',
    highlightStart: 688,
    highlightEnd: 724,
    anchor: 'kexit(int status)',
    spanLines: 36,
    note: 'kexit() 原子关闭能力、撤销 IRQ 委托、静默 DMA 并释放 pmem / MMIO 映射',
  },
];

export interface BenchmarkBaselineRow {
  id: 'boot' | 'xv6fs' | 'ext2' | 'fat32' | 'usertests';
  label: string;
  spec: string;
  volume?: 'xv6' | 'ext2' | 'fat32';
  rv64MonoSec: number;
  rv64MicroSec: number;
  rv64Speedup: string;
  rv64Ticks?: string;
  la64MonoSec: number;
  la64MicroSec: number;
  la64Speedup: string;
  la64Ticks?: string;
}

export const BENCHMARK_BASELINES: BenchmarkBaselineRow[] = [
  {
    id: 'boot',
    label: '冷启动到 Shell',
    spec: 'SMP 3 · initramfs 8 服务就绪',
    rv64MonoSec: 0.36,
    rv64MicroSec: 0.18,
    rv64Speedup: '2.0×',
    la64MonoSec: 0.24,
    la64MicroSec: 0.16,
    la64Speedup: '1.5×',
  },
  {
    id: 'xv6fs',
    label: 'xv6fs 顺序读写',
    spec: '3 × 128 KiB (WAL + 128b bcache)',
    volume: 'xv6',
    rv64MonoSec: 7.04,
    rv64MicroSec: 1.62,
    rv64Speedup: '4.3×',
    rv64Ticks: '10t / 2t',
    la64MonoSec: 2.22,
    la64MicroSec: 0.95,
    la64Speedup: '2.3×',
    la64Ticks: '6t / 1t',
  },
  {
    id: 'ext2',
    label: 'ext2 顺序读写',
    spec: '3 × 256 KiB (16 KiB 批量 I/O)',
    volume: 'ext2',
    rv64MonoSec: 10.11,
    rv64MicroSec: 2.38,
    rv64Speedup: '4.2×',
    rv64Ticks: '14t / 5t',
    la64MonoSec: 3.11,
    la64MicroSec: 1.37,
    la64Speedup: '2.3×',
    la64Ticks: '8t / 3t',
  },
  {
    id: 'fat32',
    label: 'FAT32 顺序读写',
    spec: '3 × 256 KiB (LFN + 独立缓存)',
    volume: 'fat32',
    rv64MonoSec: 14.23,
    rv64MicroSec: 2.61,
    rv64Speedup: '5.5×',
    rv64Ticks: '16t / 5t',
    la64MonoSec: 4.38,
    la64MicroSec: 1.56,
    la64Speedup: '2.8×',
    la64Ticks: '9t / 2t',
  },
  {
    id: 'usertests',
    label: 'usertests -q 综合回归',
    spec: 'COW fork + 本地核 IPC 直移交',
    rv64MonoSec: 55.22,
    rv64MicroSec: 10.3,
    rv64Speedup: '5.4×',
    la64MonoSec: 35.51,
    la64MicroSec: 9.12,
    la64Speedup: '3.9×',
  },
];

export interface InvariantSpec {
  id: InvariantTestId;
  title: string;
  cmd: string;
  description: string;
  refDuration: string;
}

export const INVARIANT_TESTS: InvariantSpec[] = [
  {
    id: 'ipctest',
    title: 'ipctest',
    cmd: 'ipctest',
    description: '17 项能力授权、命名表、EIPC_TOPO 死锁截断与 AsyncCall 非阻塞调用验证',
    refDuration: '~5s',
  },
  {
    id: 'svcrecovertest',
    title: 'svcrecovertest',
    cmd: 'svcrecovertest',
    description: '全 7 服务崩溃重启、blk+ext2 并发恢复与挂载/缓存洁净态幂等回归',
    refDuration: '~22s',
  },
  {
    id: 'fscktest',
    title: 'fscktest',
    cmd: 'fscktest',
    description: 'ext2 / FAT32 脏位挂载自愈、已挂载拒绝与孤儿回收验证',
    refDuration: '~3s',
  },
  {
    id: 'dvmmap_pmem',
    title: 'dvmmaptest + pmemtest',
    cmd: 'dvmmaptest; pmemtest',
    description: '普通用户进程非法 MMIO / 固定 DMA 页权限拒绝验证',
    refDuration: '~1s',
  },
];
