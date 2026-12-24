// SPDX-License-Identifier: BSD-2-Clause
// Zero-polling, event-driven parser for live xv6 QEMU UART serial output.

import type {
  FsEntry,
  InvariantTestId,
  PulseKind,
  ServiceId,
  VolumeId,
} from '../shared/protocol.js';

const SERVICE_ID_SET = new Set<string>([
  'init',
  'uartd',
  'consoled',
  'virtio_diskd',
  'xv6fsd',
  'ext2d',
  'fat32d',
  'vfsd',
]);

export function isServiceId(name: string): name is ServiceId {
  return SERVICE_ID_SET.has(name);
}

export type TelemetryEvent =
  | { kind: 'service_restarted'; service: ServiceId; pid: number; raw: string }
  | {
      kind: 'service_fused';
      service: ServiceId;
      reason: 'crash_loop' | 'failed';
      raw: string;
    }
  | { kind: 'sh_started'; raw: string }
  | { kind: 'procdump_row'; pid: number; procState: string; name: string }
  | { kind: 'mount'; fstype: VolumeId; mountPoint: string; dev: number; raw: string }
  | { kind: 'umount'; mountPoint: string; raw: string }
  | {
      kind: 'fsck_clean';
      fstype: 'ext2' | 'fat32';
      dev: number;
      repaired: number;
      raw: string;
    }
  | { kind: 'fsck_failed'; raw: string }
  | { kind: 'vfsbench_write'; iters: number; bytes: number; ticks: number }
  | { kind: 'vfsbench_read'; iters: number; bytes: number; ticks: number };

const RE_RESTARTED_GLOBAL = /init:\s+restarted\s+([a-z0-9_]+)\s+\(pid\s+(\d+)\)/g;
const RE_CRASH_LOOP_GLOBAL =
  /init:\s+([a-z0-9_]+)\s+crash loop detected,\s*endpoint closed/g;
const RE_FAILED_RESTART_GLOBAL =
  /init:\s+failed to restart\s+([a-z0-9_]+),\s*endpoint closed/g;
const RE_SH_STARTED_GLOBAL = /init:\s+starting sh(?:\b|$)/g;
const RE_PROCDUMP =
  /^\s*(\d+)\s+(sleep|runble|run|zombie|bsend|brecv|breply|used)\s+([a-zA-Z0-9_]+)\s*$/;
const RE_MOUNT = /^mount:\s+(xv6|ext2|fat32)\s+on\s+(\S+)\s+dev\s+(\d+)\s*$/;
const RE_UMOUNT = /^umount:\s+(\S+)\s*$/;
const RE_FSCK_CLEAN =
  /^fsck:\s+(ext2|fat32)\s+dev\s+(\d+)\s+clean\s+\((\d+)\s+repaired\)\s*$/;
const RE_FSCK_FAILED = /^fsck:\s+failed\s*$/;
const RE_BENCH_WRITE =
  /^vfsbench:\s+write\s+(\d+)\s+x\s+(\d+)\s+bytes\s*=\s*(\d+)\s+ticks\s*$/;
const RE_BENCH_READ =
  /^vfsbench:\s+read\s+(\d+)\s+x\s+(\d+)\s+bytes\s*=\s*(\d+)\s+ticks\s*$/;
const RE_LS_ROW = /^(\S+)\s+([123])\s+(\d+)\s+(\d+)$/;

