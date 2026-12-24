// SPDX-License-Identifier: BSD-2-Clause
// View 02: Three-Volume Filesystem Explorer mapped 1:1 to real QEMU commands.

import { useCallback, useEffect, useMemo, useState } from 'react';
import type {
  FsckResult,
  FsEntry,
  ServiceId,
  SessionSnapshot,
  VolumeId,
} from '../../shared/protocol';
import { consoleApi } from '../lib/api';

interface VolumeExplorerProps {
  snapshot: SessionSnapshot | null;
  onKillService: (svc: ServiceId) => Promise<void>;
  onReset: () => Promise<void>;
  onToast: (level: 'info' | 'success' | 'warn' | 'error', text: string) => void;
  onUserInteraction?: () => void;
}

const MAX_TEXT_PREVIEW_BYTES = 16384;

const VOLUME_META: Array<{
  id: VolumeId;
  mountPoint: '/' | '/mnt' | '/fat';
  title: string;
  spec: string;
  service: 'xv6fsd' | 'ext2d' | 'fat32d';
}> = [
  {
    id: 'xv6',
    mountPoint: '/',
    title: '/  (xv6fs)',
    spec: 'dev 1 · WAL 日志',
    service: 'xv6fsd',
  },
  {
    id: 'ext2',
    mountPoint: '/mnt',
    title: '/mnt  (ext2)',
    spec: 'dev 2 · s_state 脏位',
    service: 'ext2d',
  },
  {
    id: 'fat32',
    mountPoint: '/fat',
    title: '/fat  (FAT32)',
    spec: 'dev 3 · LFN · FAT[1]',
    service: 'fat32d',
  },
];

type FileKind = 'dir' | 'device' | 'text' | 'elf' | 'binary';

function classifyEntry(entry: FsEntry): FileKind {
  if (entry.type === 'dir') return 'dir';
  if (entry.type === 'device') return 'device';
  const lower = entry.name.toLowerCase();
  if (lower.endsWith('.bin') || lower.endsWith('.img') || lower.endsWith('.o')) {
    return 'binary';
  }
  const hasExt = entry.name.includes('.');
  // Stripped xv6 user ELF binaries on / or /tests/ (e.g. cat, ls, sh, ipctest, usertests)
  if (!hasExt && entry.name !== 'README' && entry.size >= 4096) {
    return 'elf';
  }
  if (entry.size > MAX_TEXT_PREVIEW_BYTES) {
    return 'binary';
  }
  return 'text';
}

function formatBytes(n: number): string {
  if (n >= 1024 * 1024) return `${(n / (1024 * 1024)).toFixed(1)} MiB`;
  if (n >= 1024) return `${(n / 1024).toFixed(1)} KiB`;
  return `${n} B`;
}

