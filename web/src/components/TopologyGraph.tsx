// SPDX-License-Identifier: BSD-2-Clause
// Interactive 4-tier DAG topology graph with EIPC_TOPO rail, privilege boundary,
// protocol/Badge pills, and zero-fake event-driven causal IPC pulses.

import { useMemo, useState } from 'react';
import { ARCH_PROFILES } from '../../shared/catalog';
import type {
  Arch,
  PulseEvent,
  SelectableNodeId,
  ServiceId,
  SessionSnapshot,
} from '../../shared/protocol';

interface TopologyGraphProps {
  snapshot: SessionSnapshot | null;
  arch: Arch;
  selectedNode: SelectableNodeId;
  activePulses: PulseEvent[];
  onSelectNode: (node: SelectableNodeId) => void;
  onOpenTopoSource: () => void;
}

const EDGE_PATHS: Record<string, string> = {
  'sh-vfsd': 'M 366 78 L 366 125',
  'init-vfsd': 'M 739 78 L 739 125',
  'init-xv6fsd': 'M 866 49 L 875 49 L 875 267 L 866 267',
  'init-ext2d': 'M 866 49 L 875 49 L 875 267 L 866 267',
  'init-fat32d': 'M 866 49 L 875 49 L 875 267 L 866 267',
  'init-consoled': 'M 866 49 L 875 49 L 875 267 L 866 267',
  'init-virtio_diskd': 'M 866 49 L 875 49 L 875 385 L 866 385',
  'init-uartd': 'M 866 49 L 875 49 L 875 385 L 866 385',
  'vfsd-xv6fsd': 'M 410 184 L 410 210 L 226 210 L 226 233',
  'vfsd-ext2d': 'M 410 184 L 410 233',
  'vfsd-fat32d': 'M 410 184 L 410 210 L 594 210 L 594 233',
  'vfsd-consoled': 'M 744 184 L 744 233',
  'consoled-vfsd': 'M 804 233 L 804 185',
  'xv6fsd-virtio': 'M 226 300 L 226 351',
  'ext2d-virtio': 'M 410 300 L 410 351',
  'fat32d-virtio': 'M 594 300 L 594 351',
  'consoled-uartd': 'M 744 300 L 744 351',
  'uartd-consoled': 'M 804 351 L 804 301',
  'virtio-kernel': 'M 218 418 L 218 465',
  'uartd-kernel': 'M 779 418 L 779 465',
};

function relatedEdgesFor(selected: SelectableNodeId): Set<string> {
  switch (selected) {
    case 'sh':
      return new Set(['sh-vfsd']);
    case 'kernel':
      return new Set(['virtio-kernel', 'uartd-kernel']);
    case 'init':
      return new Set(['init-vfsd', 'init-virtio_diskd', 'init-ext2d']);
    case 'vfsd':
      return new Set([
        'sh-vfsd',
        'init-vfsd',
        'vfsd-xv6fsd',
        'vfsd-ext2d',
        'vfsd-fat32d',
        'vfsd-consoled',
      ]);
    case 'xv6fsd':
      return new Set(['vfsd-xv6fsd', 'xv6fsd-virtio']);
    case 'ext2d':
      return new Set(['vfsd-ext2d', 'ext2d-virtio']);
    case 'fat32d':
      return new Set(['vfsd-fat32d', 'fat32d-virtio']);
    case 'consoled':
      return new Set(['vfsd-consoled', 'consoled-uartd']);
    case 'virtio_diskd':
      return new Set([
        'xv6fsd-virtio',
        'ext2d-virtio',
        'fat32d-virtio',
        'virtio-kernel',
      ]);
    case 'uartd':
      return new Set(['consoled-uartd', 'uartd-kernel']);
  }
}

function pulseStrokeColor(kind: PulseEvent['kind']): string {
  switch (kind) {
    case 'notify':
      return '#22C55E';
    case 'dead':
      return '#DC2626';
    case 'dma':
    case 'sync':
      return '#EA580C';
    case 'init':
      return '#1A1A18';
  }
}

function ledColor(status?: string): string {
  switch (status) {
    case 'healthy':
      return '#22C55E';
    case 'protected':
      return '#1A1A18';
    case 'recovering':
      return '#EA580C';
    case 'fused':
      return '#DC2626';
    default:
      return '#A8A69E';
  }
}

