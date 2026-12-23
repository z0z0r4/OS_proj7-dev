// SPDX-License-Identifier: BSD-2-Clause
// Main HN-xv6 Dual-Arch Microkernel Web Console Application.

import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import {
  ARCH_PROFILES,
  KERNEL_SOURCES,
  SERVICE_CATALOG,
  SH_SOURCES,
  TOPO_SOURCE_LINK,
  type SourceLink,
} from '../shared/catalog';
import type {
  Arch,
  BenchResult,
  InvariantResult,
  InvariantTestId,
  PulseEvent,
  SelectableNodeId,
  ServerWsMessage,
  ServiceId,
  SessionSnapshot,
  VolumeId,
} from '../shared/protocol';
import {
  AudioNarrationBar,
  type ConsoleMode,
} from './components/AudioNarrationBar';
import { BenchmarkView } from './components/BenchmarkView';
import { NodeDeck } from './components/NodeDeck';
import { SourceDrawer } from './components/SourceDrawer';
import {
  TerminalPane,
  type TerminalPaneHandle,
} from './components/TerminalPane';
import { TopologyGraph } from './components/TopologyGraph';
import { VolumeExplorer } from './components/VolumeExplorer';
import { connectConsoleWs, consoleApi } from './lib/api';

export type ActiveTab = 'topology' | 'volumes' | 'benchmark';

interface ToastState {
  level: 'info' | 'success' | 'warn' | 'error';
  text: string;
}