export function parseTelemetryLineEvents(rawLine: string): TelemetryEvent[] {
  const line = rawLine.replace(/\r/g, '').trimEnd();
  if (!line) return [];

  const events: TelemetryEvent[] = [];

  // Scan init supervision events anywhere on the line so inline outputs like
  // "[2/9] testing fat32d... init: restarted fat32d (pid 12)" are never missed.
  const initMatches: Array<{ index: number; ev: TelemetryEvent }> = [];
  for (const m of line.matchAll(RE_RESTARTED_GLOBAL)) {
    if (isServiceId(m[1])) {
      initMatches.push({
        index: m.index ?? 0,
        ev: {
          kind: 'service_restarted',
          service: m[1],
          pid: Number(m[2]),
          raw: m[0],
        },
      });
    }
  }
  for (const m of line.matchAll(RE_CRASH_LOOP_GLOBAL)) {
    if (isServiceId(m[1])) {
      initMatches.push({
        index: m.index ?? 0,
        ev: {
          kind: 'service_fused',
          service: m[1],
          reason: 'crash_loop',
          raw: m[0],
        },
      });
    }
  }
  for (const m of line.matchAll(RE_FAILED_RESTART_GLOBAL)) {
    if (isServiceId(m[1])) {
      initMatches.push({
        index: m.index ?? 0,
        ev: {
          kind: 'service_fused',
          service: m[1],
          reason: 'failed',
          raw: m[0],
        },
      });
    }
  }
  for (const m of line.matchAll(RE_SH_STARTED_GLOBAL)) {
    initMatches.push({
      index: m.index ?? 0,
      ev: { kind: 'sh_started', raw: m[0] },
    });
  }

  if (initMatches.length > 0) {
    initMatches.sort((a, b) => a.index - b.index);
    for (const item of initMatches) events.push(item.ev);
    return events;
  }

  let m = RE_PROCDUMP.exec(line);
  if (m) {
    events.push({
      kind: 'procdump_row',
      pid: Number(m[1]),
      procState: m[2],
      name: m[3],
    });
    return events;
  }

  m = RE_MOUNT.exec(line);
  if (m) {
    events.push({
      kind: 'mount',
      fstype: m[1] as VolumeId,
      mountPoint: m[2],
      dev: Number(m[3]),
      raw: line,
    });
    return events;
  }

  m = RE_UMOUNT.exec(line);
  if (m) {
    events.push({ kind: 'umount', mountPoint: m[1], raw: line });
    return events;
  }

  m = RE_FSCK_CLEAN.exec(line);
  if (m) {
    events.push({
      kind: 'fsck_clean',
      fstype: m[1] as 'ext2' | 'fat32',
      dev: Number(m[2]),
      repaired: Number(m[3]),
      raw: line,
    });
    return events;
  }

  if (RE_FSCK_FAILED.test(line)) {
    events.push({ kind: 'fsck_failed', raw: line });
    return events;
  }

  m = RE_BENCH_WRITE.exec(line);
  if (m) {
    events.push({
      kind: 'vfsbench_write',
      iters: Number(m[1]),
      bytes: Number(m[2]),
      ticks: Number(m[3]),
    });
    return events;
  }

  m = RE_BENCH_READ.exec(line);
  if (m) {
    events.push({
      kind: 'vfsbench_read',
      iters: Number(m[1]),
      bytes: Number(m[2]),
      ticks: Number(m[3]),
    });
    return events;
  }

  return events;
}

export function parseTelemetryLine(rawLine: string): TelemetryEvent | null {
  return parseTelemetryLineEvents(rawLine)[0] ?? null;
}

export class TelemetryStreamParser {
  private remainder = '';

  feed(chunk: string): TelemetryEvent[] {
    const normalized = (this.remainder + chunk).replace(/\r\n/g, '\n').replace(/\r/g, '\n');
    const lines = normalized.split('\n');
    this.remainder = lines.pop() ?? '';

    const events: TelemetryEvent[] = [];
    for (const line of lines) {
      events.push(...parseTelemetryLineEvents(line));
    }
    return events;
  }

  reset(): void {
    this.remainder = '';
  }
}

export function parseLsOutput(rawBody: string, dirPath: string): FsEntry[] {
  const base = dirPath === '/' ? '' : dirPath.replace(/\/+$/, '');
  const entries: FsEntry[] = [];
  for (const rawLine of rawBody.split(/\r?\n/)) {
    const line = rawLine.trim();
    if (!line || line.startsWith('init:') || line.startsWith('ls:')) continue;
    const m = RE_LS_ROW.exec(line);
    if (!m) continue;
    const name = m[1];
    if (name === '.' || name === '..') continue;
    const typeCode = Number(m[2]);
    const type: FsEntry['type'] =
      typeCode === 1 ? 'dir' : typeCode === 3 ? 'device' : 'file';
    entries.push({
      name,
      path: `${base}/${name}`,
      type,
      ino: Number(m[3]),
      size: Number(m[4]),
    });
  }
  entries.sort((a, b) => {
    if (a.type === 'dir' && b.type !== 'dir') return -1;
    if (a.type !== 'dir' && b.type === 'dir') return 1;
    return a.name.localeCompare(b.name);
  });
  return entries;
}

export interface ParsedVfsBench {
  iters: number;
  bytes: number;
  writeTicks: number;
  readTicks: number;
}

