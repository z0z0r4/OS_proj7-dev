// SPDX-License-Identifier: BSD-2-Clause
// View 03: Dual-Architecture Performance Benchmarks (vs monolithic c4efc2f)
// and 4-chip Live Microkernel Core Invariant Verification.

import { useState } from 'react';
import {
  ARCH_PROFILES,
  BENCHMARK_BASELINES,
  INVARIANT_TESTS,
} from '../../shared/catalog';
import type {
  Arch,
  BenchResult,
  InvariantResult,
  InvariantTestId,
  SessionSnapshot,
  VolumeId,
} from '../../shared/protocol';

interface BenchmarkViewProps {
  arch: Arch;
  snapshot: SessionSnapshot | null;
  liveBench: Partial<Record<`${Arch}:${VolumeId}`, BenchResult>>;
  invariantResults: Partial<Record<`${Arch}:${InvariantTestId}`, InvariantResult>>;
  runningInvariant: InvariantTestId | null;
  onRunBench: (target: VolumeId | 'all') => Promise<void>;
  onRunInvariant: (test: InvariantTestId) => Promise<void>;
}

export function BenchmarkView({
  arch,
  snapshot,
  liveBench,
  invariantResults,
  runningInvariant,
  onRunBench,
  onRunInvariant,
}: BenchmarkViewProps) {
  const [selectedBenchVol, setSelectedBenchVol] = useState<VolumeId | 'all'>('ext2');
  const [expandedRaw, setExpandedRaw] = useState<InvariantTestId | null>(null);

  const busy = Boolean(snapshot?.busy);
  const ready = Boolean(snapshot?.ready);
  const profile = ARCH_PROFILES[arch];

  return (
    <>
      <div className="mod-header">
        <div className="mod-title-group">
          <span className="mod-title">双架构性能基准与不变量验真</span>
          <span style={{ fontSize: 11, color: 'var(--ink-muted)' }}>
            对照宏内核基线 c4efc2f
          </span>
        </div>
        <span
          style={{
            fontFamily: 'var(--font-mono)',
            fontSize: 11,
            color: 'var(--ink-secondary)',
          }}
        >
          当前实机：{profile.shortLabel} · {profile.blkBus} · {profile.irqCtrl}
        </span>
      </div>

      <div className="panel-scroll">
        {/* Top Static TCB Summary */}
        <div className="tcb-summary-grid">
          <div className="metric-tile">
            <span className="metric-label">纯内核源码 (C / ASM)</span>
            <span className="metric-main">10,884 → 8,311 LOC</span>
            <span className="metric-delta">-23.6% · 37 文件</span>
          </div>
          <div className="metric-tile">
            <span className="metric-label">RV64 内核 .text</span>
            <span className="metric-main">52.0 → 44.0 KiB</span>
            <span className="metric-delta">-15.4% (Sv39)</span>
          </div>
          <div className="metric-tile">
            <span className="metric-label">LA64 内核 .text</span>
            <span className="metric-main">80.0 → 68.0 KiB</span>
            <span className="metric-delta">-15.0% (4级页表)</span>
          </div>
          <div className="metric-tile">
            <span className="metric-label">内核 ELF 符号门禁</span>
            <span className="metric-main">0 违规 (8/8 清零)</span>
            <span className="metric-delta">FS / 常规驱动彻底迁出</span>
          </div>
        </div>

        {/* Middle Dual-Architecture Benchmark Chart + Live vfsbench */}
        <div className="bench-card">
          <div
            style={{
              display: 'flex',
              alignItems: 'center',
              justifyContent: 'space-between',
              gap: 8,
              flexWrap: 'wrap',
            }}
          >
            <div>
              <div style={{ fontWeight: 700, fontSize: 12.5 }}>
                端到端实测对比（越短越快 · 灰条=宏内核基线 c4efc2f · 绿/黑条=纯微内核 · 橙标=本次实机）
              </div>
              <div style={{ fontSize: 11, color: 'var(--ink-muted)' }}>
                基线数据源自 docs/benchmark.md（SMP 3）；可在右侧实机终端即时运行 vfsbench 叠加本次成绩
              </div>
            </div>
            <div style={{ display: 'flex', alignItems: 'center', gap: 6 }}>
              <select
                className="text-input"
                value={selectedBenchVol}
                onChange={(e) =>
                  setSelectedBenchVol(e.target.value as VolumeId | 'all')
                }
                disabled={busy}
              >
                <option value="ext2">ext2 /mnt (3×256K)</option>
                <option value="xv6">xv6fs / (3×128K)</option>
                <option value="fat32">FAT32 /fat (3×256K)</option>
                <option value="all">三卷连续测速</option>
              </select>
              <button
                type="button"
                className="btn-kill"
                style={{ padding: '5px 11px', fontSize: 11.5 }}
                disabled={!ready || busy}
                onClick={() => void onRunBench(selectedBenchVol)}
              >
                ▶ 当前实机运行 vfsbench
              </button>
            </div>
          </div>

          <div>
            <div
              className="bench-row"
              style={{
                fontFamily: 'var(--font-mono)',
                fontSize: 10.5,
                color: 'var(--ink-muted)',
                paddingTop: 0,
              }}
            >
              <span>测试负载</span>
              <span>
                RISC-V 64 {arch === 'riscv' ? '● 当前实机' : ''}
              </span>
              <span>
                LoongArch64 {arch === 'loongarch' ? '● 当前实机' : ''}
              </span>
            </div>

            {BENCHMARK_BASELINES.map((row) => {
              const rvLive = row.volume ? liveBench[`riscv:${row.volume}`] : undefined;
              const laLive = row.volume ? liveBench[`loongarch:${row.volume}`] : undefined;
              const liveBootSec =
                row.id === 'boot' && snapshot?.bootMs
                  ? (snapshot.bootMs / 1000).toFixed(2)
                  : null;

              const renderSide = (
                sideArch: Arch,
                monoSec: number,
                microSec: number,
                speedup: string,
                ticks: string | undefined,
                live?: { wallMs: number; writeTicks?: number; readTicks?: number }
              ) => {
                const maxRef = Math.max(
                  monoSec,
                  live ? live.wallMs / 1000 : 0
                );
                const microPct = Math.max(4, Math.round((microSec / maxRef) * 100));
                const monoPct = Math.round((monoSec / maxRef) * 100);
                const livePct = live
                  ? Math.min(98, Math.max(2, Math.round((live.wallMs / 1000 / maxRef) * 100)))
                  : null;
                const isActive = arch === sideArch;
                return (
                  <div className="bar-pair">
                    <div
                      style={{
                        display: 'flex',
                        justifyContent: 'space-between',
                        fontFamily: 'var(--font-mono)',
                        fontSize: 10.5,
                      }}
                    >
                      <span>
                        <strong style={{ color: isActive ? 'var(--emerald)' : 'var(--ink)' }}>
                          {microSec.toFixed(2)}s
                        </strong>{' '}
                        <span style={{ color: 'var(--ink-muted)' }}>
                          vs {monoSec.toFixed(2)}s
                          {ticks ? ` (${ticks})` : ''}
                        </span>
                      </span>
                      <span style={{ color: 'var(--emerald)', fontWeight: 700 }}>
                        {speedup}
                      </span>
                    </div>
                    <div className="bar-track" title={`宏内核基线 ${monoSec}s`}>
                      <div
                        className="bar-fill-mono"
                        style={{ width: `${monoPct}%` }}
                      />
                    </div>
                    <div className="bar-track" title={`微内核 ${microSec}s`}>
                      <div
                        className={`bar-fill-micro ${isActive ? 'active-arch' : ''}`}
                        style={{ width: `${microPct}%` }}
                      />
                      {livePct !== null && (
                        <div
                          className="bar-live-marker"
                          style={{ left: `${livePct}%` }}
                          title={`本次实机：${(live!.wallMs / 1000).toFixed(2)}s`}
                        />
                      )}
                    </div>
                    {row.id === 'boot' && isActive && liveBootSec && (
                      <div
                        style={{
                          fontFamily: 'var(--font-mono)',
                          fontSize: 10,
                          color: 'var(--ink-secondary)',
                        }}
                      >
                        本次实机冷启动：{liveBootSec}s
                      </div>
                    )}
                    {live && 'writeTicks' in live && live.writeTicks !== undefined && (
                      <div
                        style={{
                          fontFamily: 'var(--font-mono)',
                          fontSize: 10,
                          color: 'var(--braun-orange)',
                          fontWeight: 700,
                        }}
                      >
                        ● 实机本次：{(live.wallMs / 1000).toFixed(2)}s ({live.writeTicks}t / {live.readTicks}t)
                      </div>
                    )}
                  </div>
                );
              };

              return (
                <div key={row.id} className="bench-row">
                  <div>
                    <div style={{ fontWeight: 600, fontSize: 12 }}>{row.label}</div>
                    <div style={{ fontSize: 10.5, color: 'var(--ink-muted)' }}>
                      {row.spec}
                    </div>
                  </div>
                  {renderSide(
                    'riscv',
                    row.rv64MonoSec,
                    row.rv64MicroSec,
                    row.rv64Speedup,
                    row.rv64Ticks,
                    rvLive
                  )}
                  {renderSide(
                    'loongarch',
                    row.la64MonoSec,
                    row.la64MicroSec,
                    row.la64Speedup,
                    row.la64Ticks,
                    laLive
                  )}
                </div>
              );
            })}
          </div>
        </div>

        {/* Bottom 4 Microkernel Core Invariants */}
        <div>
          <div
            style={{
              fontSize: 12,
              fontWeight: 700,
              marginBottom: 7,
              color: 'var(--ink)',
            }}
          >
            微内核核心不变量一键实机验真（4 项真实内核/用户态自测套件）
          </div>
          <div className="invariant-grid">
            {INVARIANT_TESTS.map((spec) => {
              const res = invariantResults[`${arch}:${spec.id}`];
              const isRunning = runningInvariant === spec.id;
              return (
                <div
                  key={spec.id}
                  className={`invariant-chip ${
                    res ? (res.passed ? 'passed' : 'failed') : ''
                  }`}
                >
                  <div
                    style={{
                      display: 'flex',
                      alignItems: 'center',
                      justifyContent: 'space-between',
                      gap: 6,
                    }}
                  >
                    <span
                      style={{
                        fontFamily: 'var(--font-mono)',
                        fontWeight: 700,
                        fontSize: 12,
                      }}
                    >
                      {spec.title}
                    </span>
                    <div style={{ display: 'flex', alignItems: 'center', gap: 5 }}>
                      {res && (
                        <span
                          className={`status-pill ${
                            res.passed ? 'protected' : 'fused'
                          }`}
                        >
                          {res.passed ? 'PASS' : 'FAIL'} · {(res.wallMs / 1000).toFixed(1)}s
                        </span>
                      )}
                      <button
                        type="button"
                        className="chip-btn primary"
                        disabled={!ready || busy}
                        onClick={() => void onRunInvariant(spec.id)}
                      >
                        {isRunning ? '执行中...' : `实机运行 (${spec.refDuration})`}
                      </button>
                    </div>
                  </div>
                  <div style={{ fontSize: 11, color: 'var(--ink-secondary)' }}>
                    {spec.description}
                  </div>
                  {res && (
                    <div
                      style={{
                        fontFamily: 'var(--font-mono)',
                        fontSize: 10.5,
                        color: res.passed ? 'var(--emerald)' : 'var(--danger)',
                        display: 'flex',
                        justifyContent: 'space-between',
                        alignItems: 'center',
                      }}
                    >
                      <span>{res.summary}</span>
                      <button
                        type="button"
                        className="chip-btn"
                        style={{ padding: '1px 6px', fontSize: 10 }}
                        onClick={() =>
                          setExpandedRaw(expandedRaw === spec.id ? null : spec.id)
                        }
                      >
                        {expandedRaw === spec.id ? '收起日志' : '查看输出'}
                      </button>
                    </div>
                  )}
                  {res && expandedRaw === spec.id && (
                    <pre
                      style={{
                        margin: 0,
                        padding: 8,
                        background: '#1a1a18',
                        color: '#e7e5df',
                        borderRadius: 6,
                        fontFamily: 'var(--font-mono)',
                        fontSize: 10.5,
                        maxHeight: 140,
                        overflow: 'auto',
                        whiteSpace: 'pre-wrap',
                      }}
                    >
                      {res.raw}
                    </pre>
                  )}
                </div>
              );
            })}
          </div>
        </div>
      </div>
    </>
  );
}