export function App() {
  const [activeTab, setActiveTab] = useState<ActiveTab>('topology');
  const [snapshot, setSnapshot] = useState<SessionSnapshot | null>(null);
  const [wsConnected, setWsConnected] = useState(false);
  const [selectedNode, setSelectedNode] =
    useState<SelectableNodeId>('virtio_diskd');
  const [pulses, setPulses] = useState<PulseEvent[]>([]);
  const [recoverySteps, setRecoverySteps] = useState<
    Partial<Record<ServiceId, number>>
  >({});
  const [sourceDrawerOpen, setSourceDrawerOpen] = useState(false);
  const [sourceDrawerMode, setSourceDrawerMode] = useState<'node' | 'topo'>(
    'node'
  );
  const [toast, setToast] = useState<ToastState | null>(null);
  const [liveBench, setLiveBench] = useState<
    Partial<Record<`${Arch}:${VolumeId}`, BenchResult>>
  >({});
  const [invariantResults, setInvariantResults] = useState<
    Partial<Record<`${Arch}:${InvariantTestId}`, InvariantResult>>
  >({});
  const [runningInvariant, setRunningInvariant] =
    useState<InvariantTestId | null>(null);
  const [consoleMode, setConsoleMode] = useState<ConsoleMode>('explore');
  const [interruptSeq, setInterruptSeq] = useState(0);

  const interruptTheater = useCallback(() => {
    setInterruptSeq((n) => n + 1);
  }, []);

  const termRef = useRef<TerminalPaneHandle | null>(null);
  const wsRef = useRef<ReturnType<typeof connectConsoleWs> | null>(null);
  const toastTimerRef = useRef<number | null>(null);
  const runningInvariantRef = useRef<InvariantTestId | null>(null);
  runningInvariantRef.current = runningInvariant;

  const showToast = useCallback(
    (level: ToastState['level'], text: string) => {
      setToast({ level, text });
      if (toastTimerRef.current !== null) {
        window.clearTimeout(toastTimerRef.current);
      }
      toastTimerRef.current = window.setTimeout(() => setToast(null), 4200);
    },
    []
  );

  const pushPulse = useCallback((pulse: PulseEvent) => {
    setPulses((prev) => [...prev.slice(-8), pulse]);
    window.setTimeout(() => {
      setPulses((prev) => prev.filter((p) => p.id !== pulse.id));
    }, 560);
  }, []);

  useEffect(() => {
    const conn = connectConsoleWs(
      (msg: ServerWsMessage) => {
        switch (msg.type) {
          case 'snapshot':
            setSnapshot(msg.snapshot);
            break;
          case 'terminal':
            termRef.current?.write(msg.data);
            break;
          case 'terminal_reset':
            setRecoverySteps({});
            termRef.current?.reset(
              `# [HN-xv6] 启动干净隔离副本 (${
                msg.arch === 'riscv' ? 'RV64' : 'LA64'
              } · ${msg.reason})...`
            );
            break;
          case 'pulse':
            pushPulse(msg.pulse);
            break;
          case 'recovery_step':
            setRecoverySteps((prev) => ({
              ...prev,
              [msg.service]: msg.stepIndex,
            }));
            break;
          case 'service_event':
            // Avoid spamming 15+ toasts while svcrecovertest / fscktest is executing
            if (runningInvariantRef.current !== null) break;
            if (msg.event === 'restarted') {
              showToast(
                'success',
                `${msg.service} 自愈完成：PID ${msg.oldPid ?? '?'} → ${
                  msg.newPid ?? '?'
                }${msg.recoveryMs ? ` (${msg.recoveryMs} ms)` : ''}`
              );
            } else if (msg.event === 'fused') {
              showToast(
                'error',
                `${msg.service} 触发崩溃循环熔断，监管端点已关闭`
              );
            } else if (msg.event === 'protected') {
              showToast('info', '内核 kkill() 显式拒绝终止 PID 1 (/boot/init)');
            }
            break;
          case 'toast':
            showToast(msg.level, msg.text);
            break;
        }
      },
      (connected) => setWsConnected(connected)
    );
    wsRef.current = conn;
    return () => {
      conn.close();
      wsRef.current = null;
    };
  }, [pushPulse, showToast]);

  // Close SourceDrawer with Escape
  useEffect(() => {
    if (!sourceDrawerOpen) return;
    const onKey = (e: KeyboardEvent) => {
      if (e.key === 'Escape') setSourceDrawerOpen(false);
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [sourceDrawerOpen]);

  const arch: Arch = snapshot?.arch ?? 'loongarch';
  const profile = ARCH_PROFILES[arch];

  const handleSwitchArch = async (nextArch: Arch) => {
    interruptTheater();
    if (nextArch === arch && snapshot?.ready) return;
    try {
      showToast(
        'info',
        `正在切换至 ${nextArch === 'riscv' ? 'RISC-V 64' : 'LoongArch64'} 实机 QEMU...`
      );
      await consoleApi.switchArch(nextArch);
    } catch (err) {
      showToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleReset = async () => {
    interruptTheater();
    try {
      showToast('info', '正在冷重启干净的临时磁盘副本...');
      await consoleApi.resetSession();
    } catch (err) {
      showToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleResetSilentForTheater = async () => {
    await consoleApi.resetSession();
  };

  const handleKillTarget = async (target: ServiceId | 'sh') => {
    interruptTheater();
    try {
      const { result } = await consoleApi.killService(target);
      if (result.outcome === 'error') {
        showToast('error', result.message);
      }
    } catch (err) {
      showToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleCrashLoop = async (svc: ServiceId) => {
    interruptTheater();
    try {
      showToast('warn', `正在对 ${svc} 执行 5 秒窗连杀熔断测试...`);
      const { result } = await consoleApi.crashLoopService(svc);
      showToast(result.fused ? 'info' : 'warn', result.message);
    } catch (err) {
      showToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleQuickMountAll = async () => {
    try {
      await consoleApi.mountAll();
      showToast('success', '三卷已就绪：/ (xv6fs) · /mnt (ext2) · /fat (FAT32)');
    } catch (err) {
      showToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleQuickFsck = async () => {
    try {
      const { result } = await consoleApi.runFsck('ext2');
      if (result.ok) {
        showToast('success', `离线自检通过：${result.raw}`);
      } else if (result.mountedRejected) {
        showToast(
          'info',
          'ext2 处于已挂载态，受 vfsd 与后端双重保护拒绝离线 fsck（可在 02 视图执行 umount→fsck→mount）'
        );
      } else {
        showToast('warn', result.raw);
      }
    } catch (err) {
      showToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleRunBench = async (target: VolumeId | 'all') => {
    try {
      showToast('info', `正在实机运行 vfsbench (${target})...`);
      const { results } = await consoleApi.runBench(target);
      setLiveBench((prev) => {
        const next = { ...prev };
        for (const r of results) {
          next[`${r.arch}:${r.volume}`] = r;
        }
        return next;
      });
      const last = results[results.length - 1];
      if (last) {
        showToast(
          'success',
          `vfsbench (${last.volume}) 完成：${(last.wallMs / 1000).toFixed(2)}s（write ${last.writeTicks}t / read ${last.readTicks}t）`
        );
      }
    } catch (err) {
      showToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleRunInvariant = async (test: InvariantTestId) => {
    setRunningInvariant(test);
    const runArch = arch;
    try {
      showToast('info', `正在实机执行 ${test}...`);
      const { result } = await consoleApi.runInvariant(test);
      setInvariantResults((prev) => ({ ...prev, [`${runArch}:${test}`]: result }));
      showToast(result.passed ? 'success' : 'error', result.summary);
    } catch (err) {
      showToast('error', err instanceof Error ? err.message : String(err));
    } finally {
      setRunningInvariant(null);
    }
  };

  const handleQuickSvcRecover = async () => {
    await handleRunInvariant('svcrecovertest');
  };

  const drawerLinks: SourceLink[] = useMemo(() => {
    if (sourceDrawerMode === 'topo') {
      return [TOPO_SOURCE_LINK, ...SERVICE_CATALOG.init.sources(arch)];
    }
    if (selectedNode === 'sh') return SH_SOURCES;
    if (selectedNode === 'kernel') return KERNEL_SOURCES(arch);
    return SERVICE_CATALOG[selectedNode].sources(arch);
  }, [sourceDrawerMode, selectedNode, arch]);

  const drawerTitle =
    sourceDrawerMode === 'topo'
      ? 'EIPC_TOPO 单向拓扑截断源码'
      : selectedNode === 'sh'
        ? 'sh（用户态 Shell）核心源码'
        : selectedNode === 'kernel'
          ? `纯机制微内核 TCB（${profile.shortLabel}）核心源码`
          : `${SERVICE_CATALOG[selectedNode].displayName} 核心源码`;

  const hasFusedService = useMemo(() => {
    if (!snapshot) return false;
    return Object.values(snapshot.services).some((s) => s.status === 'fused');
  }, [snapshot]);

  return (
    <div className="console-shell">
      {toast && (
        <div className={`toast-float ${toast.level}`} role="status">
          {toast.text}
        </div>
      )}

      {/* ====== Top Braun Instrument Bar (50px) ====== */}
      <header className="top-bar">
        <div className="brand-group">
          <span className="brand-led" />
          <span className="brand-title">HN-xv6</span>
          <span className="brand-sub">双架构纯机制微内核实机控制台</span>
        </div>

        <nav className="view-tabs" aria-label="控制台主视图切换">
          <button
            type="button"
            className={`view-tab ${activeTab === 'topology' ? 'active' : ''}`}
            onClick={() => {
              interruptTheater();
              setActiveTab('topology');
            }}
          >
            01 分层拓扑与 IPC 自愈
          </button>
          <button
            type="button"
            className={`view-tab ${activeTab === 'volumes' ? 'active' : ''}`}
            onClick={() => {
              interruptTheater();
              setActiveTab('volumes');
            }}
          >
            02 三卷文件系统
          </button>
          <button
            type="button"
            className={`view-tab ${activeTab === 'benchmark' ? 'active' : ''}`}
            onClick={() => {
              interruptTheater();
              setActiveTab('benchmark');
            }}
          >
            03 双架构性能基准
          </button>
        </nav>

        <div className="top-right">
          <div className="arch-switch" role="group" aria-label="目标架构切换">
            <button
              type="button"
              className={`arch-btn ${arch === 'riscv' ? 'active' : ''}`}
              disabled={Boolean(snapshot?.busy)}
              onClick={() => void handleSwitchArch('riscv')}
            >
              RV64
            </button>
            <button
              type="button"
              className={`arch-btn ${arch === 'loongarch' ? 'active' : ''}`}
              disabled={Boolean(snapshot?.busy)}
              onClick={() => void handleSwitchArch('loongarch')}
            >
              LA64
            </button>
          </div>
          <div className="tcb-badge" title={`${profile.fullName} · ${profile.mmu} · ${profile.blkBus} · ${profile.irqCtrl}`}>
            TCB <strong>{profile.tcbTextShort}</strong> · FS/驱动 <strong>0</strong> 残留 (8/8)
          </div>
        </div>
      </header>

      {/* ====== Core Dual-Module Workspace ====== */}
      <main className="workspace">
        <section className="mod-a" aria-label="主视图工作区">
          {activeTab === 'topology' && (
            <>
              <div className="mod-header">
                <div className="mod-title-group">
                  <span className="mod-title">分层隔离架构与 IPC 通信图谱</span>
                </div>
                <div className="legend-row">
                  <span className="legend-item">
                    <span className="legend-swatch" />
                    同步 IPC (严禁逆向)
                  </span>
                  <span className="legend-item">
                    <span className="legend-swatch notify" />
                    CAP_N 异步通知
                  </span>
                  <span className="legend-item">
                    <span className="legend-swatch selected" />
                    当前选中链路
                  </span>
                  <span className="legend-item">
                    <span className="legend-swatch init" />
                    init 监管重启
                  </span>
                </div>
              </div>

              <TopologyGraph
                snapshot={snapshot}
                arch={arch}
                selectedNode={selectedNode}
                activePulses={pulses}
                onSelectNode={(node) => {
                  interruptTheater();
                  setSelectedNode(node);
                  setSourceDrawerMode('node');
                }}
                onOpenTopoSource={() => {
                  interruptTheater();
                  setSourceDrawerMode('topo');
                  setSourceDrawerOpen(true);
                }}
              />

              <NodeDeck
                arch={arch}
                selectedNode={selectedNode}
                snapshot={snapshot}
                activeStepIndex={
                  selectedNode !== 'sh' && selectedNode !== 'kernel'
                    ? (recoverySteps[selectedNode] ?? null)
                    : null
                }
                busy={Boolean(snapshot?.busy)}
                ready={Boolean(snapshot?.ready)}
                onKill={(target) => void handleKillTarget(target)}
                onCrashLoop={(svc) => void handleCrashLoop(svc)}
                onReset={() => void handleReset()}
                onRunKernelGuardCheck={() => {
                  interruptTheater();
                  void handleRunInvariant('dvmmap_pmem');
                }}
                onOpenSource={() => {
                  setSourceDrawerMode('node');
                  setSourceDrawerOpen(true);
                }}
                onOpenTopoSource={() => {
                  setSourceDrawerMode('topo');
                  setSourceDrawerOpen(true);
                }}
                onSelectNode={(node) => setSelectedNode(node)}
              />

              <SourceDrawer
                open={sourceDrawerOpen}
                title={drawerTitle}
                links={drawerLinks}
                onClose={() => setSourceDrawerOpen(false)}
              />
            </>
          )}

          {activeTab === 'volumes' && (
            <VolumeExplorer
              snapshot={snapshot}
              onKillService={handleKillTarget}
              onReset={handleReset}
              onToast={showToast}
              onUserInteraction={interruptTheater}
            />
          )}

          {activeTab === 'benchmark' && (
            <BenchmarkView
              arch={arch}
              snapshot={snapshot}
              liveBench={liveBench}
              invariantResults={invariantResults}
              runningInvariant={runningInvariant}
              onRunBench={(target) => {
                interruptTheater();
                return handleRunBench(target);
              }}
              onRunInvariant={(test) => {
                interruptTheater();
                return handleRunInvariant(test);
              }}
            />
          )}
        </section>

        <TerminalPane
          ref={termRef}
          snapshot={snapshot}
          arch={arch}
          wsConnected={wsConnected}
          onUserStdin={(data) => {
            interruptTheater();
            wsRef.current?.send({ type: 'stdin', data });
          }}
          onQuickMountAll={() => {
            interruptTheater();
            void handleQuickMountAll();
          }}
          onQuickFsck={() => {
            interruptTheater();
            void handleQuickFsck();
          }}
          onQuickSvcRecover={() => {
            interruptTheater();
            void handleQuickSvcRecover();
          }}
          onCtrlP={() => {
            interruptTheater();
            wsRef.current?.send({ type: 'ctrl_p' });
          }}
          onReset={() => void handleReset()}
        />
      </main>

      <AudioNarrationBar
        ready={Boolean(snapshot?.ready)}
        hasFusedService={hasFusedService}
        mode={consoleMode}
        interruptSignal={interruptSeq}
        onModeChange={setConsoleMode}
        onResetBeforeTheater={handleResetSilentForTheater}
        host={{
          setActiveTab,
          setSelectedService: (svc) => setSelectedNode(svc),
          onBenchResult: (r) =>
            setLiveBench((prev) => ({ ...prev, [`${r.arch}:${r.volume}`]: r })),
          onToast: showToast,
        }}
      />
    </div>
  );
}
