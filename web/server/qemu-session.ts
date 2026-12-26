// SPDX-License-Identifier: BSD-2-Clause
// Live dual-architecture QEMU session manager with isolated temp fs.img copy,
// PGID-safe teardown, single-flight UART-paced command queue, and zero-polling
// event-driven PID/service tracking.

import { EventEmitter } from 'node:events';
import { execFileSync, spawn, type ChildProcess } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { performance } from 'node:perf_hooks';
import {
  type Arch,
  type CrashLoopResult,
  type KillResult,
  type PulseEvent,
  type PulseKind,
  type ServiceId,
  type ServiceState,
  type SessionSnapshot,
  type VolumeId,
  type VolumeState,
} from '../shared/protocol.js';
import {
  inferCommandPulses,
  isServiceId,
  TelemetryStreamParser,
  type TelemetryEvent,
} from './telemetry-parser.js';

const ALL_SERVICES: ServiceId[] = [
  'init',
  'uartd',
  'consoled',
  'virtio_diskd',
  'xv6fsd',
  'ext2d',
  'fat32d',
  'vfsd',
];

const UART_CHUNK_BYTES = 24;
const UART_CHUNK_DELAY_MS = 12;

function sleep(ms: number): Promise<void> {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

function makeInitialServices(): Record<ServiceId, ServiceState> {
  const out = {} as Record<ServiceId, ServiceState>;
  for (const id of ALL_SERVICES) {
    out[id] = {
      id,
      pid: null,
      prevPid: null,
      procState: 'boot',
      status: 'booting',
      restartCount: 0,
      lastRecoveryMs: null,
      lastEventAt: null,
      verified: false,
    };
  }
  return out;
}

function makeInitialVolumes(): Record<VolumeId, VolumeState> {
  return {
    xv6: {
      id: 'xv6',
      label: 'xv6fs',
      fstype: 'xv6',
      mountPoint: '/',
      dev: 1,
      service: 'xv6fsd',
      mounted: true,
      lastFsck: null,
    },
    ext2: {
      id: 'ext2',
      label: 'ext2',
      fstype: 'ext2',
      mountPoint: '/mnt',
      dev: 2,
      service: 'ext2d',
      mounted: false,
      lastFsck: null,
    },
    fat32: {
      id: 'fat32',
      label: 'FAT32',
      fstype: 'fat32',
      mountPoint: '/fat',
      dev: 3,
      service: 'fat32d',
      mounted: false,
      lastFsck: null,
    },
  };
}

function copyDiskImageIsolated(srcPath: string, dstPath: string): void {
  try {
    execFileSync('cp', ['--reflink=auto', srcPath, dstPath], {
      stdio: 'ignore',
    });
  } catch {
    fs.copyFileSync(srcPath, dstPath);
  }
}

export function extractCommandBody(rawSegment: string, sentCommand: string): string {
  let text = rawSegment.replace(/\r\n/g, '\n').replace(/\r/g, '\n');
  const trimmedCmd = sentCommand.trim();
  const firstNl = text.indexOf('\n');
  if (firstNl !== -1) {
    const firstLine = text.slice(0, firstNl).replace(/^\$\s*/, '').trim();
    if (firstLine === trimmedCmd || firstLine.endsWith(trimmedCmd)) {
      text = text.slice(firstNl + 1);
    }
  }
  // Strip trailing xv6 shell prompt `$ ` (possibly prefixed by a newline)
  text = text.replace(/\n?\$\s*$/, '');
  return text;
}

export interface ExecCommandResult {
  raw: string;
  body: string;
  wallMs: number;
}

interface PendingWaiter {
  predicate: (ev: TelemetryEvent) => boolean;
  resolve: (ev: TelemetryEvent) => void;
  reject: (err: Error) => void;
  timer: NodeJS.Timeout;
}

export class QemuSession extends EventEmitter {
  private readonly repoRoot: string;
  private arch: Arch = 'riscv';
  private sessionId = '';
  private proc: ChildProcess | null = null;
  private tmpFsImg: string | null = null;
  private parser = new TelemetryStreamParser();
  private rawLog = '';
  private terminalHistory = '';
  private readonly maxTerminalHistory = 64 * 1024;
  private services = makeInitialServices();
  private volumes = makeInitialVolumes();
  private shPid: number | null = null;
  private shPrevPid: number | null = null;
  private shRecoveryMs: number | null = null;
  private shVerified = false;
  private ready = false;
  private bootMs: number | null = null;
  private bootedAt = Date.now();
  private suppressTerminal = false;
  private busy = false;
  private busyLabel: string | null = null;
  private queue: Promise<void> = Promise.resolve();
  private pulseSeq = 0;
  private eventWaiters: PendingWaiter[] = [];
  private outputWaiters: Array<() => void> = [];
  private pendingKillStart = new Map<ServiceId, number>();
  private probeCollector: {
    services: Map<ServiceId, { pid: number; procState: string }>;
    shPid: number | null;
  } | null = null;
  private generation = 0;

  constructor(repoRoot: string) {
    super();
    this.repoRoot = path.resolve(repoRoot);
  }

  getSnapshot(): SessionSnapshot {
    return {
      sessionId: this.sessionId,
      arch: this.arch,
      ready: this.ready,
      busy: this.busy,
      busyLabel: this.busyLabel,
      bootMs: this.bootMs,
      shPid: this.shPid,
      shPrevPid: this.shPrevPid,
      shRecoveryMs: this.shRecoveryMs,
      shVerified: this.shVerified,
      services: structuredClone(this.services),
      volumes: structuredClone(this.volumes),
      bootedAt: this.bootedAt,
    };
  }

  getTerminalHistory(): string {
    return this.terminalHistory;
  }

  getArch(): Arch {
    return this.arch;
  }

  /**
   * Wait until init's SVC_RAPID_WINDOW_TICKS (50 ticks ≈ 5s) rapid-restart window
   * has expired for the specified services so tests like svcrecovertest (which
   * intentionally consume 5/5 ext2d restarts before their internal pause(55)) do
   * not inherit prior crash streaks and trip the crash-loop circuit breaker.
   */
  async waitCrashWindowCooldown(
    services: ServiceId[] = ['ext2d', 'fat32d', 'xv6fsd', 'virtio_diskd', 'consoled', 'uartd'],
    windowMs = 5600
  ): Promise<number> {
    let latest = 0;
    for (const id of services) {
      const ts = this.services[id].lastEventAt;
      if (ts && ts > latest) latest = ts;
    }
    if (latest === 0) return 0;
    const remaining = windowMs - (Date.now() - latest);
    if (remaining <= 0) return 0;
    return this.enqueue(`等待 init 5s 崩溃窗冷却 (${Math.ceil(remaining / 1000)}s)...`, async () => {
      const stillLeft = windowMs - (Date.now() - latest);
      if (stillLeft > 0) {
        await sleep(stillLeft);
      }
      return Math.max(0, stillLeft);
    });
  }

  private emitSnapshot(): void {
    this.emit('snapshot', this.getSnapshot());
  }

  emitPulse(edges: string[], kind: PulseKind, label?: string): void {
    const pulse: PulseEvent = {
      id: `p-${++this.pulseSeq}`,
      edges,
      kind,
      label,
      ts: Date.now(),
    };
    this.emit('pulse', pulse);
  }

  private emitRecoveryStep(
    service: ServiceId,
    stepIndex: number,
    totalSteps: number,
    label: string
  ): void {
    this.emit('recovery_step', { service, stepIndex, totalSteps, label });
  }

  private appendTerminal(chunk: string): void {
    if (this.suppressTerminal) return;
    this.terminalHistory += chunk;
    if (this.terminalHistory.length > this.maxTerminalHistory) {
      this.terminalHistory = this.terminalHistory.slice(-this.maxTerminalHistory);
    }
    this.emit('terminal', chunk);
  }

  private notifyOutputWaiters(): void {
    const waiters = this.outputWaiters;
    this.outputWaiters = [];
    for (const fn of waiters) fn();
  }

  private waitForOutputTick(maxMs: number): Promise<void> {
    return new Promise((resolve) => {
      let settled = false;
      const done = () => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        resolve();
      };
      const timer = setTimeout(() => {
        const idx = this.outputWaiters.indexOf(done);
        if (idx >= 0) this.outputWaiters.splice(idx, 1);
        done();
      }, maxMs);
      this.outputWaiters.push(done);
    });
  }

  private waitForEvent(
    predicate: (ev: TelemetryEvent) => boolean,
    timeoutMs: number,
    timeoutMsg: string
  ): Promise<TelemetryEvent> {
    return new Promise((resolve, reject) => {
      const waiter: PendingWaiter = {
        predicate,
        resolve: (ev) => {
          clearTimeout(waiter.timer);
          resolve(ev);
        },
        reject: (err) => {
          clearTimeout(waiter.timer);
          reject(err);
        },
        timer: setTimeout(() => {
          const idx = this.eventWaiters.indexOf(waiter);
          if (idx >= 0) this.eventWaiters.splice(idx, 1);
          reject(new Error(timeoutMsg));
        }, timeoutMs),
      };
      this.eventWaiters.push(waiter);
    });
  }

  private rejectAllWaiters(reason: string): void {
    const waiters = this.eventWaiters.splice(0);
    for (const w of waiters) {
      w.reject(new Error(reason));
    }
    this.notifyOutputWaiters();
  }

  private handleTelemetryEvent(ev: TelemetryEvent): void {
    let snapshotDirty = false;

    switch (ev.kind) {
      case 'procdump_row': {
        if (this.probeCollector) {
          if (ev.name === 'sh') {
            this.probeCollector.shPid = ev.pid;
          } else if (isServiceId(ev.name)) {
            this.probeCollector.services.set(ev.name, {
              pid: ev.pid,
              procState: ev.procState,
            });
          }
        }
        if (ev.name === 'sh') {
          this.shPid = ev.pid;
          snapshotDirty = true;
        } else if (isServiceId(ev.name)) {
          const svc = this.services[ev.name];
          svc.pid = ev.pid;
          svc.procState = ev.procState;
          if (svc.status === 'booting' || svc.status === 'recovering') {
            svc.status = 'healthy';
          }
          snapshotDirty = true;
        }
        break;
      }

      case 'service_restarted': {
        const svc = this.services[ev.service];
        const oldPid = svc.pid;
        const t0 = this.pendingKillStart.get(ev.service);
        const recoveryMs =
          t0 !== undefined ? Math.max(1, Math.round(performance.now() - t0)) : null;
        this.pendingKillStart.delete(ev.service);

        svc.prevPid = oldPid;
        svc.pid = ev.pid;
        svc.procState = 'brecv';
        svc.status = 'healthy';
        svc.restartCount += 1;
        svc.lastRecoveryMs = recoveryMs;
        svc.lastEventAt = Date.now();
        svc.verified = true;

        if (ev.service === 'vfsd') {
          this.volumes.ext2.mounted = false;
          this.volumes.fat32.mounted = false;
        }

        this.emitPulse([`init-${ev.service}`], 'init', `init → ${ev.service} #${ev.pid}`);
        this.emit('service_event', {
          event: 'restarted',
          service: ev.service,
          oldPid,
          newPid: ev.pid,
          recoveryMs,
          raw: ev.raw,
        });
        snapshotDirty = true;
        break;
      }

      case 'service_fused': {
        const svc = this.services[ev.service];
        const oldPid = svc.pid;
        this.pendingKillStart.delete(ev.service);
        svc.prevPid = oldPid;
        svc.pid = null;
        svc.procState = 'closed';
        svc.status = 'fused';
        svc.lastEventAt = Date.now();
        svc.verified = true;

        if (ev.service === 'ext2d') this.volumes.ext2.mounted = false;
        if (ev.service === 'fat32d') this.volumes.fat32.mounted = false;

        this.emitPulse([`init-${ev.service}`], 'dead', 'crash loop 熔断');
        this.emit('service_event', {
          event: 'fused',
          service: ev.service,
          oldPid,
          newPid: null,
          recoveryMs: null,
          raw: ev.raw,
        });
        snapshotDirty = true;
        break;
      }

      case 'sh_started': {
        this.emit('service_event', {
          event: 'sh_started',
          service: 'vfsd',
          oldPid: null,
          newPid: null,
          recoveryMs: null,
          raw: ev.raw,
        });
        snapshotDirty = true;
        break;
      }

      case 'mount': {
        if (ev.mountPoint === '/mnt' || ev.fstype === 'ext2') {
          this.volumes.ext2.mounted = true;
          snapshotDirty = true;
        } else if (ev.mountPoint === '/fat' || ev.fstype === 'fat32') {
          this.volumes.fat32.mounted = true;
          snapshotDirty = true;
        }
        break;
      }

      case 'umount': {
        if (ev.mountPoint === '/mnt') {
          this.volumes.ext2.mounted = false;
          snapshotDirty = true;
        } else if (ev.mountPoint === '/fat') {
          this.volumes.fat32.mounted = false;
          snapshotDirty = true;
        }
        break;
      }

      case 'fsck_clean': {
        const vol = this.volumes[ev.fstype];
        vol.lastFsck = {
          volume: ev.fstype,
          ok: true,
          repaired: ev.repaired,
          mountedRejected: false,
          raw: ev.raw,
          at: Date.now(),
        };
        snapshotDirty = true;
        break;
      }

      default:
        break;
    }

    // Dispatch waiters in order
    for (let i = this.eventWaiters.length - 1; i >= 0; i--) {
      const w = this.eventWaiters[i];
      if (w.predicate(ev)) {
        this.eventWaiters.splice(i, 1);
        w.resolve(ev);
      }
    }

    if (snapshotDirty) {
      this.emitSnapshot();
    }
  }

  private checkPrebuiltExists(arch: Arch): { kernel: string; fsImg: string } {
    const kernel = path.join(this.repoRoot, 'build', arch, 'kernel', 'kernel');
    const fsImg = path.join(this.repoRoot, 'build', arch, 'fs.img');
    if (!fs.existsSync(kernel)) {
      throw new Error(
        `Missing prebuilt ${arch} kernel: ${kernel}. Run: make -C src ARCH=${arch} kernel/kernel fs.img`
      );
    }
    if (!fs.existsSync(fsImg)) {
      throw new Error(
        `Missing prebuilt ${arch} fs.img: ${fsImg}. Run: make -C src ARCH=${arch} kernel/kernel fs.img`
      );
    }
    return { kernel, fsImg };
  }

  async start(arch: Arch = 'riscv', reason = 'boot'): Promise<SessionSnapshot> {
    await this.stop();
    const myGen = ++this.generation;
    this.arch = arch;
    this.sessionId = `${arch}-${Date.now().toString(36)}`;
    this.parser.reset();
    this.rawLog = '';
    this.terminalHistory = '';
    this.services = makeInitialServices();
    this.volumes = makeInitialVolumes();
    this.shPid = null;
    this.shPrevPid = null;
    this.shRecoveryMs = null;
    this.shVerified = false;
    this.ready = false;
    this.bootMs = null;
    this.bootedAt = Date.now();
    this.busy = true;
    this.busyLabel = `启动 ${arch === 'riscv' ? 'RV64' : 'LA64'} QEMU...`;
    this.queue = Promise.resolve();
    this.suppressTerminal = false;
    this.pendingKillStart.clear();

    this.emit('terminal_reset', { arch, reason });
    this.emitSnapshot();

    const { fsImg } = this.checkPrebuiltExists(arch);
    const tmpImg = path.join(
      os.tmpdir(),
      `xv6-web-${arch}-${process.pid}-${Date.now()}.img`
    );
    copyDiskImageIsolated(fsImg, tmpImg);
    this.tmpFsImg = tmpImg;

    const srcDir = path.join(this.repoRoot, 'src');
    const bootStart = performance.now();

    const child = spawn(
      'make',
      ['-s', `ARCH=${arch}`, 'CPUS=3', `FSIMG=${tmpImg}`, 'qemu-prebuilt'],
      {
        cwd: srcDir,
        detached: true,
        stdio: ['pipe', 'pipe', 'pipe'],
      }
    );
    this.proc = child;

    const onChunk = (buf: Buffer) => {
      if (myGen !== this.generation) return;
      const text = buf.toString('utf8');
      this.rawLog += text;
      const events = this.parser.feed(text);
      for (const ev of events) {
        this.handleTelemetryEvent(ev);
      }
      this.appendTerminal(text);
      this.notifyOutputWaiters();
    };

    child.stdout?.on('data', onChunk);
    child.stderr?.on('data', onChunk);
    child.on('exit', (code, sig) => {
      if (myGen !== this.generation) return;
      this.ready = false;
      this.busy = false;
      this.busyLabel = null;
      this.rejectAllWaiters(`QEMU exited (code=${code}, sig=${sig})`);
      this.emitSnapshot();
    });

    try {
      await this.waitForPromptSince(0, 15000, 60);
      this.bootMs = Math.round(performance.now() - bootStart);

      // One-time silent Ctrl-P probe at cold boot to read real kernel PIDs
      // without cluttering the clean boot terminal.
      await this.silentProcdumpProbe();

      for (const id of ALL_SERVICES) {
        if (this.services[id].status === 'booting' && this.services[id].pid !== null) {
          this.services[id].status = 'healthy';
        }
      }

      this.ready = true;
      this.busy = false;
      this.busyLabel = null;
      this.emitSnapshot();
      return this.getSnapshot();
    } catch (err) {
      this.busy = false;
      this.busyLabel = null;
      this.emitSnapshot();
      throw err;
    }
  }

  private async silentProcdumpProbe(): Promise<boolean> {
    if (!this.proc?.stdin || this.proc.killed || this.proc.stdin.destroyed) {
      return false;
    }
    // If consoled or uartd has already been fused, Ctrl-P cannot reach procdump().
    if (
      this.services.consoled.status === 'fused' ||
      this.services.uartd.status === 'fused'
    ) {
      return false;
    }

    const beforeLen = this.rawLog.length;
    const collector = {
      services: new Map<ServiceId, { pid: number; procState: string }>(),
      shPid: null as number | null,
    };
    this.probeCollector = collector;
    this.suppressTerminal = true;
    try {
      this.proc.stdin.write('ps\n');
      const deadline = Date.now() + 1200;
      let lastLen = beforeLen;
      let quietSince: number | null = null;
      while (Date.now() < deadline) {
        await this.waitForOutputTick(35);
        if (this.rawLog.length !== lastLen) {
          lastLen = this.rawLog.length;
          quietSince = null;
          continue;
        }
        const hasInit = collector.services.has('init');
        if (lastLen > beforeLen) {
          if (quietSince === null) quietSince = Date.now();
          if (
            (hasInit && Date.now() - quietSince >= 75) ||
            Date.now() - quietSince >= 200
          ) {
            break;
          }
        }
      }

      if (!collector.services.has('init')) {
        return false;
      }

      // Reconcile every service against the authoritative kernel proc[] dump.
      for (const id of ALL_SERVICES) {
        const seen = collector.services.get(id);
        const svc = this.services[id];
        if (seen) {
          svc.pid = seen.pid;
          svc.procState = seen.procState;
          if (id === 'init') {
            svc.status = svc.verified ? 'protected' : 'healthy';
          } else {
            svc.status = 'healthy';
          }
        } else {
          svc.pid = null;
          svc.procState = 'closed';
          svc.status = 'fused';
        }
      }
      if (collector.shPid !== null) {
        this.shPid = collector.shPid;
      }
      this.emitSnapshot();
      return true;
    } finally {
      this.probeCollector = null;
      this.suppressTerminal = false;
    }
  }

  async stop(): Promise<void> {
    this.generation += 1;
    this.ready = false;
    this.rejectAllWaiters('Session stopped');

    const child = this.proc;
    this.proc = null;

    if (child && child.pid) {
      const pgid = child.pid;
      try {
        if (child.stdin && !child.stdin.destroyed) {
          child.stdin.write('\x01x');
        }
      } catch {
        // ignore broken pipe
      }
      await sleep(120);
      try {
        process.kill(-pgid, 'SIGTERM');
      } catch {
        // already dead
      }
      await sleep(200);
      try {
        process.kill(-pgid, 'SIGKILL');
      } catch {
        // already dead
      }
    }

    const tmp = this.tmpFsImg;
    this.tmpFsImg = null;
    if (tmp) {
      try {
        fs.unlinkSync(tmp);
      } catch {
        // already removed
      }
    }
  }

  private enqueue<T>(label: string, task: () => Promise<T>): Promise<T> {
    const enqueueGen = this.generation;
    const run = async (): Promise<T> => {
      if (this.generation !== enqueueGen || !this.ready || !this.proc?.stdin) {
        throw new Error('QEMU session is not ready');
      }
      this.busy = true;
      this.busyLabel = label;
      this.emitSnapshot();
      try {
        return await task();
      } finally {
        if (this.generation === enqueueGen) {
          this.busy = false;
          this.busyLabel = null;
          this.emitSnapshot();
        }
      }
    };

    const resultPromise = this.queue.then(run, run);
    this.queue = resultPromise.then(
      () => undefined,
      () => undefined
    );
    return resultPromise;
  }

  private async writeChunked(text: string): Promise<void> {
    const stdin = this.proc?.stdin;
    if (!stdin || stdin.destroyed) {
      throw new Error('QEMU stdin is closed');
    }
    const buf = Buffer.from(text, 'utf8');
    for (let off = 0; off < buf.length; off += UART_CHUNK_BYTES) {
      const slice = buf.subarray(off, Math.min(buf.length, off + UART_CHUNK_BYTES));
      stdin.write(slice);
      if (off + UART_CHUNK_BYTES < buf.length) {
        await sleep(UART_CHUNK_DELAY_MS);
      }
    }
  }

  private async waitForPromptSince(
    startOffset: number,
    timeoutMs: number,
    quietMs = 80
  ): Promise<string> {
    const deadline = Date.now() + timeoutMs;
    let lastLen = this.rawLog.length;
    let quietSince: number | null = null;

    while (Date.now() < deadline) {
      if (!this.proc || this.proc.exitCode !== null) {
        throw new Error('QEMU process exited unexpectedly');
      }
      const slice = this.rawLog.slice(startOffset);
      const curLen = this.rawLog.length;
      if (curLen !== lastLen) {
        lastLen = curLen;
        quietSince = null;
        await this.waitForOutputTick(50);
        continue;
      }

      if (slice.length > 0 && /\$\s*$/.test(slice)) {
        if (quietSince === null) quietSince = Date.now();
        if (Date.now() - quietSince >= quietMs) {
          return slice;
        }
      }
      await this.waitForOutputTick(40);
    }

    throw new Error(`Timed out waiting for xv6 shell prompt (${timeoutMs}ms)`);
  }

  async execCommand(
    command: string,
    opts?: {
      timeoutMs?: number;
      label?: string;
      quietMs?: number;
      syncProcsAfter?: boolean;
      resetNonRootMountsAfter?: boolean;
    }
  ): Promise<ExecCommandResult> {
    const cleanCmd = command.replace(/[\r\n]+/g, ' ').trim();
    if (!cleanCmd) {
      throw new Error('Empty command');
    }
    return this.enqueue(opts?.label ?? cleanCmd, async () => {
      const pulses = inferCommandPulses(cleanCmd);
      for (const p of pulses) {
        this.emitPulse(p.edges, p.kind, p.label);
      }
      const t0 = performance.now();
      const startOff = this.rawLog.length;
      await this.writeChunked(cleanCmd + '\n');
      const raw = await this.waitForPromptSince(
        startOff,
        opts?.timeoutMs ?? 20000,
        opts?.quietMs ?? 90
      );
      const wallMs = Math.round(performance.now() - t0);

      if (opts?.resetNonRootMountsAfter) {
        this.volumes.ext2.mounted = false;
        this.volumes.fat32.mounted = false;
        this.emitSnapshot();
      }
      if (
        opts?.syncProcsAfter ||
        raw.includes('init: restarted ') ||
        raw.includes('crash loop detected') ||
        raw.includes('init: starting sh')
      ) {
        await this.silentProcdumpProbe();
      }

      return {
        raw,
        body: extractCommandBody(raw, cleanCmd),
        wallMs,
      };
    });
  }

  async writeFileViaCat(pathStr: string, content: string): Promise<ExecCommandResult> {
    return this.enqueue(`写入 ${pathStr}`, async () => {
      const pulses = inferCommandPulses(`cat > ${pathStr}`);
      for (const p of pulses) {
        this.emitPulse(p.edges, p.kind, p.label);
      }
      const t0 = performance.now();
      const startOff = this.rawLog.length;
      const cmd = `cat > ${pathStr}`;
      await this.writeChunked(cmd + '\n');
      await sleep(140);

      // Stream payload line-by-line / chunked to respect 128B UART FIFO
      // and consoled's 512B canonical line buffer.
      const normalized = content.replace(/\r\n/g, '\n');
      if (normalized.length > 0) {
        const lines = normalized.split('\n');
        for (let i = 0; i < lines.length; i++) {
          const isLast = i === lines.length - 1;
          const piece = isLast ? lines[i] : lines[i] + '\n';
          if (piece.length > 0) {
            await this.writeChunked(piece);
            await sleep(25);
          }
        }
      }

      // If payload did not end with '\n' and is non-empty, consoled requires
      // a first Ctrl-D to flush the partial line and a second Ctrl-D for 0-byte EOF.
      if (normalized.length > 0 && !normalized.endsWith('\n')) {
        this.proc?.stdin?.write('\x04');
        await sleep(50);
      }
      this.proc?.stdin?.write('\x04');

      const raw = await this.waitForPromptSince(startOff, 15000, 100);
      return {
        raw,
        body: extractCommandBody(raw, cmd),
        wallMs: Math.round(performance.now() - t0),
      };
    });
  }

  private inboundEdgesFor(service: ServiceId): string[] {
    switch (service) {
      case 'init':
        return ['init-vfsd'];
      case 'vfsd':
        return ['sh-vfsd'];
      case 'xv6fsd':
        return ['vfsd-xv6fsd'];
      case 'ext2d':
        return ['vfsd-ext2d'];
      case 'fat32d':
        return ['vfsd-fat32d'];
      case 'consoled':
        return ['vfsd-consoled'];
      case 'virtio_diskd':
        return ['xv6fsd-virtio', 'ext2d-virtio', 'fat32d-virtio'];
      case 'uartd':
        return ['consoled-uartd'];
    }
  }

  private async waitForConsoleShellSettle(
    service: ServiceId,
    startOff: number,
    shStartedPromise: Promise<number | null>
  ): Promise<void> {
    if (service === 'vfsd') {
      // Killing vfsd always invalidates the existing sh FD table, so init always
      // prints `init: starting sh` followed by a fresh `$ ` prompt.
      const shOff = await shStartedPromise;
      await this.waitForPromptSince(shOff ?? startOff, 8000, 90);
      await this.silentProcdumpProbe();
      return;
    }

    if (service === 'consoled' || service === 'uartd') {
      // Killing consoled/uartd usually causes sh's blocked read(0) to return EOF
      // and init to respawn sh (`init: starting sh\n$ `), though occasionally sh
      // survives if restart finishes before sh loops back to read(0). Handle both.
      const shOff = await Promise.race([
        shStartedPromise,
        sleep(450).then(() => null),
      ]);
      if (shOff !== null) {
        await this.waitForPromptSince(shOff, 6000, 90);
      } else {
        // Ensure any trailing prompt byte has drained cleanly
        await sleep(120);
      }
      await this.silentProcdumpProbe();
      return;
    }

    // Regular backend services (xv6fsd, ext2d, fat32d, virtio_diskd):
    // Wait briefly for sh's `$ ` prompt (which may arrive before or after init's
    // async restart notice) and let any immediate auto-remount settle.
    await sleep(100);
  }

  async killShell(): Promise<KillResult> {
    return this.enqueue('终止 sh (用户态 Shell)', async () => {
      await this.silentProcdumpProbe();
      const oldPid = this.shPid;
      if (oldPid === null) {
        return {
          service: 'sh',
          outcome: 'error',
          oldPid: null,
          newPid: null,
          recoveryMs: null,
          message: '当前无活动交互 Shell，请点击 RESET 恢复',
          raw: '',
        };
      }

      const t0 = performance.now();
      const startOff = this.rawLog.length;
      this.emitPulse(['sh-vfsd'], 'dead', 'kill sh');

      const waitSh = this.waitForEvent(
        (ev) => ev.kind === 'sh_started',
        8000,
        'Timed out waiting for init: starting sh after killing sh'
      ).then(() => {
        const idx = this.rawLog.lastIndexOf('init: starting sh');
        return idx >= startOff ? idx : startOff;
      });

      await this.writeChunked(`kill ${oldPid}\n`);
      const shOff = await waitSh;
      await this.waitForPromptSince(shOff, 6000, 90);
      const recoveryMs = Math.max(1, Math.round(performance.now() - t0));
      await this.silentProcdumpProbe();

      this.shPrevPid = oldPid;
      this.shRecoveryMs = recoveryMs;
      this.shVerified = true;
      this.emitPulse(['init-vfsd', 'sh-vfsd'], 'init', `init → sh #${this.shPid ?? '?'}`);
      this.emit('service_event', {
        event: 'restarted',
        service: 'sh',
        oldPid,
        newPid: this.shPid,
        recoveryMs,
        raw: `init: starting sh (pid ${this.shPid ?? '?'})`,
      });
      this.emitSnapshot();

      return {
        service: 'sh',
        outcome: 'restarted',
        oldPid,
        newPid: this.shPid,
        recoveryMs,
        message: `sh PID ${oldPid} → ${this.shPid ?? '?'}（${recoveryMs} ms 由 init 重建）`,
        raw: this.rawLog.slice(startOff),
      };
    });
  }

  async killService(service: ServiceId): Promise<KillResult> {
    return this.enqueue(`终止 ${service}`, async () => {
      // Reconcile PIDs directly from kernel proc[] before killing so prior tests
      // or manual terminal commands can never cause a stale-PID kill.
      await this.silentProcdumpProbe();

      const svc = this.services[service];
      if (service === 'init') {
        const startOff = this.rawLog.length;
        this.emitRecoveryStep('init', 0, 3, '收到 kill 1');
        await this.writeChunked('kill 1\n');
        const raw = await this.waitForPromptSince(startOff, 5000, 80);
        this.emitRecoveryStep('init', 1, 3, 'kkill() 判据拦截');
        await sleep(80);
        this.emitRecoveryStep('init', 2, 3, '返回 -1 保持原 PID 1');

        svc.status = 'protected';
        svc.verified = true;
        svc.lastEventAt = Date.now();
        this.emitPulse(['init-vfsd'], 'init', 'PID 1 防杀保护');
        this.emit('service_event', {
          event: 'protected',
          service: 'init',
          oldPid: 1,
          newPid: 1,
          recoveryMs: null,
          raw: 'kkill(1) rejected by kernel',
        });
        this.emitSnapshot();
        return {
          service: 'init',
          outcome: 'protected',
          oldPid: 1,
          newPid: 1,
          recoveryMs: null,
          message: '内核 kkill() 显式拒绝终止 PID 1，监管进程纹丝不动',
          raw,
        };
      }

      if (svc.status === 'fused' || svc.pid === null) {
        return {
          service,
          outcome: 'fused',
          oldPid: svc.prevPid,
          newPid: null,
          recoveryMs: null,
          message: `${service} 端点已熔断关闭，请点击 RESET 恢复`,
          raw: '',
        };
      }

      const targetPid = svc.pid;
      const startOff = this.rawLog.length;
      svc.status = 'recovering';
      this.pendingKillStart.set(service, performance.now());
      this.emitSnapshot();

      this.emitPulse(this.inboundEdgesFor(service), 'dead', 'EIPC_DEAD');
      this.emitRecoveryStep(service, 0, 4, 'EIPC_DEAD');
      if (service === 'virtio_diskd') {
        this.emitPulse(['virtio-kernel'], 'dma', 'DMA 静默 ✓');
        this.emitRecoveryStep(service, 1, 4, 'DMA 静默');
      } else if (service === 'uartd') {
        this.emitPulse(['uartd-kernel'], 'dma', '回收 UART0_IRQ');
        this.emitRecoveryStep(service, 1, 4, '回收 IRQ & MMIO');
      }

      const shStartedPromise: Promise<number | null> =
        service === 'vfsd' || service === 'consoled' || service === 'uartd'
          ? this.waitForEvent(
              (ev) => ev.kind === 'sh_started',
              service === 'vfsd' ? 10000 : 3000,
              `Timed out waiting for init: starting sh after ${service} restart`
            )
              .then(() => {
                const idx = this.rawLog.lastIndexOf('init: starting sh');
                return idx >= startOff ? idx : startOff;
              })
              .catch(() => null)
          : Promise.resolve(null);

      const waitRestartOrFuse = this.waitForEvent(
        (ev) =>
          (ev.kind === 'service_restarted' && ev.service === service) ||
          (ev.kind === 'service_fused' && ev.service === service),
        8000,
        `Timed out waiting for ${service} recovery`
      );

      try {
        await this.writeChunked(`kill ${targetPid}\n`);
        const ev = await waitRestartOrFuse;

        if (ev.kind === 'service_fused') {
          await sleep(100);
          return {
            service,
            outcome: 'fused',
            oldPid: targetPid,
            newPid: null,
            recoveryMs: null,
            message: `${service} 触发崩溃循环熔断，监管端点已关闭`,
            raw: this.rawLog.slice(startOff),
          };
        }

        this.emitRecoveryStep(service, 2, 4, 'init 原位重启');
        await this.waitForConsoleShellSettle(service, startOff, shStartedPromise);
        this.emitRecoveryStep(
          service,
          3,
          4,
          service === 'vfsd' ? '拉起新 sh' : 'PING 上线就绪'
        );

        const updated = this.services[service];
        return {
          service,
          outcome: 'restarted',
          oldPid: targetPid,
          newPid: updated.pid,
          recoveryMs: updated.lastRecoveryMs,
          message: `${service} PID ${targetPid} → ${updated.pid}（${updated.lastRecoveryMs ?? 0} ms 自愈）`,
          raw: this.rawLog.slice(startOff),
        };
      } catch (err) {
        // Never leave a service stuck in `recovering` if anything timed out.
        this.pendingKillStart.delete(service);
        const synced = await this.silentProcdumpProbe();
        if (!synced && this.services[service].status === 'recovering') {
          this.services[service].status =
            this.services[service].pid !== null ? 'healthy' : 'fused';
          this.emitSnapshot();
        }
        throw err;
      }
    });
  }

  async crashLoopService(service: ServiceId): Promise<CrashLoopResult> {
    if (service === 'init') {
      throw new Error('PID 1 (/boot/init) 受内核 kkill() 硬保护，无法触发崩溃循环熔断');
    }

    return this.enqueue(`连杀熔断 ${service}`, async () => {
      await this.silentProcdumpProbe();

      const t0 = performance.now();
      const startOff = this.rawLog.length;
      const pids: number[] = [];
      let attempts = 0;

      try {
        for (let round = 0; round < 7; round++) {
          const svc = this.services[service];
          if (svc.status === 'fused' || svc.pid === null) {
            return {
              service,
              fused: true,
              attempts,
              pids,
              elapsedMs: Math.round(performance.now() - t0),
              message: `${service} 在连续 ${attempts} 次强杀后触发熔断，监管端点已关闭`,
              raw: this.rawLog.slice(startOff),
            };
          }

          const pid = svc.pid;
          pids.push(pid);
          attempts += 1;
          this.pendingKillStart.set(service, performance.now());
          this.emitPulse(this.inboundEdgesFor(service), 'dead', `连杀 #${attempts}`);

          const roundOff = this.rawLog.length;
          const shStartedPromise: Promise<number | null> =
            service === 'vfsd' || service === 'consoled' || service === 'uartd'
              ? this.waitForEvent(
                  (e) => e.kind === 'sh_started',
                  service === 'vfsd' ? 6000 : 2500,
                  `Timed out waiting for sh during ${service} crash-loop`
                )
                  .then(() => {
                    const idx = this.rawLog.lastIndexOf('init: starting sh');
                    return idx >= roundOff ? idx : roundOff;
                  })
                  .catch(() => null)
              : Promise.resolve(null);

          const waiter = this.waitForEvent(
            (ev) =>
              (ev.kind === 'service_restarted' && ev.service === service) ||
              (ev.kind === 'service_fused' && ev.service === service),
            6000,
            `Crash-loop round ${attempts} timed out for ${service}`
          );

          await this.writeChunked(`kill ${pid}\n`);
          const ev = await waiter;
          if (ev.kind === 'service_fused') {
            await sleep(100);
            return {
              service,
              fused: true,
              attempts,
              pids,
              elapsedMs: Math.round(performance.now() - t0),
              message: `${service} 5秒窗连杀 ${attempts} 次触发熔断（crash loop detected, endpoint closed）`,
              raw: this.rawLog.slice(startOff),
            };
          }

          if (service === 'vfsd' || service === 'consoled' || service === 'uartd') {
            const shOff = await Promise.race([
              shStartedPromise,
              sleep(service === 'vfsd' ? 6000 : 400).then(() => null),
            ]);
            if (shOff !== null) {
              await this.waitForPromptSince(shOff, 5000, 80);
            } else {
              await sleep(100);
            }
          } else {
            await sleep(45);
          }
        }

        return {
          service,
          fused: this.services[service].status === 'fused',
          attempts,
          pids,
          elapsedMs: Math.round(performance.now() - t0),
          message: `已完成 ${attempts} 次连续强杀`,
          raw: this.rawLog.slice(startOff),
        };
      } finally {
        this.pendingKillStart.delete(service);
      }
    });
  }

  sendRawStdin(data: string): void {
    if (!this.proc?.stdin || this.proc.stdin.destroyed || this.busy) return;
    // Strip Ctrl-A (\x01) so interactive terminal users cannot accidentally
    // invoke QEMU's monitor escape sequence (\x01 x).
    const safe = data.replace(/\x01/g, '');
    if (!safe) return;
    this.proc.stdin.write(safe);
    this.emitPulse(['uartd-consoled', 'consoled-vfsd'], 'notify', 'CAP_N RX ↑');
  }

  sendCtrlP(): void {
    if (!this.proc?.stdin || this.proc.stdin.destroyed || this.busy) return;
    this.proc.stdin.write('ps\n');
    this.emitPulse(['sh-vfsd', 'vfsd-consoled'], 'call', 'ps -> procd');
  }
}
