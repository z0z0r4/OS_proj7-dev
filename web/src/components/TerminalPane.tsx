// SPDX-License-Identifier: BSD-2-Clause
// MOD.B // LIVE QEMU PTY: real xterm.js serial console connected over WebSocket,
// with zero-latency line-aware highlight coloring and tactile quick-action keycaps.

import { useEffect, useImperativeHandle, useRef, forwardRef } from 'react';
import { FitAddon } from '@xterm/addon-fit';
import { Terminal } from '@xterm/xterm';
import { ARCH_PROFILES } from '../../shared/catalog';
import type { Arch, SessionSnapshot } from '../../shared/protocol';

export interface TerminalPaneHandle {
  write: (chunk: string) => void;
  reset: (banner?: string) => void;
}

interface TerminalPaneProps {
  snapshot: SessionSnapshot | null;
  arch: Arch;
  wsConnected: boolean;
  onUserStdin: (data: string) => void;
  onQuickMountAll: () => void;
  onQuickFsck: () => void;
  onQuickSvcRecover: () => void;
  onCtrlP: () => void;
  onReset: () => void;
}

// Colorize complete notable lines cleanly without holding interactive echo.
function colorizeCompleteLine(line: string): string {
  if (/init:\s+restarted\s+/.test(line)) {
    return `\x1b[1;38;2;251;146;60m${line}\x1b[0m`;
  }
  if (/crash loop detected|failed to restart/.test(line)) {
    return `\x1b[1;38;2;248;113;113m${line}\x1b[0m`;
  }
  if (
    /ALL_OK|ALL IPC TESTS PASSED|clean \(\d+ repaired\)|mount:\s+(ext2|fat32)/.test(
      line
    )
  ) {
    return `\x1b[38;2;74;222;128m${line}\x1b[0m`;
  }
  if (/^vfsbench:\s+(write|read)/.test(line)) {
    return `\x1b[38;2;253;224;71m${line}\x1b[0m`;
  }
  if (
    /^(init: starting sh|xv6 kernel is booting|hart \d starting|initramfs:)/.test(
      line
    )
  ) {
    return `\x1b[38;2;168;166;158m${line}\x1b[0m`;
  }
  return line;
}

const COALESCE_PREFIX_RE =
  /^(?:\$\s*)?(?:init:|vfsbench:|fsck:|mount:|===|svcrecovertest|fscktest|dvmmaptest|pmemtest)/;