export function parseVfsBenchOutput(rawBody: string): ParsedVfsBench | null {
  let writeTicks: number | null = null;
  let readTicks: number | null = null;
  let iters = 0;
  let bytes = 0;

  for (const rawLine of rawBody.split(/\r?\n/)) {
    const line = rawLine.trim();
    const mw = RE_BENCH_WRITE.exec(line);
    if (mw) {
      iters = Number(mw[1]);
      bytes = Number(mw[2]);
      writeTicks = Number(mw[3]);
      continue;
    }
    const mr = RE_BENCH_READ.exec(line);
    if (mr) {
      readTicks = Number(mr[3]);
    }
  }

  if (writeTicks === null || readTicks === null) return null;
  return { iters, bytes, writeTicks, readTicks };
}

export function parseInvariantOutput(
  testId: InvariantTestId,
  rawBody: string
): { passed: boolean; summary: string } {
  switch (testId) {
    case 'ipctest': {
      const ok =
        rawBody.includes('=== ALL IPC TESTS PASSED! ===') &&
        !rawBody.includes('FAIL [ipctest.c');
      return {
        passed: ok,
        summary: ok
          ? '17/17 项能力授权、命名表、EIPC_TOPO 与 AsyncCall 回归全部通过'
          : 'ipctest 未出现全部通过标记，请检查右侧 QEMU 终端输出',
      };
    }
    case 'svcrecovertest': {
      const ok =
        rawBody.includes('svcrecovertest: ALL_OK') &&
        !rawBody.includes('svcrecovertest: FAIL');
      const restarts = (rawBody.match(/init:\s+restarted\s+/g) || []).length;
      return {
        passed: ok,
        summary: ok
          ? `ALL_OK · 实机完成 ${restarts} 次服务重启与洁净态幂等回归`
          : 'svcrecovertest 失败或超时，请查看右侧 QEMU 终端日志',
      };
    }
    case 'fscktest': {
      const ok =
        rawBody.includes('fscktest: ALL_OK') &&
        !rawBody.includes('fscktest: FAIL');
      const tok = /\[TOKEN:(FSCK_SELF_HEAL_OK_\d+)\]/.exec(rawBody);
      return {
        passed: ok,
        summary: ok
          ? `ALL_OK${tok ? ` · ${tok[1]}` : ''}`
          : 'fscktest 失败，请查看右侧 QEMU 终端输出',
      };
    }
    case 'dvmmap_pmem': {
      const dvOk = rawBody.includes('dvmmaptest: ALL_OK');
      const pmOk = rawBody.includes('pmemtest: ALL_OK');
      const ok =
        dvOk &&
        pmOk &&
        !rawBody.includes('dvmmaptest: FAIL') &&
        !rawBody.includes('pmemtest: FAIL');
      return {
        passed: ok,
        summary: ok
          ? 'dvmmaptest + pmemtest ALL_OK · 非特权 MMIO 与固定 DMA 页均被内核拒绝'
          : `dvmmap=${dvOk ? 'OK' : 'FAIL'}, pmem=${pmOk ? 'OK' : 'FAIL'}`,
      };
    }
  }
}

export function inferCommandPulses(
  command: string
): Array<{ edges: string[]; kind: PulseKind; label?: string }> {
  const pulses: Array<{ edges: string[]; kind: PulseKind; label?: string }> = [];
  const lower = command.trim();
  if (!lower) return pulses;

  const touchesExt2 =
    lower.includes('/mnt') || lower.includes('ext2') || lower.includes('fscktest');
  const touchesFat =
    lower.includes('/fat') || lower.includes('fat32') || lower.includes('fscktest');
  const touchesRoot =
    !touchesExt2 &&
    !touchesFat &&
    (lower.startsWith('ls') ||
      lower.startsWith('cat') ||
      lower.startsWith('mkdir') ||
      lower.startsWith('rm') ||
      lower.includes('vfsbench /'));

  if (touchesExt2) {
    pulses.push({
      edges: ['sh-vfsd', 'vfsd-ext2d', 'ext2d-virtio', 'virtio-kernel'],
      kind: 'sync',
      label: 'ext2 I/O',
    });
  }
  if (touchesFat) {
    pulses.push({
      edges: ['sh-vfsd', 'vfsd-fat32d', 'fat32d-virtio', 'virtio-kernel'],
      kind: 'sync',
      label: 'FAT32 I/O',
    });
  }
  if (touchesRoot) {
    pulses.push({
      edges: ['sh-vfsd', 'vfsd-xv6fsd', 'xv6fsd-virtio', 'virtio-kernel'],
      kind: 'sync',
      label: 'xv6fs I/O',
    });
  }
  if (pulses.length === 0) {
    pulses.push({
      edges: ['sh-vfsd', 'vfsd-consoled', 'consoled-uartd'],
      kind: 'sync',
      label: 'vfs_abi',
    });
  }
  return pulses;
}