export function TopologyGraph({
  snapshot,
  arch,
  selectedNode,
  activePulses,
  onSelectNode,
  onOpenTopoSource,
}: TopologyGraphProps) {
  const [topoHovered, setTopoHovered] = useState(false);
  const profile = ARCH_PROFILES[arch];
  const highlightedEdges = useMemo(
    () => relatedEdgesFor(selectedNode),
    [selectedNode]
  );

  const svc = (id: ServiceId) => snapshot?.services[id];

  const pidLabel = (id: ServiceId) => {
    const s = svc(id);
    if (!s) return '#?';
    if (s.status === 'fused') return '已熔断';
    if (s.pid === null) return '...';
    return `#${s.pid}`;
  };

  const edgeStroke = (edgeId: string, base = '#7B7971') =>
    highlightedEdges.has(edgeId) ? '#EA580C' : base;

  const edgeWidth = (edgeId: string) =>
    highlightedEdges.has(edgeId) ? 1.85 : 1.25;

  const edgeMarker = (edgeId: string) =>
    highlightedEdges.has(edgeId) ? 'url(#arrow-orange)' : 'url(#arrow-ink)';

  const virtioSvc = svc('virtio_diskd');
  const ext2Mounted = snapshot?.volumes.ext2.mounted ?? false;
  const fatMounted = snapshot?.volumes.fat32.mounted ?? false;

  const pillBadge = (
    cx: number,
    cy: number,
    w: number,
    text: string,
    tone: 'neutral' | 'orange' | 'emerald'
  ) => {
    const fill =
      tone === 'orange' ? '#FFF3EB' : tone === 'emerald' ? '#ECFDF3' : '#FFFFFF';
    const stroke =
      tone === 'orange' ? '#F3A67C' : tone === 'emerald' ? '#86EFAC' : '#D4D2C9';
    const textFill =
      tone === 'orange' ? '#C2410C' : tone === 'emerald' ? '#15803D' : '#4C4B45';
    return (
      <g>
        <rect
          x={cx - w / 2}
          y={cy - 10}
          width={w}
          height={20}
          rx={10}
          fill={fill}
          stroke={stroke}
          strokeWidth={1}
        />
        <text
          x={cx}
          y={cy + 3.5}
          textAnchor="middle"
          fontFamily="var(--font-mono)"
          fontSize={10}
          fontWeight={600}
          fill={textFill}
        >
          {text}
        </text>
      </g>
    );
  };

  return (
    <div className="topology-stage">
      {topoHovered && (
        <div className="topo-tooltip">
          <div style={{ fontWeight: 700, marginBottom: 4 }}>
            EIPC_TOPO · 内核强制单向调用拓扑截断
          </div>
          <div>
            <code>caller-&gt;topo_tier &gt;= ep-&gt;receiver-&gt;topo_tier → EIPC_TOPO</code>
          </div>
          <div style={{ marginTop: 4, color: '#cfcdc4' }}>
            服务进程 tier 由 <code>init</code> 在启动冻结窗口一次性锁定，同层横向或向上回呼均在内核态即时截断，根除 IPC 死锁。点击右侧标尺可直达源码。
          </div>
        </div>
      )}

      <svg
        className="topology-svg"
        viewBox="0 0 920 536"
        preserveAspectRatio="xMidYMid meet"
        role="img"
        aria-label="HN-xv6 四层微内核架构与 IPC 通信图谱"
      >
        <defs>
          <marker
            id="arrow-ink"
            viewBox="0 0 10 10"
            refX="8.5"
            refY="5"
            markerWidth="6"
            markerHeight="6"
            orient="auto-start-reverse"
          >
            <path d="M 0 1.5 L 9 5 L 0 8.5 z" fill="#7B7971" />
          </marker>
          <marker
            id="arrow-orange"
            viewBox="0 0 10 10"
            refX="8.5"
            refY="5"
            markerWidth="6.5"
            markerHeight="6.5"
            orient="auto-start-reverse"
          >
            <path d="M 0 1.5 L 9 5 L 0 8.5 z" fill="#EA580C" />
          </marker>
          <marker
            id="arrow-green"
            viewBox="0 0 10 10"
            refX="8.5"
            refY="5"
            markerWidth="6"
            markerHeight="6"
            orient="auto-start-reverse"
          >
            <path d="M 0 1.5 L 9 5 L 0 8.5 z" fill="#15803D" />
          </marker>
        </defs>

        {/* Left vertical rail: USER SPACE */}
        <g>
          <rect
            x={10}
            y={10}
            width={28}
            height={416}
            rx={8}
            fill="#EFECE4"
            stroke="#D6D4CC"
            strokeWidth={1}
          />
          <text
            x={24}
            y={218}
            textAnchor="middle"
            fontFamily="var(--font-mono)"
            fontSize={10}
            fontWeight={600}
            fill="#6E6C64"
            letterSpacing="0.06em"
            transform="rotate(-90 24 218)"
          >
            用户态隔离地址空间 · USER SPACE
          </text>
        </g>

        {/* Right vertical rail: EIPC_TOPO (interactive) */}
        <g
          className="topo-rail-btn"
          onMouseEnter={() => setTopoHovered(true)}
          onMouseLeave={() => setTopoHovered(false)}
          onClick={onOpenTopoSource}
        >
          <rect
            x={884}
            y={10}
            width={26}
            height={416}
            rx={8}
            fill="#F4F3EE"
            stroke="#D6D4CC"
            strokeWidth={1}
          />
          <text
            x={897}
            y={218}
            textAnchor="middle"
            fontFamily="var(--font-mono)"
            fontSize={10}
            fontWeight={600}
            fill={topoHovered ? '#EA580C' : '#6E6C64'}
            letterSpacing="0.05em"
            transform="rotate(90 897 218)"
          >
            EIPC_TOPO · 同步调用单向下行 ↓
          </text>
        </g>

        {/* ====== 4 Alternating Horizontal Lanes ====== */}
        {/* Tier 0 */}
        <rect x={46} y={10} width={830} height={78} rx={9} fill="#F2F1EC" stroke="#E0DED6" />
        <text x={60} y={44} fontSize={12} fontWeight={600} fill="#3F3E39">
          应用与监管
        </text>
        <text x={60} y={60} fontFamily="var(--font-mono)" fontSize={10.5} fill="#848279">
          Tier 0
        </text>

        {/* Tier 110 */}
        <rect x={46} y={118} width={830} height={74} rx={9} fill="#ECEBE5" stroke="#DFDDD5" />
        <text x={60} y={150} fontSize={12} fontWeight={600} fill="#3F3E39">
          统一 VFS
        </text>
        <text x={60} y={166} fontFamily="var(--font-mono)" fontSize={10.5} fill="#848279">
          Tier 110
        </text>

        {/* Tier 120 */}
        <rect x={46} y={226} width={830} height={82} rx={9} fill="#F2F1EC" stroke="#E0DED6" />
        <text x={60} y={258} fontSize={12} fontWeight={600} fill="#3F3E39">
          文件系统
        </text>
        <text x={60} y={274} fontSize={12} fontWeight={600} fill="#3F3E39">
          与终端层
        </text>
        <text x={60} y={291} fontFamily="var(--font-mono)" fontSize={10.5} fill="#848279">
          Tier 120
        </text>

        {/* Tier 130 */}
        <rect x={46} y={344} width={830} height={82} rx={9} fill="#ECEBE5" stroke="#DFDDD5" />
        <text x={60} y={380} fontSize={12} fontWeight={600} fill="#3F3E39">
          硬件驱动
        </text>
        <text x={60} y={396} fontFamily="var(--font-mono)" fontSize={10.5} fill="#848279">
          Tier 130
        </text>

        {/* ====== Static Edges ====== */}
        {/* sh -> vfsd */}
        <path
          d={EDGE_PATHS['sh-vfsd']}
          fill="none"
          stroke={edgeStroke('sh-vfsd')}
          strokeWidth={edgeWidth('sh-vfsd')}
          markerEnd={edgeMarker('sh-vfsd')}
        />
        {/* init -> vfsd (dotted supervision) */}
        <path
          d={EDGE_PATHS['init-vfsd']}
          fill="none"
          stroke={edgeStroke('init-vfsd', '#8C8A82')}
          strokeWidth={1.3}
          strokeDasharray="3 3"
          markerEnd={edgeMarker('init-vfsd')}
        />
        {/* init right-gutter supervision spine */}
        <path
          d="M 866 49 L 875 49 L 875 385 L 866 385 M 875 155 L 866 155 M 875 267 L 866 267"
          fill="none"
          stroke={selectedNode === 'init' ? '#EA580C' : '#B5B3AA'}
          strokeWidth={1.1}
          strokeDasharray="2.5 3"
        />

        {/* vfsd -> FS daemons */}
        <path
          d={EDGE_PATHS['vfsd-xv6fsd']}
          fill="none"
          stroke={edgeStroke('vfsd-xv6fsd')}
          strokeWidth={edgeWidth('vfsd-xv6fsd')}
          markerEnd={edgeMarker('vfsd-xv6fsd')}
        />
        <path
          d={EDGE_PATHS['vfsd-ext2d']}
          fill="none"
          stroke={edgeStroke('vfsd-ext2d')}
          strokeWidth={edgeWidth('vfsd-ext2d')}
          markerEnd={edgeMarker('vfsd-ext2d')}
        />
        <path
          d={EDGE_PATHS['vfsd-fat32d']}
          fill="none"
          stroke={edgeStroke('vfsd-fat32d')}
          strokeWidth={edgeWidth('vfsd-fat32d')}
          markerEnd={edgeMarker('vfsd-fat32d')}
        />

        {/* vfsd <-> consoled */}
        <path
          d={EDGE_PATHS['vfsd-consoled']}
          fill="none"
          stroke={edgeStroke('vfsd-consoled')}
          strokeWidth={edgeWidth('vfsd-consoled')}
          markerEnd={edgeMarker('vfsd-consoled')}
        />
        <path
          d={EDGE_PATHS['consoled-vfsd']}
          fill="none"
          stroke="#15803D"
          strokeWidth={1.45}
          strokeDasharray="4 3"
          markerEnd="url(#arrow-green)"
        />

        {/* FS daemons -> virtio_diskd */}
        <path
          d={EDGE_PATHS['xv6fsd-virtio']}
          fill="none"
          stroke={edgeStroke('xv6fsd-virtio')}
          strokeWidth={edgeWidth('xv6fsd-virtio')}
          markerEnd={edgeMarker('xv6fsd-virtio')}
        />
        <path
          d={EDGE_PATHS['ext2d-virtio']}
          fill="none"
          stroke={edgeStroke('ext2d-virtio')}
          strokeWidth={edgeWidth('ext2d-virtio')}
          markerEnd={edgeMarker('ext2d-virtio')}
        />
        <path
          d={EDGE_PATHS['fat32d-virtio']}
          fill="none"
          stroke={edgeStroke('fat32d-virtio')}
          strokeWidth={edgeWidth('fat32d-virtio')}
          markerEnd={edgeMarker('fat32d-virtio')}
        />

        {/* consoled <-> uartd */}
        <path
          d={EDGE_PATHS['consoled-uartd']}
          fill="none"
          stroke={edgeStroke('consoled-uartd')}
          strokeWidth={edgeWidth('consoled-uartd')}
          markerEnd={edgeMarker('consoled-uartd')}
        />
        <path
          d={EDGE_PATHS['uartd-consoled']}
          fill="none"
          stroke="#15803D"
          strokeWidth={1.45}
          strokeDasharray="4 3"
          markerEnd="url(#arrow-green)"
        />

        {/* Privilege boundary dashed line */}
        <line
          x1={10}
          y1={450}
          x2={910}
          y2={450}
          stroke="#8A887F"
          strokeWidth={1.3}
          strokeDasharray="5 4"
        />

        {/* Drivers -> Kernel */}
        <path
          d={EDGE_PATHS['virtio-kernel']}
          fill="none"
          stroke={edgeStroke('virtio-kernel')}
          strokeWidth={edgeWidth('virtio-kernel')}
          markerEnd={edgeMarker('virtio-kernel')}
        />
        <path
          d={EDGE_PATHS['uartd-kernel']}
          fill="none"
          stroke={edgeStroke('uartd-kernel')}
          strokeWidth={edgeWidth('uartd-kernel')}
          markerEnd={edgeMarker('uartd-kernel')}
        />

        {/* ====== Active Causal IPC Pulses (zero fake loops) ====== */}
        {activePulses.map((pulse) =>
          pulse.edges.map((edgeId) => {
            const d = EDGE_PATHS[edgeId];
            if (!d) return null;
            return (
              <path
                key={`${pulse.id}-${edgeId}`}
                d={d}
                className="edge-pulse"
                stroke={pulseStrokeColor(pulse.kind)}
              />
            );
          })
        )}

        {/* ====== Protocol & Isolation Pills ====== */}
        {pillBadge(
          366,
          102,
          168,
          'ipc_call · vfs_abi (FD/挂载)',
          highlightedEdges.has('sh-vfsd') ? 'orange' : 'neutral'
        )}
        {pillBadge(
          739,
          102,
          122,
          'CAP 注入 · 重启通知',
          highlightedEdges.has('init-vfsd') ? 'orange' : 'neutral'
        )}
        {pillBadge(
          410,
          207,
          168,
          'fs_abi (FS_OP_* · nlookup)',
          highlightedEdges.has('vfsd-ext2d') ||
            highlightedEdges.has('vfsd-xv6fsd') ||
            highlightedEdges.has('vfsd-fat32d')
            ? 'orange'
            : 'neutral'
        )}
        {pillBadge(804, 207, 88, 'CAP_N 异步 ↑', 'emerald')}
        {pillBadge(
          226,
          326,
          82,
          'Badge: XV6',
          highlightedEdges.has('xv6fsd-virtio') ? 'orange' : 'neutral'
        )}
        {pillBadge(
          410,
          326,
          86,
          'Badge: EXT2',
          highlightedEdges.has('ext2d-virtio') ? 'orange' : 'neutral'
        )}
        {pillBadge(
          594,
          326,
          92,
          'Badge: FAT32',
          highlightedEdges.has('fat32d-virtio') ? 'orange' : 'neutral'
        )}
        {pillBadge(804, 326, 86, 'CAP_N RX ↑', 'emerald')}
        {pillBadge(
          218,
          432,
          172,
          'dvmmap · pmem · DMA 静默 ✓',
          highlightedEdges.has('virtio-kernel') ? 'orange' : 'neutral'
        )}
        {pillBadge(
          779,
          432,
          134,
          'dvmmap · UART0_IRQ',
          highlightedEdges.has('uartd-kernel') ? 'orange' : 'neutral'
        )}

        {/* Privilege boundary centered pill */}
        <g>
          <rect
            x={322}
            y={439}
            width={340}
            height={22}
            rx={11}
            fill="#F7F6F2"
            stroke="#3A3934"
            strokeWidth={1.1}
          />
          <text
            x={492}
            y={453.5}
            textAnchor="middle"
            fontSize={10.5}
            fontWeight={700}
            fill="#1A1A18"
          >
            ▲ 用户态独立进程 · 特权边界 (IPC / MMIO / IRQ) · 内核态 TCB ▼
          </text>
        </g>

        {/* ====== Service Cards ====== */}

        {/* Tier 0: Shell card (selectable!) */}
        <g
          className={`topo-node ${selectedNode === 'sh' ? 'selected' : ''}`}
          onClick={() => onSelectNode('sh')}
        >
          <rect
            className="topo-card-bg"
            x={140}
            y={20}
            width={452}
            height={58}
            rx={8}
            fill="#FFFFFF"
            stroke="#D4D2C9"
            strokeWidth={1.2}
          />
          <circle cx={157} cy={40} r={4} fill={snapshot?.shPid ? '#22C55E' : '#A8A69E'} />
          <text x={169} y={44} fontSize={13} fontWeight={700} fill="#1A1A18">
            用户态 Shell 与应用工具
          </text>
          {snapshot?.shVerified && snapshot.shPrevPid && snapshot.shPid ? (
            <g>
              <rect
                x={365}
                y={30}
                width={94}
                height={18}
                rx={5}
                fill="#FFF3EB"
                stroke="#F3A67C"
              />
              <text
                x={412}
                y={42.5}
                textAnchor="middle"
                fontFamily="var(--font-mono)"
                fontSize={10}
                fontWeight={700}
                fill="#EA580C"
              >
                PID {snapshot.shPrevPid} → {snapshot.shPid}
              </text>
            </g>
          ) : null}
          <text
            x={576}
            y={43}
            textAnchor="end"
            fontFamily="var(--font-mono)"
            fontSize={11}
            fill="#7D7B73"
          >
            sh · pid {snapshot?.shPid ?? '…'}
          </text>
          <text x={169} y={64} fontFamily="var(--font-mono)" fontSize={10.5} fill="#6B6962">
            仅持 CAP_VFSD · sh · mount · umount · fsck · vfsbench
          </text>
        </g>

        {/* Tier 0: /boot/init */}
        <g
          className={`topo-node ${selectedNode === 'init' ? 'selected' : ''}`}
          onClick={() => onSelectNode('init')}
        >
          <rect
            className="topo-card-bg"
            x={612}
            y={20}
            width={254}
            height={58}
            rx={8}
            fill="#FFFFFF"
            stroke="#D4D2C9"
            strokeWidth={1.2}
          />
          <circle cx={629} cy={40} r={4} fill="#1A1A18" />
          <text
            x={641}
            y={44}
            fontFamily="var(--font-mono)"
            fontSize={13}
            fontWeight={700}
            fill="#1A1A18"
          >
            /boot/init
          </text>
          <text
            x={852}
            y={43}
            textAnchor="end"
            fontFamily="var(--font-mono)"
            fontSize={11}
            fontWeight={600}
            fill={svc('init')?.verified ? '#15803D' : '#585751'}
          >
            {svc('init')?.verified ? 'PID 1 · 防杀 ✓' : 'PID 1 · 防杀'}
          </text>
          <text x={641} y={64} fontSize={10.5} fill="#6B6962">
            控制面端点保活 · 原位重启监管
          </text>
        </g>

        {/* Tier 110: vfsd */}
        <g
          className={`topo-node ${selectedNode === 'vfsd' ? 'selected' : ''} ${
            svc('vfsd')?.status === 'fused' ? 'fused' : ''
          }`}
          onClick={() => onSelectNode('vfsd')}
        >
          <rect
            className="topo-card-bg"
            x={140}
            y={126}
            width={726}
            height={58}
            rx={8}
            fill="#FFFFFF"
            stroke="#D4D2C9"
            strokeWidth={1.2}
          />
          <circle cx={157} cy={146} r={4} fill={ledColor(svc('vfsd')?.status)} />
          <text
            x={169}
            y={150}
            fontFamily="var(--font-mono)"
            fontSize={13.5}
            fontWeight={700}
            fill="#1A1A18"
          >
            vfsd
          </text>
          <text
            x={216}
            y={150}
            fontFamily="var(--font-mono)"
            fontSize={11}
            fill="#6B6962"
          >
            {svc('vfsd')?.status === 'fused'
              ? '端点已熔断'
              : `pid ${svc('vfsd')?.pid ?? '…'} · ${svc('vfsd')?.procState ?? 'brecv'}`}
          </text>
          {svc('vfsd')?.verified && svc('vfsd')?.prevPid && svc('vfsd')?.pid && (
            <g>
              <rect
                x={348}
                y={136}
                width={94}
                height={18}
                rx={5}
                fill="#FFF3EB"
                stroke="#F3A67C"
              />
              <text
                x={395}
                y={148.5}
                textAnchor="middle"
                fontFamily="var(--font-mono)"
                fontSize={10}
                fontWeight={700}
                fill="#EA580C"
              >
                PID {svc('vfsd')?.prevPid} → {svc('vfsd')?.pid}
              </text>
            </g>
          )}
          <text
            x={852}
            y={149}
            textAnchor="end"
            fontFamily="var(--font-mono)"
            fontSize={10.5}
            fill="#7D7B73"
          >
            接收端点 CAP_VFSD
          </text>
          <text x={169} y={170} fontSize={10.5} fill="#585751">
            统一 FD 表 · 内存管道 · 挂载表 (支持自动重挂恢复) · vnode 缓存 · 抽象 ELF 流装载
          </text>
        </g>

        {/* Tier 120: xv6fsd */}
        <g
          className={`topo-node ${selectedNode === 'xv6fsd' ? 'selected' : ''} ${
            svc('xv6fsd')?.status === 'fused' ? 'fused' : ''
          }`}
          onClick={() => onSelectNode('xv6fsd')}
        >
          <rect
            className="topo-card-bg"
            x={140}
            y={234}
            width={172}
            height={66}
            rx={8}
            fill="#FFFFFF"
            stroke="#D4D2C9"
            strokeWidth={1.2}
          />
          <circle cx={155} cy={253} r={3.8} fill={ledColor(svc('xv6fsd')?.status)} />
          <text
            x={166}
            y={257}
            fontFamily="var(--font-mono)"
            fontSize={12.5}
            fontWeight={700}
            fill="#1A1A18"
          >
            xv6fsd
          </text>
          <text
            x={300}
            y={256}
            textAnchor="end"
            fontFamily="var(--font-mono)"
            fontSize={10.5}
            fill={svc('xv6fsd')?.status === 'fused' ? '#DC2626' : '#7D7B73'}
          >
            {pidLabel('xv6fsd')}
          </text>
          <text x={155} y={274} fontSize={10.5} fill="#585751">
            根卷 · WAL 日志
          </text>
          <text x={155} y={289} fontFamily="var(--font-mono)" fontSize={10} fill="#7D7B73">
            私有 128b bcache · /
          </text>
        </g>

        {/* Tier 120: ext2d */}
        <g
          className={`topo-node ${selectedNode === 'ext2d' ? 'selected' : ''} ${
            svc('ext2d')?.status === 'fused' ? 'fused' : ''
          }`}
          onClick={() => onSelectNode('ext2d')}
        >
          <rect
            className="topo-card-bg"
            x={324}
            y={234}
            width={172}
            height={66}
            rx={8}
            fill="#FFFFFF"
            stroke="#D4D2C9"
            strokeWidth={1.2}
          />
          <circle cx={339} cy={253} r={3.8} fill={ledColor(svc('ext2d')?.status)} />
          <text
            x={350}
            y={257}
            fontFamily="var(--font-mono)"
            fontSize={12.5}
            fontWeight={700}
            fill="#1A1A18"
          >
            ext2d
          </text>
          <text
            x={484}
            y={256}
            textAnchor="end"
            fontFamily="var(--font-mono)"
            fontSize={10.5}
            fill={svc('ext2d')?.status === 'fused' ? '#DC2626' : '#7D7B73'}
          >
            {pidLabel('ext2d')}
          </text>
          <text x={339} y={274} fontSize={10.5} fill="#585751">
            ext2 · 脏位 fsck
          </text>
          <text
            x={339}
            y={289}
            fontFamily="var(--font-mono)"
            fontSize={10}
            fill={ext2Mounted ? '#15803D' : '#7D7B73'}
          >
            /mnt · {ext2Mounted ? '已挂载 · 自动重挂' : '未挂载 · 自动重挂'}
          </text>
        </g>

        {/* Tier 120: fat32d */}
        <g
          className={`topo-node ${selectedNode === 'fat32d' ? 'selected' : ''} ${
            svc('fat32d')?.status === 'fused' ? 'fused' : ''
          }`}
          onClick={() => onSelectNode('fat32d')}
        >
          <rect
            className="topo-card-bg"
            x={508}
            y={234}
            width={172}
            height={66}
            rx={8}
            fill="#FFFFFF"
            stroke="#D4D2C9"
            strokeWidth={1.2}
          />
          <circle cx={523} cy={253} r={3.8} fill={ledColor(svc('fat32d')?.status)} />
          <text
            x={534}
            y={257}
            fontFamily="var(--font-mono)"
            fontSize={12.5}
            fontWeight={700}
            fill="#1A1A18"
          >
            fat32d
          </text>
          <text
            x={668}
            y={256}
            textAnchor="end"
            fontFamily="var(--font-mono)"
            fontSize={10.5}
            fill={svc('fat32d')?.status === 'fused' ? '#DC2626' : '#7D7B73'}
          >
            {pidLabel('fat32d')}
          </text>
          <text x={523} y={274} fontSize={10.5} fill="#585751">
            FAT32 · LFN 长文件名
          </text>
          <text
            x={523}
            y={289}
            fontFamily="var(--font-mono)"
            fontSize={10}
            fill={fatMounted ? '#15803D' : '#7D7B73'}
          >
            /fat · {fatMounted ? '已挂载 · 脏位 fsck' : '未挂载 · 脏位 fsck'}
          </text>
        </g>

        {/* Tier 120: consoled */}
        <g
          className={`topo-node ${selectedNode === 'consoled' ? 'selected' : ''} ${
            svc('consoled')?.status === 'fused' ? 'fused' : ''
          }`}
          onClick={() => onSelectNode('consoled')}
        >
          <rect
            className="topo-card-bg"
            x={692}
            y={234}
            width={174}
            height={66}
            rx={8}
            fill="#FFFFFF"
            stroke="#D4D2C9"
            strokeWidth={1.2}
          />
          <circle cx={707} cy={253} r={3.8} fill={ledColor(svc('consoled')?.status)} />
          <text
            x={718}
            y={257}
            fontFamily="var(--font-mono)"
            fontSize={12.5}
            fontWeight={700}
            fill="#1A1A18"
          >
            consoled
          </text>
          <text
            x={854}
            y={256}
            textAnchor="end"
            fontFamily="var(--font-mono)"
            fontSize={10.5}
            fill={svc('consoled')?.status === 'fused' ? '#DC2626' : '#7D7B73'}
          >
            {pidLabel('consoled')}
          </text>
          <text x={707} y={274} fontSize={10.5} fill="#585751">
            终端行规程 (零硬件特权)
          </text>
          <text x={707} y={289} fontSize={10} fill="#7D7B73">
            通过 CAP_N 上报输入
          </text>
        </g>

        {/* Tier 130: virtio_diskd */}
        <g
          className={`topo-node ${selectedNode === 'virtio_diskd' ? 'selected' : ''} ${
            virtioSvc?.status === 'fused' ? 'fused' : ''
          }`}
          onClick={() => onSelectNode('virtio_diskd')}
        >
          <rect
            className="topo-card-bg"
            x={140}
            y={352}
            width={540}
            height={66}
            rx={8}
            fill="#FFFFFF"
            stroke="#D4D2C9"
            strokeWidth={1.2}
          />
          <circle cx={157} cy={373} r={4.2} fill={ledColor(virtioSvc?.status)} />
          <text
            x={169}
            y={378}
            fontFamily="var(--font-mono)"
            fontSize={13.5}
            fontWeight={700}
            fill="#1A1A18"
          >
            virtio_diskd
          </text>
          {virtioSvc?.verified && virtioSvc.prevPid && virtioSvc.pid ? (
            <g>
              <rect
                x={278}
                y={363}
                width={94}
                height={19}
                rx={5}
                fill="#FFF3EB"
                stroke="#F3A67C"
              />
              <text
                x={325}
                y={376}
                textAnchor="middle"
                fontFamily="var(--font-mono)"
                fontSize={10.5}
                fontWeight={700}
                fill="#EA580C"
              >
                PID {virtioSvc.prevPid} → {virtioSvc.pid}
              </text>
            </g>
          ) : (
            <text
              x={278}
              y={377}
              fontFamily="var(--font-mono)"
              fontSize={11}
              fill="#7D7B73"
            >
              {pidLabel('virtio_diskd')}
            </text>
          )}
          <text
            x={666}
            y={376}
            textAnchor="end"
            fontSize={11}
            fontWeight={600}
            fill={
              virtioSvc?.status === 'fused'
                ? '#DC2626'
                : selectedNode === 'virtio_diskd'
                  ? '#EA580C'
                  : '#7D7B73'
            }
          >
            {virtioSvc?.status === 'fused'
              ? '端点已熔断'
              : virtioSvc?.verified
                ? '已验证 · 透明自愈'
                : selectedNode === 'virtio_diskd'
                  ? '已选中 · 待注入'
                  : profile.blkBus}
          </text>
          <text x={169} y={401} fontSize={10.5} fill="#585751">
            {profile.virtioSubtitle}
          </text>
        </g>

        {/* Tier 130: uartd */}
        <g
          className={`topo-node ${selectedNode === 'uartd' ? 'selected' : ''} ${
            svc('uartd')?.status === 'fused' ? 'fused' : ''
          }`}
          onClick={() => onSelectNode('uartd')}
        >
          <rect
            className="topo-card-bg"
            x={692}
            y={352}
            width={174}
            height={66}
            rx={8}
            fill="#FFFFFF"
            stroke="#D4D2C9"
            strokeWidth={1.2}
          />
          <circle cx={707} cy={373} r={3.8} fill={ledColor(svc('uartd')?.status)} />
          <text
            x={718}
            y={377}
            fontFamily="var(--font-mono)"
            fontSize={12.5}
            fontWeight={700}
            fill="#1A1A18"
          >
            uartd
          </text>
          <text
            x={854}
            y={376}
            textAnchor="end"
            fontFamily="var(--font-mono)"
            fontSize={10.5}
            fill={svc('uartd')?.status === 'fused' ? '#DC2626' : '#7D7B73'}
          >
            {pidLabel('uartd')}
          </text>
          <text x={707} y={393} fontSize={10.5} fill="#585751">
            16550A 串口独占驱动
          </text>
          <text x={707} y={408} fontFamily="var(--font-mono)" fontSize={10} fill="#7D7B73">
            RX-only UART0_IRQ
          </text>
        </g>

        {/* ====== Bottom Dark Kernel TCB Bar (selectable!) ====== */}
        <g
          className="topo-node"
          onClick={() => onSelectNode('kernel')}
          style={{ cursor: 'pointer' }}
        >
          <rect
            x={10}
            y={466}
            width={900}
            height={60}
            rx={10}
            fill="#1A1A18"
            stroke={selectedNode === 'kernel' ? '#EA580C' : 'transparent'}
            strokeWidth={selectedNode === 'kernel' ? 2.2 : 0}
          />
          <text x={28} y={491} fontSize={13} fontWeight={700} fill="#F5F4EF">
            {profile.kernelBanner}
          </text>
          <text x={28} y={511} fontSize={10.5} fill="#A7A59D">
            进程调度 · COW 虚存 · 纯 IPC 传输与能力授权 · 默认拒绝 IRQ 路由 · dvmmap / pmem 硬件 DMA 静默
          </text>

          <rect
            x={698}
            y={476}
            width={196}
            height={40}
            rx={7}
            fill="#242722"
            stroke="#364135"
          />
          <text
            x={796}
            y={493}
            textAnchor="middle"
            fontFamily="var(--font-mono)"
            fontSize={12}
            fontWeight={700}
            fill="#4ADE80"
          >
            {profile.tcbTextLabel}
          </text>
          <text
            x={796}
            y={508}
            textAnchor="middle"
            fontFamily="var(--font-mono)"
            fontSize={9.5}
            fill="#B7C2B6"
          >
            FS/驱动 0 残留 · 8/8 门禁
          </text>
        </g>
      </svg>
    </div>
  );
}
