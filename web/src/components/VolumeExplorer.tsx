// SPDX-License-Identifier: BSD-2-Clause
// View 02: Three-Volume Filesystem Explorer mapped 1:1 to real QEMU commands.

import { useCallback, useEffect, useState } from 'react';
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
  onToast: (level: 'info' | 'success' | 'warn' | 'error', text: string) => void;
  onUserInteraction?: () => void;
}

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
    spec: 'dev 1 · WAL 日志 · 根卷',
    service: 'xv6fsd',
  },
  {
    id: 'ext2',
    mountPoint: '/mnt',
    title: '/mnt  (ext2)',
    spec: 'dev 2 · s_state 脏位自愈',
    service: 'ext2d',
  },
  {
    id: 'fat32',
    mountPoint: '/fat',
    title: '/fat  (FAT32)',
    spec: 'dev 3 · LFN 长文件名 · FAT[1]',
    service: 'fat32d',
  },
];

export function VolumeExplorer({
  snapshot,
  onKillService,
  onToast,
  onUserInteraction,
}: VolumeExplorerProps) {
  const [activeVol, setActiveVol] = useState<VolumeId>('xv6');
  const [currentDir, setCurrentDir] = useState<string>('/');
  const [entries, setEntries] = useState<FsEntry[]>([]);
  const [loadingDir, setLoadingDir] = useState(false);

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

  // Refresh listing when session boots or currentDir changes
  useEffect(() => {
    if (!ready) return;
    const volState = snapshot?.volumes[activeVol];
    if (activeVol !== 'xv6' && !volState?.mounted) {
      setEntries([]);
      return;
    }
    void refreshDir(currentDir);
  }, [ready, snapshot?.sessionId, currentDir, activeVol, snapshot?.volumes.ext2.mounted, snapshot?.volumes.fat32.mounted, refreshDir]);

  const selectVolume = (volId: VolumeId) => {
    onUserInteraction?.();
    const mp = volId === 'xv6' ? '/' : volId === 'ext2' ? '/mnt' : '/fat';
    setActiveVol(volId);
    setCurrentDir(mp);
    setEditingPath(null);
    setInlineMode(null);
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
    if (entry.type === 'dir') {
      setCurrentDir(entry.path);
      setEditingPath(null);
      return;
    }
    if (entry.type === 'device') {
      onToast('info', `${entry.path} 为字符设备节点，不支持文本预览`);
      return;
    }
    if (entry.size > 8192) {
      onToast('warn', `${entry.name} 大小 ${entry.size} B 超过在线预览上限 (8 KiB)`);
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
          <span className="mod-code">MOD.A // 02</span>
          <span className="mod-title">三卷文件系统实机浏览器（1:1 映射 MOD.B 命令）</span>
        </div>
        <button
          type="button"
          className="btn-outline-sm"
          disabled={!ready || busy}
          onClick={() => {
            onUserInteraction?.();
            void consoleApi.mountAll().then(() => {
              onToast('success', '三卷全部挂载就绪');
              void refreshDir(currentDir);
            });
          }}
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
                  {vm.spec} · {vm.service} #{sState?.pid ?? '?'}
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
            </div>
            <div className="vol-actions">
              <button
                type="button"
                className="chip-btn"
                disabled={!ready || busy || !activeMounted}
                onClick={() => void refreshDir(currentDir)}
              >
                {loadingDir ? '刷新中...' : '刷新 ls'}
              </button>
              <button
                type="button"
                className="chip-btn"
                disabled={!ready || busy || !activeMounted}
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
                disabled={!ready || busy || !activeMounted}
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
            {!activeMounted ? (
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
                    <th>大小 (B)</th>
                    <th style={{ textAlign: 'right' }}>操作</th>
                  </tr>
                </thead>
                <tbody>
                  {entries.length === 0 && (
                    <tr>
                      <td
                        colSpan={5}
                        style={{
                          textAlign: 'center',
                          padding: 18,
                          color: 'var(--ink-muted)',
                        }}
                      >
                        {loadingDir ? '正在向实机执行 ls ...' : '空目录'}
                      </td>
                    </tr>
                  )}
                  {entries.map((ent) => (
                    <tr
                      key={ent.path}
                      onDoubleClick={() => void handleOpenFile(ent)}
                    >
                      <td
                        style={{
                          fontWeight: ent.type === 'dir' ? 700 : 500,
                          color:
                            ent.type === 'dir'
                              ? 'var(--braun-orange)'
                              : 'var(--ink)',
                          cursor: 'pointer',
                        }}
                        onClick={() => void handleOpenFile(ent)}
                      >
                        {ent.type === 'dir' ? `${ent.name}/` : ent.name}
                      </td>
                      <td>{ent.type.toUpperCase()}</td>
                      <td>{ent.ino}</td>
                      <td>{ent.size}</td>
                      <td style={{ textAlign: 'right' }}>
                        <div
                          style={{
                            display: 'inline-flex',
                            gap: 5,
                            justifyContent: 'flex-end',
                          }}
                        >
                          {ent.type === 'file' && (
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
                          {ent.type !== 'device' && (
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

          {editingPath && (
            <div className="fs-editor-panel">
              <div
                style={{
                  display: 'flex',
                  alignItems: 'center',
                  justifyContent: 'space-between',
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
                <div className="vol-actions">
                  <button
                    type="button"
                    className="chip-btn primary"
                    disabled={busy || savingFile}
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
          )}
        </div>
      </div>
    </>
  );
}
