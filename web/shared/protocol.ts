// SPDX-License-Identifier: BSD-2-Clause
// Shared wire types between the Node.js QEMU bridge server and React console UI.

export type Arch = 'riscv' | 'loongarch';

export type ServiceId =
  | 'init'
  | 'uartd'
  | 'consoled'
  | 'virtio_diskd'
  | 'xv6fsd'
  | 'ext2d'
  | 'fat32d'
  | 'vfsd';

export type SelectableNodeId = ServiceId | 'sh' | 'kernel';

export type ServiceStatus =
  | 'booting'
  | 'healthy'
  | 'recovering'
  | 'fused'
  | 'protected';

export interface ServiceState {
  id: ServiceId;
  pid: number | null;
  prevPid: number | null;
  procState: string;
  status: ServiceStatus;
  restartCount: number;
  lastRecoveryMs: number | null;
  lastEventAt: number | null;
  verified: boolean;
}

export type VolumeId = 'xv6' | 'ext2' | 'fat32';

export interface FsckResult {
  volume: VolumeId;
  ok: boolean;
  repaired: number;
  mountedRejected: boolean;
  raw: string;
  at: number;
}

export interface VolumeState {
  id: VolumeId;
  label: string;
  fstype: 'xv6' | 'ext2' | 'fat32';
  mountPoint: '/' | '/mnt' | '/fat';
  dev: 1 | 2 | 3;
  service: 'xv6fsd' | 'ext2d' | 'fat32d';
  mounted: boolean;
  lastFsck: FsckResult | null;
}

export type PulseKind = 'sync' | 'notify' | 'dead' | 'dma' | 'init';

export interface PulseEvent {
  id: string;
  edges: string[];
  kind: PulseKind;
  label?: string;
  ts: number;
}

export interface SessionSnapshot {
  sessionId: string;
  arch: Arch;
  ready: boolean;
  busy: boolean;
  busyLabel: string | null;
  bootMs: number | null;
  shPid: number | null;
  shPrevPid: number | null;
  shRecoveryMs: number | null;
  shVerified: boolean;
  services: Record<ServiceId, ServiceState>;
  volumes: Record<VolumeId, VolumeState>;
  bootedAt: number;
}

export interface FsEntry {
  name: string;
  path: string;
  type: 'dir' | 'file' | 'device';
  ino: number;
  size: number;
}

export interface KillResult {
  service: ServiceId | 'sh';
  outcome: 'restarted' | 'protected' | 'fused' | 'error';
  oldPid: number | null;
  newPid: number | null;
  recoveryMs: number | null;
  message: string;
  raw: string;
}

export interface CrashLoopResult {
  service: ServiceId;
  fused: boolean;
  attempts: number;
  pids: number[];
  elapsedMs: number;
  message: string;
  raw: string;
}

export interface BenchResult {
  volume: VolumeId;
  path: string;
  iters: number;
  sizeKb: number;
  writeTicks: number;
  readTicks: number;
  wallMs: number;
  arch: Arch;
  raw: string;
  at: number;
}

export type InvariantTestId =
  | 'ipctest'
  | 'svcrecovertest'
  | 'fscktest'
  | 'dvmmap_pmem';

export interface InvariantResult {
  id: InvariantTestId;
  passed: boolean;
  wallMs: number;
  summary: string;
  raw: string;
  at: number;
}

export interface SourceResponse {
  path: string;
  totalLines: number;
  startLine: number;
  endLine: number;
  highlightStart?: number;
  highlightEnd?: number;
  lines: Array<{ line: number; text: string }>;
}

export type ServerWsMessage =
  | { type: 'snapshot'; snapshot: SessionSnapshot }
  | { type: 'terminal'; data: string }
  | { type: 'terminal_reset'; arch: Arch; reason: string }
  | { type: 'pulse'; pulse: PulseEvent }
  | {
      type: 'recovery_step';
      service: ServiceId;
      stepIndex: number;
      totalSteps: number;
      label: string;
    }
  | {
      type: 'service_event';
      event: 'restarted' | 'fused' | 'protected' | 'sh_started';
      service: ServiceId | 'sh';
      oldPid: number | null;
      newPid: number | null;
      recoveryMs: number | null;
      raw: string;
    }
  | {
      type: 'toast';
      level: 'info' | 'success' | 'warn' | 'error';
      text: string;
    };

export type ClientWsMessage =
  | { type: 'stdin'; data: string }
  | { type: 'ctrl_p' };
