// SPDX-License-Identifier: BSD-2-Clause
// Selected service diagnostic deck with honest runtime status capsule,
// real-time recovery step chain, live kill, and crash-loop circuit breaker test.

import { useState } from 'react';
import { SERVICE_CATALOG } from '../../shared/catalog';
import type {
  Arch,
  ServiceId,
  ServiceState,
} from '../../shared/protocol';

interface NodeDeckProps {
  arch: Arch;
  selectedService: ServiceId;
  serviceState: ServiceState | undefined;
  activeStepIndex: number | null;
  busy: boolean;
  ready: boolean;
  onKill: (svc: ServiceId) => void;
  onCrashLoop: (svc: ServiceId) => void;
  onReset: () => void;
  onOpenSource: () => void;
  onSelectService: (svc: ServiceId) => void;
}

export function NodeDeck({
  arch,
  selectedService,
  serviceState,
  activeStepIndex,
  busy,
  ready,
  onKill,
  onCrashLoop,
  onReset,
  onOpenSource,
  onSelectService,
}: NodeDeckProps) {
  const [confirmFuseFor, setConfirmFuseFor] = useState<ServiceId | null>(null);
  const meta = SERVICE_CATALOG[selectedService];
  const isFused = serviceState?.status === 'fused';
  const pid = serviceState?.pid ?? null;

  const statusPill = () => {
    if (!serviceState || serviceState.status === 'booting') {
      return <span className="status-pill">正在启动采集 PID...</span>;
    }
    if (serviceState.status === 'fused') {
      return <span className="status-pill fused">已熔断 · 端点已关闭</span>;
    }
    if (selectedService === 'init') {
      if (serviceState.verified) {
        return <span className="status-pill protected">PID 1 防杀验证通过 · 拒绝终止</span>;
      }
      return <span className="status-pill">待注入验证 · PID 1</span>;
    }
    if (serviceState.verified && serviceState.prevPid !== null && pid !== null) {
      const ms = serviceState.lastRecoveryMs;
      return (
        <span className="status-pill verified">
          PID {serviceState.prevPid} → {pid}
          {ms !== null ? ` · ${ms} ms` : ''} 透明自愈
        </span>
      );
    }
    return <span className="status-pill">待注入验证 · PID {pid ?? '?'}</span>;
  };

  const handleFuseClick = () => {
    if (selectedService === 'init') return;
    if (!meta.crashLoopSafe) {
      setConfirmFuseFor(selectedService);
      return;
    }
    setConfirmFuseFor(null);
    onCrashLoop(selectedService);
  };

  return (
    <div className="node-deck">
      <div className="deck-top">
        <div className="deck-selected-group">
          <span className="deck-selected-label">SELECTED: {meta.displayName}</span>
          {statusPill()}
          <button type="button" className="btn-outline-sm" onClick={onOpenSource}>
            <span style={{ fontFamily: 'var(--font-mono)', fontWeight: 700 }}>&lt;/&gt;</span>
            查看源码
          </button>
        </div>
        <span className="deck-hint">
          可点选其他节点对比边界（PID 1 防杀 / vfsd 重建 / ext2d 熔断）
        </span>
      </div>

      {confirmFuseFor === selectedService && meta.crashLoopWarning && (
        <div className="fuse-warning-banner">
          <span>
            <strong>熔断安全提示：</strong>
            {meta.crashLoopWarning}
          </span>
          <div className="fuse-warning-actions">
            <button
              type="button"
              className="chip-btn primary"
              onClick={() => {
                setConfirmFuseFor(null);
                onSelectService('ext2d');
              }}
            >
              切到 ext2d 体验
            </button>
            <button
              type="button"
              className="chip-btn danger"
              disabled={!ready || busy || isFused}
              onClick={() => {
                setConfirmFuseFor(null);
                onCrashLoop(selectedService);
              }}
            >
              仍要熔断 {meta.displayName}
            </button>
            <button
              type="button"
              className="chip-btn"
              onClick={() => setConfirmFuseFor(null)}
            >
              取消
            </button>
          </div>
        </div>
      )}

      <div className="deck-body">
        <div className="diag-card">
          <div className="diag-label">能否恢复</div>
          <div className="diag-value" title={meta.canRecoverLabel}>
            <span className={`dot ${isFused ? 'fused' : meta.canRecoverTone}`} />
            <span>{isFused ? '已触发熔断 (需 RESET)' : meta.canRecoverLabel}</span>
          </div>
        </div>

        <div className="diag-card">
          <div className="diag-label">IPC 与隔离边界</div>
          <div className="diag-value mono" title={meta.ipcBoundary}>
            {meta.ipcBoundary}
          </div>
        </div>

        <div className="diag-card">
          <div className="diag-label">{meta.gateTitle}</div>
          <div className="diag-value mono" title={meta.gateText(arch)}>
            {meta.gateText(arch)}
          </div>
        </div>

        <div className="diag-card">
          <div className="diag-label">
            {isFused ? '熔断状态说明' : '如何恢复（实时步骤）'}
          </div>
          {isFused ? (
            <div className="steps-chain" style={{ color: 'var(--danger)' }}>
              <span className="step-chip fused-chip">5s 内连崩 &gt;5 次</span>
              <span className="step-arrow">→</span>
              <span className="step-chip fused-chip">init 关闭端点隔离</span>
              <span className="step-arrow">→</span>
              <span className="step-chip done">其余服务正常</span>
            </div>
          ) : (
            <div className="steps-chain">
              {meta.recoverySteps.map((step, idx) => {
                const cls =
                  activeStepIndex === null
                    ? serviceState?.verified
                      ? 'done'
                      : ''
                    : idx < activeStepIndex
                      ? 'done'
                      : idx === activeStepIndex
                        ? 'active'
                        : '';
                return (
                  <span key={step} style={{ display: 'inline-flex', alignItems: 'center', gap: 3 }}>
                    <span className={`step-chip ${cls}`}>{step}</span>
                    {idx < meta.recoverySteps.length - 1 && (
                      <span className="step-arrow">→</span>
                    )}
                  </span>
                );
              })}
            </div>
          )}
        </div>

        <div className="deck-actions">
          {isFused ? (
            <button
              type="button"
              className="btn-reset-fuse"
              disabled={busy}
              onClick={() => {
                setConfirmFuseFor(null);
                onReset();
              }}
              title="端点已被 init 永久关闭，点击冷重启干净副本恢复该服务"
            >
              <span>↺</span>
              <span>已熔断 · 点击 RESET</span>
            </button>
          ) : (
            <button
              type="button"
              className="btn-kill"
              disabled={!ready || busy || pid === null}
              onClick={() => {
                setConfirmFuseFor(null);
                onKill(selectedService);
              }}
            >
              <span>⚡</span>
              <span>
                {selectedService === 'init'
                  ? '尝试终止 kill 1'
                  : `强制终止 kill ${pid ?? '?'}`}
              </span>
            </button>
          )}
          <button
            type="button"
            className="btn-fuse"
            disabled={
              !ready || busy || isFused || selectedService === 'init' || pid === null
            }
            onClick={handleFuseClick}
            title={
              isFused
                ? '已触发 5 秒窗崩溃循环熔断'
                : selectedService === 'init'
                  ? 'PID 1 受内核 kkill() 保护无法连杀'
                  : '5秒内连续崩溃超过5次触发 init 崩溃循环熔断'
            }
          >
            {isFused ? '已触发崩溃循环熔断' : '连杀测试崩溃熔断'}
          </button>
        </div>
      </div>
    </div>
  );
}