export const TerminalPane = forwardRef<TerminalPaneHandle, TerminalPaneProps>(
  function TerminalPane(
    {
      snapshot,
      arch,
      wsConnected,
      onUserStdin,
      onQuickMountAll,
      onQuickFsck,
      onQuickSvcRecover,
      onCtrlP,
      onReset,
    },
    ref
  ) {
    const containerRef = useRef<HTMLDivElement | null>(null);
    const termRef = useRef<Terminal | null>(null);
    const fitRef = useRef<FitAddon | null>(null);
    const pendingLineRef = useRef('');
    const flushTimerRef = useRef<number | null>(null);
    const stdinCallbackRef = useRef(onUserStdin);
    stdinCallbackRef.current = onUserStdin;

    useEffect(() => {
      const el = containerRef.current;
      if (!el) return;

      const term = new Terminal({
        convertEol: true,
        cursorBlink: true,
        cursorStyle: 'block',
        fontFamily:
          "'JetBrains Mono', 'Fira Code', ui-monospace, SFMono-Regular, Menlo, monospace",
        fontSize: 12.5,
        lineHeight: 1.42,
        scrollback: 2500,
        theme: {
          background: '#1A1A18',
          foreground: '#E7E5DF',
          cursor: '#EA580C',
          cursorAccent: '#1A1A18',
          selectionBackground: 'rgba(234, 88, 12, 0.35)',
          black: '#1A1A18',
          red: '#F87171',
          green: '#4ADE80',
          yellow: '#FBBF24',
          blue: '#60A5FA',
          magenta: '#C084FC',
          cyan: '#2DD4BF',
          white: '#E7E5DF',
        },
      });
      const fit = new FitAddon();
      term.loadAddon(fit);
      term.open(el);

      const safeFit = () => {
        try {
          const dims = fit.proposeDimensions();
          if (dims && dims.cols > 12 && dims.rows > 4) {
            // Keep a 1-column safety margin so long wrapped lines never touch the scrollbar
            term.resize(Math.max(12, dims.cols - 1), dims.rows);
          }
        } catch {
          // ignore resize during unmount
        }
      };

      safeFit();
      const rafId = window.requestAnimationFrame(safeFit);
      void document.fonts?.ready.then(safeFit);

      const disp = term.onData((data) => {
        stdinCallbackRef.current(data);
      });

      const ro = new ResizeObserver(safeFit);
      ro.observe(el);

      termRef.current = term;
      fitRef.current = fit;

      return () => {
        if (flushTimerRef.current !== null) {
          window.clearTimeout(flushTimerRef.current);
          flushTimerRef.current = null;
        }
        window.cancelAnimationFrame(rafId);
        ro.disconnect();
        disp.dispose();
        term.dispose();
        termRef.current = null;
        fitRef.current = null;
      };
    }, []);

    useImperativeHandle(ref, () => ({
      write(chunk: string) {
        const term = termRef.current;
        if (!term || !chunk) return;
        if (flushTimerRef.current !== null) {
          window.clearTimeout(flushTimerRef.current);
          flushTimerRef.current = null;
        }

        const combined = pendingLineRef.current + chunk;
        pendingLineRef.current = '';

        const parts = combined.split('\n');
        const tail = parts.pop() ?? '';

        if (parts.length > 0) {
          const colored = parts.map(colorizeCompleteLine).join('\n') + '\n';
          term.write(colored);
        }

        if (tail.length > 0) {
          // Only hold a partial line briefly (18ms) if it starts with a known
          // telemetry prefix so split TCP frames color consistently; interactive
          // keystrokes and `$ ` prompts flush with 0ms latency.
          if (COALESCE_PREFIX_RE.test(tail)) {
            pendingLineRef.current = tail;
            flushTimerRef.current = window.setTimeout(() => {
              flushTimerRef.current = null;
              if (pendingLineRef.current) {
                termRef.current?.write(pendingLineRef.current);
                pendingLineRef.current = '';
              }
            }, 18);
          } else {
            term.write(tail);
          }
        }
      },
      reset(banner?: string) {
        const term = termRef.current;
        if (!term) return;
        if (flushTimerRef.current !== null) {
          window.clearTimeout(flushTimerRef.current);
          flushTimerRef.current = null;
        }
        pendingLineRef.current = '';
        term.reset();
        if (banner) {
          term.writeln(`\x1b[38;2;140;138;130m${banner}\x1b[0m`);
        }
      },
    }));

    const profile = ARCH_PROFILES[arch];
    const bootLabel =
      snapshot?.bootMs !== null && snapshot?.bootMs !== undefined
        ? `${(snapshot.bootMs / 1000).toFixed(2)}s`
        : `${profile.coldBootRefSec.toFixed(2)}s`;
    const busy = Boolean(snapshot?.busy);
    const ready = Boolean(snapshot?.ready);

    return (
      <section className="mod-b" aria-label="QEMU 实时串口终端">
        <div className="term-header">
          <span className="term-title">QEMU 实时串口终端</span>
          <div className="term-meta">
            {busy && snapshot?.busyLabel && (
              <span
                style={{
                  color: '#fdba74',
                  maxWidth: 210,
                  overflow: 'hidden',
                  textOverflow: 'ellipsis',
                  whiteSpace: 'nowrap',
                }}
                title={snapshot.busyLabel}
              >
                {snapshot.busyLabel}
              </span>
            )}
            <span
              className={`term-led ${busy || !wsConnected ? 'busy' : ''}`}
              title={wsConnected ? (busy ? snapshot?.busyLabel ?? '执行中' : '已连接实机') : '重连中'}
            />
            <span>
              {profile.shortLabel} · SMP 3 · {bootLabel}
            </span>
          </div>
        </div>

        <div className="term-body">
          <div className="term-canvas-host" ref={containerRef} />
        </div>

        <div className="term-footer">
          <div className="term-keycaps">
            <button
              type="button"
              className="keycap"
              disabled={!ready || busy}
              onClick={onQuickMountAll}
              title="挂载 /mnt (ext2) 与 /fat (FAT32)"
            >
              mount 三卷
            </button>
            <button
              type="button"
              className="keycap"
              disabled={!ready || busy}
              onClick={onQuickFsck}
              title="运行 fsck ext2 验证一致性保护"
            >
              fsck
            </button>
            <button
              type="button"
              className="keycap"
              disabled={!ready || busy}
              onClick={onQuickSvcRecover}
              title="实机执行 svcrecovertest 全 7 服务崩溃恢复与并发故障回归"
            >
              svcrecovertest
            </button>
            <button
              type="button"
              className="keycap"
              disabled={!ready}
              onClick={onCtrlP}
              title="发送 Ctrl-P 查看内核实时 procdump() 进程表"
            >
              Ctrl-P
            </button>
          </div>
          <button
            type="button"
            className="keycap reset"
            onClick={onReset}
            title="冷重启干净的临时磁盘副本"
          >
            RESET
          </button>
        </div>
      </section>
    );
  }
);
