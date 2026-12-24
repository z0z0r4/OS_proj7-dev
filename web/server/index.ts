// SPDX-License-Identifier: BSD-2-Clause
// HTTP + WebSocket bridge server for the HN-xv6 Dual-Arch Microkernel Web Console.

import http, { type IncomingMessage, type ServerResponse } from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { WebSocket, WebSocketServer } from 'ws';
import {
  ARCH_PROFILES,
  BENCHMARK_BASELINES,
  INVARIANT_TESTS,
} from '../shared/catalog.js';
import type {
  Arch,
  BenchResult,
  ClientWsMessage,
  InvariantResult,
  InvariantTestId,
  ServerWsMessage,
  ServiceId,
  VolumeId,
} from '../shared/protocol.js';
import { FsBridge } from './fs-bridge.js';
import { QemuSession } from './qemu-session.js';
import { readRepoSource, SourceAccessError } from './source-reader.js';
import {
  isServiceId,
  parseInvariantOutput,
  parseVfsBenchOutput,
} from './telemetry-parser.js';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);

// Resolve repo root from either web/server/ (tsx) or web/dist-server/server/ (compiled)
function resolvePaths(): { repoRoot: string; webRoot: string } {
  let cur = __dirname;
  for (let i = 0; i < 6; i++) {
    if (fs.existsSync(path.join(cur, 'src', 'Makefile')) && fs.existsSync(path.join(cur, 'web', 'package.json'))) {
      return { repoRoot: cur, webRoot: path.join(cur, 'web') };
    }
    cur = path.dirname(cur);
  }
  const fallbackRoot = path.resolve(__dirname, '..', '..');
  return { repoRoot: fallbackRoot, webRoot: path.join(fallbackRoot, 'web') };
}

const MIME_TYPES: Record<string, string> = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'application/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.png': 'image/png',
  '.mp3': 'audio/mpeg',
  '.wav': 'audio/wav',
  '.ico': 'image/x-icon',
};

function sendJson(res: ServerResponse, status: number, payload: unknown): void {
  const body = JSON.stringify(payload);
  res.writeHead(status, {
    'Content-Type': 'application/json; charset=utf-8',
    'Cache-Control': 'no-store',
  });
  res.end(body);
}

async function readJsonBody<T = Record<string, unknown>>(req: IncomingMessage): Promise<T> {
  const chunks: Buffer[] = [];
  let total = 0;
  for await (const chunk of req) {
    const buf = Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk);
    total += buf.length;
    if (total > 64 * 1024) {
      throw new Error('Request payload too large');
    }
    chunks.push(buf);
  }
  if (chunks.length === 0) return {} as T;
  return JSON.parse(Buffer.concat(chunks).toString('utf8')) as T;
}

function serveStaticFile(res: ServerResponse, filePath: string): boolean {
  if (!fs.existsSync(filePath) || !fs.statSync(filePath).isFile()) return false;
  const ext = path.extname(filePath).toLowerCase();
  const mime = MIME_TYPES[ext] ?? 'application/octet-stream';
  res.writeHead(200, { 'Content-Type': mime });
  fs.createReadStream(filePath).pipe(res);
  return true;
}

