// SPDX-License-Identifier: BSD-2-Clause
// Typed REST + WebSocket client for the HN-xv6 Web Console server.

import type {
  Arch,
  BenchResult,
  ClientWsMessage,
  CrashLoopResult,
  FsckResult,
  FsEntry,
  InvariantResult,
  InvariantTestId,
  KillResult,
  ServerWsMessage,
  ServiceId,
  SessionSnapshot,
  SourceResponse,
  VolumeId,
} from '../../shared/protocol';

async function apiFetch<T>(url: string, init?: RequestInit): Promise<T> {
  const res = await fetch(url, {
    headers: { 'Content-Type': 'application/json', ...(init?.headers ?? {}) },
    ...init,
  });
  const data = (await res.json().catch(() => ({}))) as T & { error?: string };
  if (!res.ok) {
    throw new Error(data.error || `HTTP ${res.status}`);
  }
  return data;
}

export const consoleApi = {
  getState: () => apiFetch<{ snapshot: SessionSnapshot }>('/api/state'),

  switchArch: (arch: Arch) =>
    apiFetch<{ snapshot: SessionSnapshot }>('/api/session/arch', {
      method: 'POST',
      body: JSON.stringify({ arch }),
    }),

  resetSession: () =>
    apiFetch<{ snapshot: SessionSnapshot }>('/api/session/reset', {
      method: 'POST',
      body: JSON.stringify({}),
    }),

  killService: (service: ServiceId | 'sh') =>
    apiFetch<{ result: KillResult; snapshot: SessionSnapshot }>('/api/service/kill', {
      method: 'POST',
      body: JSON.stringify({ service }),
    }),

  crashLoopService: (service: ServiceId) =>
    apiFetch<{ result: CrashLoopResult; snapshot: SessionSnapshot }>(
      '/api/service/crash-loop',
      {
        method: 'POST',
        body: JSON.stringify({ service }),
      }
    ),

  execCommand: (command: string, timeoutMs?: number) =>
    apiFetch<{
      result: { raw: string; body: string; wallMs: number };
      snapshot: SessionSnapshot;
    }>('/api/exec', {
      method: 'POST',
      body: JSON.stringify({ command, timeoutMs }),
    }),

  mountVolume: (volume: VolumeId) =>
    apiFetch<{ result: { mounted: boolean; raw: string }; snapshot: SessionSnapshot }>(
      '/api/fs/mount',
      {
        method: 'POST',
        body: JSON.stringify({ volume }),
      }
    ),

  umountVolume: (volume: 'ext2' | 'fat32') =>
    apiFetch<{ result: { mounted: boolean; raw: string }; snapshot: SessionSnapshot }>(
      '/api/fs/umount',
      {
        method: 'POST',
        body: JSON.stringify({ volume }),
      }
    ),

  mountAll: () =>
    apiFetch<{
      result: { ext2: boolean; fat32: boolean; raw: string };
      snapshot: SessionSnapshot;
    }>('/api/fs/mount-all', {
      method: 'POST',
      body: JSON.stringify({}),
    }),

  listDir: (dirPath: string) =>
    apiFetch<{ path: string; entries: FsEntry[]; snapshot: SessionSnapshot }>(
      `/api/fs/ls?path=${encodeURIComponent(dirPath)}`
    ),

  readFile: (filePath: string) =>
    apiFetch<{ path: string; content: string }>(
      `/api/fs/read?path=${encodeURIComponent(filePath)}`
    ),

  writeFile: (filePath: string, content: string) =>
    apiFetch<{ path: string; bytes: number }>('/api/fs/write', {
      method: 'POST',
      body: JSON.stringify({ path: filePath, content }),
    }),

  makeDir: (dirPath: string) =>
    apiFetch<{ path: string; raw: string }>('/api/fs/mkdir', {
      method: 'POST',
      body: JSON.stringify({ path: dirPath }),
    }),

  removePath: (targetPath: string) =>
    apiFetch<{ path: string; raw: string }>('/api/fs/rm', {
      method: 'POST',
      body: JSON.stringify({ path: targetPath }),
    }),

  copyFile: (src: string, dst: string) =>
    apiFetch<{ src: string; dst: string; raw: string }>('/api/fs/copy', {
      method: 'POST',
      body: JSON.stringify({ src, dst }),
    }),

  runFsck: (volume: 'ext2' | 'fat32') =>
    apiFetch<{ result: FsckResult; snapshot: SessionSnapshot }>('/api/fs/fsck', {
      method: 'POST',
      body: JSON.stringify({ volume }),
    }),

  runFsckCycle: (volume: 'ext2' | 'fat32') =>
    apiFetch<{
      result: { umounted: boolean; fsck: FsckResult; remounted: boolean };
      snapshot: SessionSnapshot;
    }>('/api/fs/fsck', {
      method: 'POST',
      body: JSON.stringify({ volume, cycle: true }),
    }),

  runBench: (volume: VolumeId | 'all') =>
    apiFetch<{ results: BenchResult[]; snapshot: SessionSnapshot }>('/api/bench/run', {
      method: 'POST',
      body: JSON.stringify({ volume }),
    }),

  runInvariant: (test: InvariantTestId) =>
    apiFetch<{ result: InvariantResult; snapshot: SessionSnapshot }>('/api/verify/run', {
      method: 'POST',
      body: JSON.stringify({ test }),
    }),

  readSource: (
    path: string,
    highlightStart?: number,
    highlightEnd?: number,
    anchor?: string,
    span?: number
  ) => {
    const qs = new URLSearchParams({ path });
    if (highlightStart !== undefined) qs.set('highlightStart', String(highlightStart));
    if (highlightEnd !== undefined) qs.set('highlightEnd', String(highlightEnd));
    if (anchor) qs.set('anchor', anchor);
    if (span !== undefined) qs.set('span', String(span));
    return apiFetch<SourceResponse>(`/api/source?${qs.toString()}`);
  },
};

export function connectConsoleWs(
  onMessage: (msg: ServerWsMessage) => void,
  onStatusChange?: (connected: boolean) => void
): {
  send: (msg: ClientWsMessage) => void;
  close: () => void;
} {
  let ws: WebSocket | null = null;
  let closed = false;
  let retryTimer: number | null = null;

  const open = () => {
    if (closed) return;
    const proto = window.location.protocol === 'https:' ? 'wss:' : 'ws:';
    const url = `${proto}//${window.location.host}/ws`;
    ws = new WebSocket(url);

    ws.onopen = () => onStatusChange?.(true);
    ws.onmessage = (ev) => {
      try {
        const parsed = JSON.parse(String(ev.data)) as ServerWsMessage;
        onMessage(parsed);
      } catch {
        // ignore malformed frames
      }
    };
    ws.onclose = () => {
      onStatusChange?.(false);
      if (!closed) {
        retryTimer = window.setTimeout(open, 1200);
      }
    };
    ws.onerror = () => {
      ws?.close();
    };
  };

  open();

  return {
    send(msg: ClientWsMessage) {
      if (ws && ws.readyState === WebSocket.OPEN) {
        ws.send(JSON.stringify(msg));
      }
    },
    close() {
      closed = true;
      if (retryTimer !== null) window.clearTimeout(retryTimer);
      ws?.close();
    },
  };
}