export function VolumeExplorer({
  snapshot,
  onKillService,
  onReset,
  onToast,
  onUserInteraction,
}: VolumeExplorerProps) {
  const [activeVol, setActiveVol] = useState<VolumeId>('xv6');
  const [currentDir, setCurrentDir] = useState<string>('/');
  const [entries, setEntries] = useState<FsEntry[]>([]);
  const [loadingDir, setLoadingDir] = useState(false);
  const [hideRootBins, setHideRootBins] = useState(true);

  // Inline dialogs & editor
  const [inlineMode, setInlineMode] = useState<
    null | 'mkdir' | 'newfile' | 'copy'
  >(null);
  const [inputName, setInputName] = useState('');
  const [copySource, setCopySource] = useState<FsEntry | null>(null);
  const [copyTargetVol, setCopyTargetVol] = useState<VolumeId>('fat32');
  const [copyTargetName, setCopyTargetName] = useState('');

  const [editingPath, setEditingPath] = useState<string | null>(null);
  const [editorContent, setEditorContent] = useState('');
  const [savingFile, setSavingFile] = useState(false);

  const [fsckNotice, setFsckNotice] = useState<FsckResult | null>(null);

  const busy = Boolean(snapshot?.busy);
  const ready = Boolean(snapshot?.ready);

  const activeServiceId: 'xv6fsd' | 'ext2d' | 'fat32d' =
    activeVol === 'xv6' ? 'xv6fsd' : activeVol === 'ext2' ? 'ext2d' : 'fat32d';
  const activeServiceFused =
    snapshot?.services[activeServiceId]?.status === 'fused' ||
    snapshot?.services.virtio_diskd?.status === 'fused' ||
    snapshot?.services.vfsd?.status === 'fused';

  // Reset transient notices/editor when QEMU session resets or switches arch
  useEffect(() => {
    setFsckNotice(null);
    setEditingPath(null);
    setInlineMode(null);
  }, [snapshot?.sessionId]);

  const refreshDir = useCallback(
    async (dir: string) => {
      if (!ready) return;
      setLoadingDir(true);
      try {
        const res = await consoleApi.listDir(dir);
        setEntries(res.entries);
      } catch (err) {
        onToast('error', err instanceof Error ? err.message : String(err));
      } finally {
        setLoadingDir(false);
      }
    },
    [ready, onToast]
  );

  // Refresh listing when session boots or currentDir / mount state changes
  useEffect(() => {
    if (!ready || activeServiceFused) {
      if (activeServiceFused) setEntries([]);
      return;
    }
    const volState = snapshot?.volumes[activeVol];
    if (activeVol !== 'xv6' && !volState?.mounted) {
      setEntries([]);
      return;
    }
    void refreshDir(currentDir);
  }, [
    ready,
    activeServiceFused,
    snapshot?.sessionId,
    currentDir,
    activeVol,
    snapshot?.volumes.ext2.mounted,
    snapshot?.volumes.fat32.mounted,
    refreshDir,
  ]);

  const displayEntries = useMemo(() => {
    const rank: Record<FileKind, number> = {
      dir: 0,
      text: 1,
      device: 2,
      binary: 3,
      elf: 4,
    };
    const annotated = entries.map((entry) => ({
      entry,
      kind: classifyEntry(entry),
    }));
    const filtered =
      activeVol === 'xv6' && hideRootBins
        ? annotated.filter((item) => item.kind !== 'elf')
        : annotated;
    filtered.sort((a, b) => {
      const dr = rank[a.kind] - rank[b.kind];
      if (dr !== 0) return dr;
      return a.entry.name.localeCompare(b.entry.name);
    });
    return filtered;
  }, [entries, activeVol, hideRootBins]);

  const hiddenElfCount = useMemo(() => {
    if (activeVol !== 'xv6' || !hideRootBins) return 0;
    return entries.filter((e) => classifyEntry(e) === 'elf').length;
  }, [entries, activeVol, hideRootBins]);

  const selectVolume = (volId: VolumeId) => {
    onUserInteraction?.();
    const mp = volId === 'xv6' ? '/' : volId === 'ext2' ? '/mnt' : '/fat';
    setActiveVol(volId);
    setCurrentDir(mp);
    setEditingPath(null);
    setInlineMode(null);
    setFsckNotice(null);
  };

  const handleMountToggle = async (volId: 'ext2' | 'fat32', mounted: boolean) => {
    onUserInteraction?.();
    try {
      if (mounted) {
        await consoleApi.umountVolume(volId);
        onToast('info', `已卸载 ${volId === 'ext2' ? '/mnt' : '/fat'}`);
        if (activeVol === volId) {
          setEntries([]);
          setEditingPath(null);
        }
      } else {
        const { result } = await consoleApi.mountVolume(volId);
        if (result.mounted) {
          onToast('success', `已挂载 ${volId} 到 ${volId === 'ext2' ? '/mnt' : '/fat'}`);
          if (activeVol === volId) {
            await refreshDir(volId === 'ext2' ? '/mnt' : '/fat');
          }
        } else {
          onToast('warn', result.raw || '挂载未成功');
        }
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleMountAll = async () => {
    onUserInteraction?.();
    try {
      const { result } = await consoleApi.mountAll();
      if (result.ext2 && result.fat32) {
        onToast('success', '三卷全部挂载就绪：/ · /mnt · /fat');
      } else {
        onToast('warn', `挂载结果：ext2=${result.ext2 ? 'OK' : '失败'}，fat32=${result.fat32 ? 'OK' : '失败'}`);
      }
      if (!activeServiceFused) {
        await refreshDir(currentDir);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleFsck = async (volId: 'ext2' | 'fat32') => {
    onUserInteraction?.();
    try {
      const { result } = await consoleApi.runFsck(volId);
      setFsckNotice(result);
      if (result.ok) {
        onToast('success', `${result.raw}`);
      } else if (result.mountedRejected) {
        onToast('info', `${volId} 已挂载：受 vfsd 与后端双重保护拒绝离线 fsck`);
      } else {
        onToast('warn', result.raw);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleFsckCycle = async (volId: 'ext2' | 'fat32') => {
    onUserInteraction?.();
    try {
      const { result } = await consoleApi.runFsckCycle(volId);
      setFsckNotice(result.fsck);
      onToast(
        result.fsck.ok && result.remounted ? 'success' : 'warn',
        `闭环完成：umount → ${result.fsck.raw} → mount`
      );
      if (activeVol === volId) {
        await refreshDir(volId === 'ext2' ? '/mnt' : '/fat');
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleOpenFile = async (entry: FsEntry) => {
    onUserInteraction?.();
    const kind = classifyEntry(entry);
    if (kind === 'dir') {
      setCurrentDir(entry.path);
      setEditingPath(null);
      return;
    }
    if (kind === 'device') {
      onToast('info', `${entry.path} 为字符设备节点，不支持文本预览`);
      return;
    }
    if (kind === 'elf') {
      onToast(
        'info',
        `${entry.name} (${formatBytes(entry.size)}) 为编译后的用户态 ELF 可执行程序，可直接在右侧 QEMU 终端输入 ${entry.name} 运行`
      );
      return;
    }
    if (kind === 'binary') {
      onToast(
        'info',
        `${entry.name} (${formatBytes(entry.size)}) 为二进制或大文件，不支持文本在线编辑`
      );
      return;
    }
    try {
      const res = await consoleApi.readFile(entry.path);
      setEditingPath(res.path);
      setEditorContent(res.content);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleSaveFile = async () => {
    if (!editingPath) return;
    onUserInteraction?.();
    setSavingFile(true);
    try {
      const res = await consoleApi.writeFile(editingPath, editorContent);
      onToast('success', `已写入 ${res.path}（${res.bytes} 字节，via cat + Ctrl-D EOF）`);
      await refreshDir(currentDir);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    } finally {
      setSavingFile(false);
    }
  };

  const handleCreateSubmit = async () => {
    const clean = inputName.trim().replace(/^\/+/, '');
    if (!clean) return;
    const fullPath = currentDir === '/' ? `/${clean}` : `${currentDir}/${clean}`;
    onUserInteraction?.();
    try {
      if (inlineMode === 'mkdir') {
        await consoleApi.makeDir(fullPath);
        onToast('success', `已新建目录 ${fullPath}`);
        setInlineMode(null);
        setInputName('');
        await refreshDir(currentDir);
      } else if (inlineMode === 'newfile') {
        await consoleApi.writeFile(fullPath, `created-on-${activeVol}\n`);
        onToast('success', `已创建文件 ${fullPath}`);
        setInlineMode(null);
        setInputName('');
        setEditingPath(fullPath);
        setEditorContent(`created-on-${activeVol}\n`);
        await refreshDir(currentDir);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleCopySubmit = async () => {
    if (!copySource) return;
    const cleanName = copyTargetName.trim().replace(/^\/+/, '');
    if (!cleanName) return;
    const targetPrefix =
      copyTargetVol === 'xv6' ? '' : copyTargetVol === 'ext2' ? '/mnt' : '/fat';
    const dst = `${targetPrefix}/${cleanName}`;
    onUserInteraction?.();
    try {
      if (copyTargetVol !== 'xv6' && !snapshot?.volumes[copyTargetVol].mounted) {
        await consoleApi.mountVolume(copyTargetVol);
      }
      await consoleApi.copyFile(copySource.path, dst);
      onToast('success', `跨卷复制完成：${copySource.path} → ${dst}`);
      setInlineMode(null);
      setCopySource(null);
      if (
        (copyTargetVol === 'xv6' && currentDir === '/') ||
        (copyTargetVol === 'ext2' && currentDir === '/mnt') ||
        (copyTargetVol === 'fat32' && currentDir === '/fat')
      ) {
        await refreshDir(currentDir);
      }
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const handleDelete = async (entry: FsEntry) => {
    onUserInteraction?.();
    try {
      await consoleApi.removePath(entry.path);
      onToast('info', `已删除 ${entry.path}`);
      if (editingPath === entry.path) setEditingPath(null);
      await refreshDir(currentDir);
    } catch (err) {
      onToast('error', err instanceof Error ? err.message : String(err));
    }
  };

  const activeMounted =
    activeVol === 'xv6' || Boolean(snapshot?.volumes[activeVol].mounted);

  const canGoUp =
    (activeVol === 'xv6' && currentDir !== '/') ||
    (activeVol === 'ext2' && currentDir !== '/mnt') ||
    (activeVol === 'fat32' && currentDir !== '/fat');

  const goUp = () => {
    const idx = currentDir.lastIndexOf('/');
    const parent = idx <= 0 ? '/' : currentDir.slice(0, idx);
    setCurrentDir(parent);
  };

  return (
    <>
      <div className="mod-header">
        <div className="mod-title-group">
          <span className="mod-title">三卷文件系统实机浏览器</span>
          <span style={{ fontSize: 11, color: 'var(--ink-muted)' }}>
            所有操作 1:1 映射右侧实时 QEMU 命令
          </span>
        </div>
        <button
          type="button"
          className="btn-outline-sm"
          disabled={!ready || busy}
          onClick={() => void handleMountAll()}
        >
          一键挂载三卷
        </button>
      </div>

      <div className="panel-scroll">
        {/* Top 3 Volume Cards */}
        <div className="volume-grid">
          {VOLUME_META.map((vm) => {
            const vState = snapshot?.volumes[vm.id];
            const sState = snapshot?.services[vm.service];
            const mounted = vm.id === 'xv6' ? true : Boolean(vState?.mounted);
            const fused = sState?.status === 'fused';
            return (
              <div
                key={vm.id}
                className={`vol-card ${activeVol === vm.id ? 'active' : ''}`}
                onClick={() => selectVolume(vm.id)}
              >
                <div className="vol-card-top">
                  <span className="vol-mp">{vm.title}</span>
                  <span
                    className={`status-pill ${
                      fused ? 'fused' : mounted ? 'protected' : ''
                    }`}
                  >
                    {fused ? '已熔断' : mounted ? '已挂载' : '未挂载'}
                  </span>
                </div>
                <div className="vol-meta">
                  {vm.spec} · {vm.service} {fused ? '已关闭' : `#${sState?.pid ?? '?'}`}
                </div>
                {vState?.lastFsck && (
                  <div
                    className="vol-meta"
                    style={{
                      color: vState.lastFsck.ok ? 'var(--emerald)' : 'var(--braun-orange)',
                      fontWeight: 600,
                    }}
                  >
                    {vState.lastFsck.ok
                      ? `✓ clean (${vState.lastFsck.repaired} repaired)`
                      : '已挂载保护拒绝离线 fsck'}
                  </div>
                )}
                <div
                  className="vol-actions"
                  onClick={(e) => e.stopPropagation()}
                >
                  {vm.id === 'xv6' ? (
                    <span className="vol-meta" style={{ padding: '3px 0' }}>
                      根卷不可卸载
                    </span>
                  ) : (
                    <>
                      <button
                        type="button"
                        className={`chip-btn ${mounted ? '' : 'primary'}`}
                        disabled={!ready || busy || fused}
                        onClick={() =>
                          void handleMountToggle(
                            vm.id as 'ext2' | 'fat32',
                            mounted
                          )
                        }
                      >
                        {mounted ? '卸载 umount' : '挂载 mount'}
                      </button>
                      <button
                        type="button"
                        className="chip-btn"
                        disabled={!ready || busy || fused}
                        onClick={() =>
                          void handleFsck(vm.id as 'ext2' | 'fat32')
                        }
                      >
                        离线 fsck
                      </button>
                    </>
                  )}
                  <button
                    type="button"
                    className="chip-btn danger"
                    disabled={!ready || busy || fused}
                    onClick={() => {
                      onUserInteraction?.();
                      void onKillService(vm.service).then(() => {
                        if (activeVol === vm.id && mounted) {
                          void refreshDir(currentDir);
                        }
                      });
                    }}
                    title={`在线强杀 ${vm.service}，验证其余卷零中断与本卷自动重挂`}
                  >
                    ⚡ 强杀 {vm.service}
                  </button>
                </div>
              </div>
            );
          })}
        </div>

        {/* Dual-protection fsck banner */}
        {fsckNotice && (
          <div
            className="fuse-warning-banner"
            style={
              fsckNotice.ok
                ? {
                    background: 'var(--emerald-soft)',
                    borderColor: 'var(--emerald-border)',
                    color: 'var(--emerald)',
                  }
                : undefined
            }
          >
            <span>
              {fsckNotice.ok ? (
                <>
                  <strong>离线一致性自检通过：</strong>
                  <code>{fsckNotice.raw}</code>
                </>
              ) : fsckNotice.mountedRejected ? (
                <>
                  <strong>双重保护生效：</strong>
                  <code>{fsckNotice.volume}</code> 处于已挂载态，受 <code>vfsd</code> 与后端双重保护拒绝离线 <code>fsck</code>（返回 <code>fsck: failed</code>）。
                </>
              ) : (
                <>
                  <strong>fsck 返回：</strong>
                  <code>{fsckNotice.raw}</code>
                </>
              )}
            </span>
            {fsckNotice.mountedRejected && (
              <div className="fuse-warning-actions">
                <button
                  type="button"
                  className="chip-btn primary"
                  disabled={!ready || busy}
                  onClick={() =>
                    void handleFsckCycle(fsckNotice.volume as 'ext2' | 'fat32')
                  }
                >
                  一键 umount → fsck → mount 闭环
                </button>
                <button
                  type="button"
                  className="chip-btn"
                  onClick={() => setFsckNotice(null)}
                >
                  关闭
                </button>
              </div>
            )}
          </div>
        )}

        {/* Middle File Browser */}
        <div className="fs-browser-card">
          <div className="fs-toolbar">
            <div className="fs-breadcrumb">
              <span>路径: {currentDir}</span>
              {canGoUp && (
                <button
                  type="button"
                  className="chip-btn"
                  disabled={busy}
                  onClick={goUp}
                >
                  ↑ 上级目录
                </button>
              )}
              {activeVol === 'xv6' && (
                <button
                  type="button"
                  className="chip-btn"
                  onClick={() => setHideRootBins((v) => !v)}
                  title="切换是否隐藏根目录中已编译的 ELF 可执行程序"
                >
                  {hideRootBins
                    ? `显示系统程序 (+${hiddenElfCount})`
                    : '仅看目录与文本'}
                </button>
              )}
            </div>
            <div className="vol-actions">
              <button
                type="button"
                className="chip-btn"
                disabled={!ready || busy || !activeMounted || activeServiceFused}
                onClick={() => void refreshDir(currentDir)}
              >
                {loadingDir ? '刷新中...' : '刷新 ls'}
              </button>
              <button
                type="button"
                className="chip-btn"
                disabled={!ready || busy || !activeMounted || activeServiceFused}
                onClick={() => {
                  setInlineMode('mkdir');
                  setInputName('');
                }}
              >
                + 新建目录
              </button>
              <button
                type="button"
                className="chip-btn primary"
                disabled={!ready || busy || !activeMounted || activeServiceFused}
                onClick={() => {
                  setInlineMode('newfile');
                  setInputName('demo.txt');
                }}
              >
                + 新建文本
              </button>
            </div>
          </div>

          {(inlineMode === 'mkdir' || inlineMode === 'newfile') && (
            <div className="fs-inline-bar">
              <span>
                {inlineMode === 'mkdir' ? '新建目录名：' : '新建文件名：'}
              </span>
              <input
                className="text-input"
                value={inputName}
                onChange={(e) => setInputName(e.target.value)}
                placeholder="仅限字母数字._-（无空格）"
                onKeyDown={(e) => {
                  if (e.key === 'Enter') void handleCreateSubmit();
                }}
              />
              <button
                type="button"
                className="chip-btn primary"
                disabled={busy}
                onClick={() => void handleCreateSubmit()}
              >
                确定
              </button>
              <button
                type="button"
                className="chip-btn"
                onClick={() => setInlineMode(null)}
              >
                取消
              </button>
            </div>
          )}

          {inlineMode === 'copy' && copySource && (
            <div className="fs-inline-bar">
              <span>
                跨卷复制 <code>{copySource.path}</code> →
              </span>
              <select
                className="text-input"
                value={copyTargetVol}
                onChange={(e) => setCopyTargetVol(e.target.value as VolumeId)}
              >
                <option value="xv6">/ (xv6fs)</option>
                <option value="ext2">/mnt (ext2)</option>
                <option value="fat32">/fat (FAT32)</option>
              </select>
              <span>/</span>
              <input
                className="text-input"
                value={copyTargetName}
                onChange={(e) => setCopyTargetName(e.target.value)}
                placeholder="目标文件名"
                onKeyDown={(e) => {
                  if (e.key === 'Enter') void handleCopySubmit();
                }}
              />
              <button
                type="button"
                className="chip-btn primary"
                disabled={busy}
                onClick={() => void handleCopySubmit()}
              >
                执行 cat 重定向复制
              </button>
              <button
                type="button"
                className="chip-btn"
                onClick={() => {
                  setInlineMode(null);
                  setCopySource(null);
                }}
              >
                取消
              </button>
            </div>
          )}

          <div className="fs-table-wrap">
            {activeServiceFused ? (
              <div style={{ padding: 24, textAlign: 'center', color: 'var(--danger)' }}>
                <div style={{ fontWeight: 600, marginBottom: 8 }}>
                  当前卷所属服务 <code>{activeServiceId}</code> 已触发崩溃循环熔断并关闭端点。
                </div>
                <div style={{ fontSize: 11.5, color: 'var(--ink-secondary)', marginBottom: 12 }}>
                  可点击上方其余卷卡片验证未受影响卷的零中断读写，或点击下方按钮冷重启恢复。
                </div>
                <button
                  type="button"
                  className="chip-btn primary"
                  disabled={busy}
                  onClick={() => void onReset()}
                >
                  ↺ 点击 RESET 恢复干净副本
                </button>
              </div>
            ) : !activeMounted ? (
              <div style={{ padding: 24, textAlign: 'center', color: 'var(--ink-secondary)' }}>
                <div style={{ marginBottom: 8 }}>
                  当前卷 <code>{currentDir}</code> 尚未挂载。
                </div>
                <button
                  type="button"
                  className="chip-btn primary"
                  disabled={!ready || busy}
                  onClick={() =>
                    void handleMountToggle(activeVol as 'ext2' | 'fat32', false)
                  }
                >
                  立即挂载 {activeVol} 到 {currentDir}
                </button>
              </div>
            ) : (
              <table className="fs-table">
                <thead>
                  <tr>
                    <th>名称</th>
                    <th>类型</th>
                    <th>Inode</th>
                    <th>大小</th>
                    <th style={{ textAlign: 'right' }}>操作</th>
                  </tr>
                </thead>
                <tbody>
                  {displayEntries.length === 0 && (
                    <tr>
                      <td
                        colSpan={5}
                        style={{
                          textAlign: 'center',
                          padding: 18,
                          color: 'var(--ink-muted)',
                        }}
                      >
                        {loadingDir ? '正在向实机执行 ls ...' : '空目录（可点击「+ 新建文本」创建文件）'}
                      </td>
                    </tr>
                  )}
                  {displayEntries.map(({ entry: ent, kind }) => (
                    <tr
                      key={ent.path}
                      onDoubleClick={() => {
                        if (kind === 'dir' || kind === 'text') {
                          void handleOpenFile(ent);
                        }
                      }}
                    >
                      <td
                        style={{
                          fontWeight: kind === 'dir' ? 700 : 500,
                          color:
                            kind === 'dir'
                              ? 'var(--braun-orange)'
                              : kind === 'elf' || kind === 'binary'
                                ? 'var(--ink-muted)'
                                : 'var(--ink)',
                          cursor: kind === 'dir' ? 'pointer' : 'default',
                        }}
                        onClick={() => {
                          if (kind === 'dir') void handleOpenFile(ent);
                        }}
                      >
                        {kind === 'dir' ? `${ent.name}/` : ent.name}
                      </td>
                      <td>
                        {kind === 'dir'
                          ? 'DIR'
                          : kind === 'device'
                            ? 'DEV'
                            : kind === 'elf'
                              ? 'ELF BIN'
                              : kind === 'binary'
                                ? 'BIN'
                                : 'TEXT'}
                      </td>
                      <td>{ent.ino}</td>
                      <td>{formatBytes(ent.size)}</td>
                      <td style={{ textAlign: 'right' }}>
                        <div
                          style={{
                            display: 'inline-flex',
                            gap: 5,
                            justifyContent: 'flex-end',
                            alignItems: 'center',
                          }}
                        >
                          {kind === 'text' && (
                            <>
                              <button
                                type="button"
                                className="chip-btn"
                                disabled={busy}
                                onClick={() => void handleOpenFile(ent)}
                              >
                                预览/编辑
                              </button>
                              <button
                                type="button"
                                className="chip-btn"
                                disabled={busy}
                                onClick={() => {
                                  setCopySource(ent);
                                  setCopyTargetVol(
                                    activeVol === 'fat32' ? 'ext2' : 'fat32'
                                  );
                                  setCopyTargetName(ent.name);
                                  setInlineMode('copy');
                                }}
                              >
                                跨卷复制
                              </button>
                            </>
                          )}
                          {(kind === 'elf' || kind === 'binary') && (
                            <span
                              style={{
                                fontSize: 10.5,
                                color: 'var(--ink-muted)',
                                paddingRight: 4,
                              }}
                            >
                              {kind === 'elf' ? 'ELF 程序' : '二进制/大文件'}
                            </span>
                          )}
                          {kind !== 'device' && kind !== 'elf' && ent.name !== 'lost+found' && (
                            <button
                              type="button"
                              className="chip-btn danger"
                              disabled={busy}
                              onClick={() => void handleDelete(ent)}
                            >
                              删除
                            </button>
                          )}
                        </div>
                      </td>
                    </tr>
                  ))}
                </tbody>
              </table>
            )}
          </div>

          {editingPath && (() => {
            const utf8Bytes = new TextEncoder().encode(editorContent).length;
            const overLimit = utf8Bytes > 8192;
            return (
              <div className="fs-editor-panel">
                <div
                  style={{
                    display: 'flex',
                    alignItems: 'center',
                    justifyContent: 'space-between',
                    gap: 8,
                    flexWrap: 'wrap',
                  }}
                >
                  <span
                    style={{
                      fontFamily: 'var(--font-mono)',
                      fontSize: 12,
                      fontWeight: 700,
                    }}
                  >
                    文件编辑：{editingPath}
                  </span>
                  <div className="vol-actions" style={{ alignItems: 'center' }}>
                    <span
                      style={{
                        fontFamily: 'var(--font-mono)',
                        fontSize: 10.5,
                        color: overLimit ? 'var(--danger)' : 'var(--ink-muted)',
                        fontWeight: overLimit ? 700 : 400,
                      }}
                    >
                      {utf8Bytes} / 8192 B
                    </span>
                    <button
                      type="button"
                      className="chip-btn primary"
                      disabled={busy || savingFile || overLimit}
                      onClick={() => void handleSaveFile()}
                    >
                      {savingFile ? '写入中...' : '保存到实机 (cat + EOF)'}
                    </button>
                    <button
                      type="button"
                      className="chip-btn"
                      onClick={() => setEditingPath(null)}
                    >
                      关闭
                    </button>
                  </div>
                </div>
                <textarea
                  className="fs-textarea"
                  value={editorContent}
                  onChange={(e) => setEditorContent(e.target.value)}
                />
              </div>
            );
          })()}
        </div>
      </div>
    </>
  );
}