export function createConsoleServer(opts?: {
  repoRoot?: string;
  webRoot?: string;
  initialArch?: Arch;
  autoBoot?: boolean;
}) {
  const resolved = resolvePaths();
  const repoRoot = opts?.repoRoot ?? resolved.repoRoot;
  const webRoot = opts?.webRoot ?? resolved.webRoot;
  const distDir = path.join(webRoot, 'dist');
  const publicDir = path.join(webRoot, 'public');

  const session = new QemuSession(repoRoot);
  const fsBridge = new FsBridge(session);
  const clients = new Set<WebSocket>();

  const broadcast = (msg: ServerWsMessage) => {
    const raw = JSON.stringify(msg);
    for (const ws of clients) {
      if (ws.readyState === WebSocket.OPEN) {
        ws.send(raw);
      }
    }
  };

  session.on('snapshot', (snapshot) => broadcast({ type: 'snapshot', snapshot }));
  session.on('terminal', (data: string) => broadcast({ type: 'terminal', data }));
  session.on('terminal_reset', (info: { arch: Arch; reason: string }) =>
    broadcast({ type: 'terminal_reset', arch: info.arch, reason: info.reason })
  );
  session.on('pulse', (pulse) => broadcast({ type: 'pulse', pulse }));
  session.on('recovery_step', (step) => broadcast({ type: 'recovery_step', ...step }));
  session.on('service_event', (ev) => broadcast({ type: 'service_event', ...ev }));

  async function runBenchVolume(volume: VolumeId): Promise<BenchResult> {
    const snap = session.getSnapshot();
    const volSvc = volume === 'xv6' ? 'xv6fsd' : volume === 'ext2' ? 'ext2d' : 'fat32d';
    const fused = (['vfsd', 'virtio_diskd', volSvc] as ServiceId[]).filter(
      (s) => snap.services[s].status === 'fused'
    );
    if (fused.length > 0) {
      throw new Error(`${fused.join(', ')} 处于熔断关闭态，请先点击 RESET 恢复后再运行 vfsbench`);
    }
    if (volume !== 'xv6') {
      await fsBridge.mountVolume(volume);
    }
    const cfg =
      volume === 'xv6'
        ? { path: '/bench.tmp', iters: 3, sizeKb: 128 }
        : volume === 'ext2'
          ? { path: '/mnt/b.tmp', iters: 3, sizeKb: 256 }
          : { path: '/fat/b.tmp', iters: 3, sizeKb: 256 };

    const cmd = `vfsbench ${cfg.path} ${cfg.iters} ${cfg.sizeKb}`;
    const res = await session.execCommand(cmd, {
      label: `实机运行 ${cmd}`,
      timeoutMs: 45000,
    });
    const parsed = parseVfsBenchOutput(res.body);
    if (!parsed) {
      throw new Error(`vfsbench 输出解析失败: ${res.body.trim().slice(0, 120)}`);
    }
    return {
      volume,
      path: cfg.path,
      iters: parsed.iters,
      sizeKb: Math.round(parsed.bytes / 1024),
      writeTicks: parsed.writeTicks,
      readTicks: parsed.readTicks,
      wallMs: res.wallMs,
      arch: session.getArch(),
      raw: res.body,
      at: Date.now(),
    };
  }

  async function runInvariant(testId: InvariantTestId): Promise<InvariantResult> {
    const spec = INVARIANT_TESTS.find((t) => t.id === testId);
    if (!spec) {
      throw new Error(`Unknown invariant test: ${testId}`);
    }
    const snap = session.getSnapshot();
    if (testId === 'svcrecovertest' || testId === 'fscktest') {
      const required: ServiceId[] =
        testId === 'svcrecovertest'
          ? ['uartd', 'consoled', 'virtio_diskd', 'xv6fsd', 'ext2d', 'fat32d', 'vfsd']
          : ['ext2d', 'fat32d', 'virtio_diskd', 'vfsd'];
      const fusedList = required.filter((s) => snap.services[s].status === 'fused');
      if (fusedList.length > 0) {
        throw new Error(
          `${fusedList.join(', ')} 处于熔断关闭态，请先点击右下角 RESET 恢复后再运行 ${spec.title}`
        );
      }
      // fscktest starts with clean offline fsck on dev 2 & 3, which is rejected
      // if /mnt or /fat is currently mounted (e.g. after mountAll / Theater / vfsbench).
      if (testId === 'fscktest') {
        if (snap.volumes.ext2.mounted) {
          await fsBridge.umountVolume('ext2');
        }
        if (snap.volumes.fat32.mounted) {
          await fsBridge.umountVolume('fat32');
        }
      }
      await session.waitCrashWindowCooldown(required);
    }

    const timeoutMs = testId === 'svcrecovertest' ? 120000 : 45000;
    const res = await session.execCommand(spec.cmd, {
      label: `运行 ${spec.title}`,
      timeoutMs,
      quietMs: 120,
      syncProcsAfter: true,
      resetNonRootMountsAfter: testId === 'svcrecovertest' || testId === 'fscktest',
    });
    const verdict = parseInvariantOutput(testId, res.body);
    return {
      id: testId,
      passed: verdict.passed,
      wallMs: res.wallMs,
      summary: verdict.summary,
      raw: res.body,
      at: Date.now(),
    };
  }

  const server = http.createServer(async (req, res) => {
    try {
      const url = new URL(req.url ?? '/', 'http://127.0.0.1');
      const pathname = url.pathname;
      const method = req.method ?? 'GET';

      if (pathname.startsWith('/api/')) {
        if (method === 'GET' && pathname === '/api/state') {
          return sendJson(res, 200, {
            snapshot: session.getSnapshot(),
            archProfiles: ARCH_PROFILES,
            benchmarks: BENCHMARK_BASELINES,
          });
        }

        if (method === 'GET' && pathname === '/api/narration') {
          const manifestPath = path.join(publicDir, 'audio', 'narration.json');
          if (!fs.existsSync(manifestPath)) {
            return sendJson(res, 404, { error: 'narration.json not found' });
          }
          const manifest = JSON.parse(fs.readFileSync(manifestPath, 'utf8')) as {
            version: number;
            totalDurationSec: number;
            cues: Array<Record<string, unknown> & { audioFile?: string }>;
          };
          const cues = manifest.cues.map((cue) => ({
            ...cue,
            audioAvailable:
              typeof cue.audioFile === 'string' &&
              fs.existsSync(path.join(publicDir, 'audio', cue.audioFile)),
          }));
          return sendJson(res, 200, { ...manifest, cues });
        }

        if (method === 'POST' && pathname === '/api/session/arch') {
          const body = await readJsonBody<{ arch?: Arch }>(req);
          if (body.arch !== 'riscv' && body.arch !== 'loongarch') {
            return sendJson(res, 400, { error: 'arch must be riscv or loongarch' });
          }
          const snapshot = await session.start(body.arch, 'switch_arch');
          return sendJson(res, 200, { snapshot });
        }

        if (method === 'POST' && pathname === '/api/session/reset') {
          const snapshot = await session.start(session.getArch(), 'reset');
          return sendJson(res, 200, { snapshot });
        }

        if (method === 'POST' && pathname === '/api/service/kill') {
          const body = await readJsonBody<{ service?: string }>(req);
          if (body.service === 'sh') {
            const result = await session.killShell();
            return sendJson(res, 200, { result, snapshot: session.getSnapshot() });
          }
          if (!body.service || !isServiceId(body.service)) {
            return sendJson(res, 400, { error: 'Invalid service name' });
          }
          const result = await session.killService(body.service as ServiceId);
          return sendJson(res, 200, { result, snapshot: session.getSnapshot() });
        }

        if (method === 'POST' && pathname === '/api/service/crash-loop') {
          const body = await readJsonBody<{ service?: string }>(req);
          if (!body.service || !isServiceId(body.service)) {
            return sendJson(res, 400, { error: 'Invalid service name' });
          }
          const result = await session.crashLoopService(body.service as ServiceId);
          return sendJson(res, 200, { result, snapshot: session.getSnapshot() });
        }

        if (method === 'POST' && pathname === '/api/exec') {
          const body = await readJsonBody<{ command?: string; timeoutMs?: number }>(req);
          if (!body.command || typeof body.command !== 'string') {
            return sendJson(res, 400, { error: 'Missing command' });
          }
          const result = await session.execCommand(body.command, {
            timeoutMs: body.timeoutMs,
          });
          return sendJson(res, 200, { result, snapshot: session.getSnapshot() });
        }

        if (method === 'POST' && pathname === '/api/fs/mount') {
          const body = await readJsonBody<{ volume?: VolumeId }>(req);
          if (body.volume !== 'xv6' && body.volume !== 'ext2' && body.volume !== 'fat32') {
            return sendJson(res, 400, { error: 'Invalid volume' });
          }
          const result = await fsBridge.mountVolume(body.volume);
          return sendJson(res, 200, { result, snapshot: session.getSnapshot() });
        }

        if (method === 'POST' && pathname === '/api/fs/umount') {
          const body = await readJsonBody<{ volume?: VolumeId }>(req);
          if (body.volume !== 'ext2' && body.volume !== 'fat32') {
            return sendJson(res, 400, { error: 'Only ext2 or fat32 can be unmounted' });
          }
          const result = await fsBridge.umountVolume(body.volume);
          return sendJson(res, 200, { result, snapshot: session.getSnapshot() });
        }

        if (method === 'POST' && pathname === '/api/fs/mount-all') {
          const result = await fsBridge.mountAll();
          return sendJson(res, 200, { result, snapshot: session.getSnapshot() });
        }

        if (method === 'GET' && pathname === '/api/fs/ls') {
          const dirPath = url.searchParams.get('path') ?? '/';
          const entries = await fsBridge.listDir(dirPath);
          return sendJson(res, 200, { path: dirPath, entries, snapshot: session.getSnapshot() });
        }

        if (method === 'GET' && pathname === '/api/fs/read') {
          const filePath = url.searchParams.get('path') ?? '';
          const result = await fsBridge.readFile(filePath);
          return sendJson(res, 200, result);
        }

        if (method === 'POST' && pathname === '/api/fs/write') {
          const body = await readJsonBody<{ path?: string; content?: string }>(req);
          const result = await fsBridge.writeFile(body.path ?? '', body.content ?? '');
          return sendJson(res, 200, result);
        }

        if (method === 'POST' && pathname === '/api/fs/mkdir') {
          const body = await readJsonBody<{ path?: string }>(req);
          const result = await fsBridge.makeDir(body.path ?? '');
          return sendJson(res, 200, result);
        }

        if (method === 'POST' && pathname === '/api/fs/rm') {
          const body = await readJsonBody<{ path?: string }>(req);
          const result = await fsBridge.removePath(body.path ?? '');
          return sendJson(res, 200, result);
        }

        if (method === 'POST' && pathname === '/api/fs/copy') {
          const body = await readJsonBody<{ src?: string; dst?: string }>(req);
          const result = await fsBridge.copyFile(body.src ?? '', body.dst ?? '');
          return sendJson(res, 200, result);
        }

        if (method === 'POST' && pathname === '/api/fs/fsck') {
          const body = await readJsonBody<{ volume?: 'ext2' | 'fat32'; cycle?: boolean }>(req);
          if (body.volume !== 'ext2' && body.volume !== 'fat32') {
            return sendJson(res, 400, { error: 'fsck supports ext2 or fat32' });
          }
          if (body.cycle) {
            const result = await fsBridge.runFsckCycle(body.volume);
            return sendJson(res, 200, { result, snapshot: session.getSnapshot() });
          }
          const result = await fsBridge.runFsck(body.volume);
          return sendJson(res, 200, { result, snapshot: session.getSnapshot() });
        }

        if (method === 'POST' && pathname === '/api/bench/run') {
          const body = await readJsonBody<{ volume?: VolumeId | 'all' }>(req);
          const target = body.volume ?? 'ext2';
          if (target === 'all') {
            const results: BenchResult[] = [];
            for (const v of ['xv6', 'ext2', 'fat32'] as VolumeId[]) {
              results.push(await runBenchVolume(v));
            }
            return sendJson(res, 200, { results, snapshot: session.getSnapshot() });
          }
          if (target !== 'xv6' && target !== 'ext2' && target !== 'fat32') {
            return sendJson(res, 400, { error: 'Invalid benchmark volume' });
          }
          const result = await runBenchVolume(target);
          return sendJson(res, 200, { results: [result], snapshot: session.getSnapshot() });
        }

        if (method === 'POST' && pathname === '/api/verify/run') {
          const body = await readJsonBody<{ test?: InvariantTestId }>(req);
          if (
            body.test !== 'ipctest' &&
            body.test !== 'svcrecovertest' &&
            body.test !== 'fscktest' &&
            body.test !== 'dvmmap_pmem'
          ) {
            return sendJson(res, 400, { error: 'Invalid invariant test id' });
          }
          const result = await runInvariant(body.test);
          return sendJson(res, 200, { result, snapshot: session.getSnapshot() });
        }

        if (method === 'GET' && pathname === '/api/source') {
          const relPath = url.searchParams.get('path') ?? '';
          const parseOpt = (k: string) => {
            const v = url.searchParams.get(k);
            return v ? Number(v) : undefined;
          };
          const result = readRepoSource(repoRoot, relPath, {
            startLine: parseOpt('start'),
            endLine: parseOpt('end'),
            highlightStart: parseOpt('highlightStart'),
            highlightEnd: parseOpt('highlightEnd'),
            anchor: url.searchParams.get('anchor') ?? undefined,
            span: parseOpt('span'),
          });
          return sendJson(res, 200, result);
        }

        return sendJson(res, 404, { error: `Unknown API route: ${pathname}` });
      }

      // Serve static audio assets from web/public/audio/ or built web/dist/
      const cleanRel = pathname === '/' ? 'index.html' : pathname.replace(/^\/+/, '');
      const safeRel = path.posix.normalize(cleanRel);
      if (!safeRel.startsWith('..')) {
        if (safeRel.startsWith('audio/')) {
          const pubFile = path.join(publicDir, safeRel);
          if (serveStaticFile(res, pubFile)) return;
        }
        const distFile = path.join(distDir, safeRel);
        if (serveStaticFile(res, distFile)) return;
        const distIndex = path.join(distDir, 'index.html');
        if (!pathname.includes('.') && serveStaticFile(res, distIndex)) return;
      }

      res.writeHead(404, { 'Content-Type': 'text/plain; charset=utf-8' });
      res.end('Not found. Run `npm run build` in web/ or open Vite dev server on :5173.');
    } catch (err) {
      if (err instanceof SourceAccessError) {
        return sendJson(res, err.statusCode, { error: err.message });
      }
      const msg = err instanceof Error ? err.message : String(err);
      return sendJson(res, 500, { error: msg });
    }
  });

  const wss = new WebSocketServer({ server, path: '/ws' });
  wss.on('connection', (ws) => {
    clients.add(ws);
    ws.send(JSON.stringify({ type: 'snapshot', snapshot: session.getSnapshot() } satisfies ServerWsMessage));
    const hist = session.getTerminalHistory();
    if (hist) {
      ws.send(JSON.stringify({ type: 'terminal', data: hist } satisfies ServerWsMessage));
    }

    ws.on('message', (raw) => {
      try {
        const msg = JSON.parse(raw.toString('utf8')) as ClientWsMessage;
        if (msg.type === 'stdin' && typeof msg.data === 'string') {
          session.sendRawStdin(msg.data);
        } else if (msg.type === 'ctrl_p') {
          session.sendCtrlP();
        }
      } catch {
        // ignore malformed client frames
      }
    });

    ws.on('close', () => {
      clients.delete(ws);
    });
  });

  const shutdown = async () => {
    wss.close();
    server.close();
    await session.stop();
  };

  const boot = async () => {
    if (opts?.autoBoot !== false) {
      return await session.start(opts?.initialArch ?? 'loongarch', 'initial_boot');
    }
    return session.getSnapshot();
  };

  return { server, wss, session, fsBridge, boot, shutdown };
}

// Run standalone when executed directly
const isMain =
  process.argv[1] &&
  path.resolve(process.argv[1]) === path.resolve(__filename);

if (isMain) {
  const port = Number(process.env.PORT ?? 4173);
  const host = process.env.HOST ?? '127.0.0.1';
  const initialArch: Arch =
    process.env.ARCH === 'riscv' ? 'riscv' : 'loongarch';

  const app = createConsoleServer({ initialArch, autoBoot: true });

  const handleSignal = async (sig: string) => {
    console.log(`\n[web-console] received ${sig}, shutting down QEMU cleanly...`);
    await app.shutdown();
    process.exit(0);
  };

  process.on('SIGINT', () => void handleSignal('SIGINT'));
  process.on('SIGTERM', () => void handleSignal('SIGTERM'));

  app.server.listen(port, host, () => {
    console.log(`[web-console] server listening on http://${host}:${port}`);
    app.boot().then(
      (snap) => {
        console.log(
          `[web-console] ${snap.arch} QEMU ready in ${snap.bootMs}ms (sh pid=${snap.shPid})`
        );
      },
      (err) => {
        console.error('[web-console] initial QEMU boot failed:', err);
      }
    );
  });
}
