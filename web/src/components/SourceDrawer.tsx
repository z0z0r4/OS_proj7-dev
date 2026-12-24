// SPDX-License-Identifier: BSD-2-Clause
// Lightweight read-only slide-over drawer displaying live repo src/ source code.

import { useEffect, useRef, useState } from 'react';
import type { SourceLink } from '../../shared/catalog';
import type { SourceResponse } from '../../shared/protocol';
import { consoleApi } from '../lib/api';

interface SourceDrawerProps {
  open: boolean;
  title: string;
  links: SourceLink[];
  onClose: () => void;
}

export function SourceDrawer({ open, title, links, onClose }: SourceDrawerProps) {
  const [activeIdx, setActiveIdx] = useState(0);
  const [data, setData] = useState<SourceResponse | null>(null);
  const [loading, setLoading] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const firstHlRef = useRef<HTMLDivElement | null>(null);

  useEffect(() => {
    if (!loading && data && firstHlRef.current) {
      firstHlRef.current.scrollIntoView({ block: 'center', behavior: 'instant' });
    }
  }, [loading, data]);

  useEffect(() => {
    setActiveIdx(0);
  }, [title, links]);

  const currentLink = links[activeIdx] ?? links[0];

  useEffect(() => {
    if (!open || !currentLink) return;
    let cancelled = false;
    setLoading(true);
    setError(null);
    consoleApi
      .readSource(
        currentLink.path,
        currentLink.highlightStart,
        currentLink.highlightEnd,
        currentLink.anchor,
        currentLink.spanLines
      )
      .then((res) => {
        if (!cancelled) {
          setData(res);
          setLoading(false);
        }
      })
      .catch((err: unknown) => {
        if (!cancelled) {
          setError(err instanceof Error ? err.message : String(err));
          setLoading(false);
        }
      });
    return () => {
      cancelled = true;
    };
  }, [open, currentLink]);

  if (!open) return null;

  return (
    <div
      className="source-drawer-backdrop"
      onClick={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <aside className="source-drawer" aria-label="只读源码抽屉">
        <div className="source-drawer-header">
          <div>
            <div className="source-drawer-title">&lt;/&gt; {title}</div>
            {currentLink && (
              <div
                style={{
                  fontFamily: 'var(--font-mono)',
                  fontSize: 10.5,
                  color: '#9e9c93',
                  marginTop: 2,
                }}
              >
                {currentLink.path} · 只读白名单
              </div>
            )}
          </div>
          <button
            type="button"
            className="keycap"
            onClick={onClose}
            aria-label="关闭源码抽屉"
          >
            ESC 关闭
          </button>
        </div>

        <div className="source-drawer-tabs">
          {links.map((lk, idx) => (
            <button
              key={lk.path + lk.label}
              type="button"
              className={`source-tab ${idx === activeIdx ? 'active' : ''}`}
              onClick={() => setActiveIdx(idx)}
            >
              {lk.label}
            </button>
          ))}
        </div>

        {currentLink && <div className="source-note">{currentLink.note}</div>}

        <div className="source-code-scroll">
          {loading && (
            <div style={{ padding: 16, color: '#9e9c93' }}>读取仓库源码中...</div>
          )}
          {error && (
            <div style={{ padding: 16, color: '#fca5a5' }}>读取失败：{error}</div>
          )}
          {!loading &&
            !error &&
            data?.lines.map((row) => {
              const hl =
                data.highlightStart !== undefined &&
                data.highlightEnd !== undefined &&
                row.line >= data.highlightStart &&
                row.line <= data.highlightEnd;
              const isFirstHl =
                data.highlightStart !== undefined && row.line === data.highlightStart;
              return (
                <div
                  key={row.line}
                  ref={isFirstHl ? firstHlRef : undefined}
                  className={`source-line ${hl ? 'highlighted' : ''}`}
                >
                  <span className="source-ln">{row.line}</span>
                  <span className="source-text">{row.text}</span>
                </div>
              );
            })}
        </div>
      </aside>
    </div>
  );
}
