// SPDX-License-Identifier: BSD-2-Clause
// Selected node diagnostic deck supporting all 10 topology nodes:
// 8 core services (init + 7 daemons), userland Shell (sh), and pure microkernel TCB.

import { useEffect, useState } from 'react';
import { ARCH_PROFILES, SERVICE_CATALOG } from '../../shared/catalog';
import type {
  Arch,
  SelectableNodeId,
  ServiceId,
  SessionSnapshot,
} from '../../shared/protocol';

interface NodeDeckProps {
  arch: Arch;
  selectedNode: SelectableNodeId;
  snapshot: SessionSnapshot | null;
  activeStepIndex: number | null;
  busy: boolean;
  ready: boolean;
  onKill: (target: ServiceId | 'sh') => void;
  onCrashLoop: (svc: ServiceId) => void;
  onReset: () => void;
  onRunKernelGuardCheck: () => void;
  onOpenSource: () => void;
  onOpenTopoSource: () => void;
  onSelectNode: (node: SelectableNodeId) => void;
}

export function NodeDeck({
  arch,
  selectedNode,
  snapshot,
  activeStepIndex,
  busy,
  ready,
  onKill,
  onCrashLoop,
  onReset,
  onRunKernelGuardCheck,
  onOpenSource,
  onOpenTopoSource,
  onSelectNode,
}: NodeDeckProps) {
  const [confirmFuseFor, setConfirmFuseFor] = useState<ServiceId | null>(null);

  useEffect(() => {
    setConfirmFuseFor(null);
  }, [selectedNode]);

  // ====== Special Deck 1: Userland Shell (sh) ======
  if (selectedNode === 'sh') {
    const shPid = snapshot?.shPid ?? null;
    const shVerified = Boolean(snapshot?.shVerified);
    const shPrevPid = snapshot?.shPrevPid ?? null;
    const shRecoveryMs = snapshot?.shRecoveryMs ?? null;
    const steps = ['kill sh', 'init 回收僵尸', '剥离主控端点', '拉起新 sh'];

    return (
      <div className="node-deck">
        <div className="deck-top">
          <div className="deck-selected-group">
            <span className="deck-selected-label">SELECTED: sh（用户态 Shell 与应用）</span>
            {shVerified && shPrevPid && shPid ? (
              <span className="status-pill verified">
                PID {shPrevPid} → {shPid}
                {shRecoveryMs !== null ? ` · ${shRecoveryMs} ms` : ''} init 重建
              </span>
            ) : (
              <span className="status-pill">待注入验证 · PID {shPid ?? '?'}</span>
            )}
            <button type="button" className="btn-outline-sm" onClick={onOpenSource}>
              <span style={{ fontFamily: 'var(--font-mono)', fontWeight: 700 }}>&lt;/&gt;</span>
              查看源码
            </button>
          </div>
          <span className="deck-hint">
            普通用户进程仅持有命名 CAP_VFSD，无任何硬件或服务监管权限
          </span>
        </div>

        <div className="deck-body">
          <div className="diag-card">
            <div className="diag-label">能否恢复</div>
            <div className="diag-value">
              <span className="dot ok" />
              <span>init 自动拉起新交互 Shell</span>
            </div>
          </div>
          <div className="diag-card">
            <div className="diag-label">IPC 与隔离边界</div>
            <div className="diag-value mono">仅持 CAP_VFSD · Tier 0</div>
          </div>
          <div className="diag-card">
            <div className="diag-label">能力剥离门禁</div>
            <div className="diag-value mono">execve 前关闭全部主控端点</div>
          </div>
          <div className="diag-card">
            <div className="diag-label">如何恢复（实时步骤）</div>
            <div className="steps-chain">
              {steps.map((s, idx) => (
                <span key={s} style={{ display: 'inline-flex', alignItems: 'center', gap: 3 }}>
                  <span className={`step-chip ${shVerified ? 'done' : ''}`}>{s}</span>
                  {idx < steps.length - 1 && <span className="step-arrow">→</span>}
                </span>
              ))}
            </div>
          </div>
          <div className="deck-actions">
            <button
              type="button"
              className="btn-kill"
              disabled={!ready || busy || shPid === null}
              onClick={() => onKill('sh')}
            >
              <span>⚡</span>
              <span>强制终止 kill {shPid ?? '?'}</span>
            </button>
            <button
              type="button"
              className="btn-fuse"
              disabled
              title="sh 不是常驻微内核服务，退出后由 init 节流重启，不受 5 秒熔断端点关闭约束"
            >
              非守护服务 (无熔断)
            </button>
          </div>
        </div>
      </div>
    );
  }

  // ====== Special Deck 2: Pure Microkernel TCB (kernel) ======
  if (selectedNode === 'kernel') {
    const profile = ARCH_PROFILES[arch];
    return (
      <div className="node-deck">
        <div className="deck-top">
          <div className="deck-selected-group">
            <span className="deck-selected-label">
              SELECTED: 纯机制微内核 TCB（{profile.fullName}）
            </span>
            <span className="status-pill protected">
              {profile.tcbTextLabel} · FS/驱动 0 残留 (8/8)
            </span>
            <button type="button" className="btn-outline-sm" onClick={onOpenSource}>
              <span style={{ fontFamily: 'var(--font-mono)', fontWeight: 700 }}>&lt;/&gt;</span>
              查看源码
            </button>
          </div>
          <span className="deck-hint">
            内核仅承担调度、虚存、纯 IPC 能力路由、默认拒绝 IRQ 与硬件 DMA 静默
          </span>
        </div>

        <div className="deck-body">
          <div className="diag-card">
            <div className="diag-label">虚存与内存配置</div>
            <div className="diag-value mono">
              {profile.mmu} · {profile.memory}
            </div>
          </div>
          <div className="diag-card">
            <div className="diag-label">外设总线与中断</div>
            <div className="diag-value mono">
              {profile.blkBus} · {profile.irqCtrl}
            </div>
          </div>
          <div className="diag-card">
            <div className="diag-label">硬件 DMA 静默门禁</div>
            <div className="diag-value mono">{profile.dmaQuiesceShort}</div>
          </div>
          <div className="diag-card">
            <div className="diag-label">纯机制特权边界</div>
            <div className="steps-chain">
              <span className="step-chip done">EIPC_TOPO 防死锁</span>
              <span className="step-arrow">·</span>
              <span className="step-chip done">默认拒绝 IRQ</span>
              <span className="step-arrow">·</span>
              <span className="step-chip done">dvmmap/pmem 鉴权</span>
            </div>
          </div>
          <div className="deck-actions">
            <button
              type="button"
              className="btn-kill"
              disabled={!ready || busy}
              onClick={onRunKernelGuardCheck}
              title="在实机运行 dvmmaptest + pmemtest 验证普通用户进程越权访问 MMIO / DMA 被内核拒绝"
            >
              <span>🛡</span>
              <span>MMIO/DMA 越权验真</span>
            </button>
            <button
              type="button"
              className="btn-fuse"
              onClick={onOpenTopoSource}
            >
              查看 EIPC_TOPO 源码
            </button>
          </div>
        </div>
      </div>
    );
  }

  // ====== Core 8 Services Deck ======
  const selectedService: ServiceId = selectedNode;
  const serviceState = snapshot?.services[selectedService];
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
          可点选图中任意节点（含 sh、8 个核心服务与底部内核 TCB）对比隔离边界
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
                onSelectNode('ext2d');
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
