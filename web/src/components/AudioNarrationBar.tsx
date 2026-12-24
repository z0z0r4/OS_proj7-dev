// SPDX-License-Identifier: BSD-2-Clause
// Bottom 54px Offline Chinese Narration Bar with event-barrier synchronization,
// graceful subtitle-paced fallback, VU level bars, and Auto / Free Explore switch.

import { useCallback, useEffect, useRef, useState } from 'react';
import {
  executeCueGuestAction,
  FALLBACK_NARRATION,
  fetchNarrationManifest,
  type NarrationCue,
  type NarrationManifest,
  type TheaterHostCallbacks,
} from '../scenarios/theater';

export type ConsoleMode = 'auto' | 'explore';

interface AudioNarrationBarProps {
  ready: boolean;
  hasFusedService: boolean;
  mode: ConsoleMode;
  interruptSignal: number;
  host: TheaterHostCallbacks;
  onModeChange: (next: ConsoleMode) => void;
  onResetBeforeTheater: () => Promise<void>;
}

function formatSec(sec: number): string {
  const s = Math.max(0, Math.floor(sec));
  const mm = String(Math.floor(s / 60)).padStart(2, '0');
  const ss = String(s % 60).padStart(2, '0');
  return `${mm}:${ss}`;
}

export function AudioNarrationBar({
  ready,
  hasFusedService,
  mode,
  interruptSignal,
  host,
  onModeChange,
  onResetBeforeTheater,
}: AudioNarrationBarProps) {
  const [manifest, setManifest] = useState<NarrationManifest>(FALLBACK_NARRATION);
  const [cueIndex, setCueIndex] = useState(0);
  const [playing, setPlaying] = useState(false);
  const [muted, setMuted] = useState(false);
  const [elapsedInCue, setElapsedInCue] = useState(0);
  const [waitingGuest, setWaitingGuest] = useState(false);
  const [vuLevels, setVuLevels] = useState<number[]>([3, 4, 3, 4, 3]);

  const audioRef = useRef<HTMLAudioElement | null>(null);
  const abortRef = useRef<AbortController | null>(null);
  const runTokenRef = useRef(0);
  const mutedRef = useRef(muted);
  mutedRef.current = muted;
  const hostRef = useRef(host);
  hostRef.current = host;

  useEffect(() => {
    void fetchNarrationManifest().then(setManifest);
  }, []);

  const stopPlayback = useCallback(() => {
    runTokenRef.current += 1;
    abortRef.current?.abort();
    abortRef.current = null;
    if (audioRef.current) {
      audioRef.current.pause();
      audioRef.current.currentTime = 0;
    }
    setPlaying(false);
    setWaitingGuest(false);
    setVuLevels([3, 3, 3, 3, 3]);
  }, []);

  // Any manual user interaction in MOD.A or MOD.B immediately interrupts theater smoothly
  const lastInterruptRef = useRef(interruptSignal);
  useEffect(() => {
    if (interruptSignal !== lastInterruptRef.current) {
      lastInterruptRef.current = interruptSignal;
      if (playing || mode === 'auto') {
        stopPlayback();
        onModeChange('explore');
      }
    }
  }, [interruptSignal, playing, mode, stopPlayback, onModeChange]);

  // Cleanup on unmount
  useEffect(() => stopPlayback, [stopPlayback]);

  // Subtle VU animation during playback (flat when muted or paused)
  useEffect(() => {
    if (!playing || muted) {
      setVuLevels([3, 3, 3, 3, 3]);
      return;
    }
    const id = window.setInterval(() => {
      setVuLevels([
        4 + Math.floor(Math.random() * 10),
        6 + Math.floor(Math.random() * 10),
        5 + Math.floor(Math.random() * 11),
        4 + Math.floor(Math.random() * 9),
        3 + Math.floor(Math.random() * 8),
      ]);
    }, 110);
    return () => window.clearInterval(id);
  }, [playing, muted]);

  const playAudioOrSubtitleBarrier = useCallback(
    (cue: NarrationCue, signal: AbortSignal): Promise<void> => {
      return new Promise((resolve, reject) => {
        const onAbort = () => {
          cleanup();
          reject(new DOMException('Aborted', 'AbortError'));
        };
        if (signal.aborted) {
          reject(new DOMException('Aborted', 'AbortError'));
          return;
        }
        signal.addEventListener('abort', onAbort, { once: true });

        let tickTimer: number | null = null;
        let fallbackTimer: number | null = null;
        let audioEl: HTMLAudioElement | null = null;
        const startTs = Date.now();

        const cleanup = () => {
          signal.removeEventListener('abort', onAbort);
          if (tickTimer !== null) window.clearInterval(tickTimer);
          if (fallbackTimer !== null) window.clearTimeout(fallbackTimer);
          if (audioEl) {
            audioEl.onended = null;
            audioEl.onerror = null;
            audioEl.pause();
          }
        };

        tickTimer = window.setInterval(() => {
          if (audioEl && !Number.isNaN(audioEl.currentTime)) {
            setElapsedInCue(Math.min(cue.durationSec, audioEl.currentTime));
          } else {
            const dt = (Date.now() - startTs) / 1000;
            setElapsedInCue(Math.min(cue.durationSec, dt));
          }
        }, 250);

        const startSubtitleTimer = (sec: number) => {
          fallbackTimer = window.setTimeout(() => {
            setElapsedInCue(cue.durationSec);
            cleanup();
            resolve();
          }, Math.max(1500, sec * 1000));
        };

        if (cue.audioAvailable && !mutedRef.current) {
          audioEl = new Audio(`/audio/${cue.audioFile}`);
          audioEl.muted = mutedRef.current;
          audioRef.current = audioEl;
          audioEl.onended = () => {
            setElapsedInCue(cue.durationSec);
            cleanup();
            resolve();
          };
          audioEl.onerror = () => {
            // Smooth zero-error downgrade to subtitle-paced mode
            audioEl = null;
            startSubtitleTimer(cue.durationSec);
          };
          audioEl.play().catch(() => {
            // Autoplay blocked -> downgrade smoothly to subtitle-paced mode
            audioEl = null;
            startSubtitleTimer(cue.durationSec);
          });
        } else {
          // Pure subtitle-paced mode: responsive pacing (slightly tighter than full voice for smooth demos)
          startSubtitleTimer(Math.min(cue.durationSec, 9));
        }
      });
    },
    []
  );

  const runFromCue = useCallback(
    async (startIdx: number) => {
      if (!ready) {
        hostRef.current.onToast('warn', '实机 QEMU 正在冷启动，请稍候...');
        return;
      }
      stopPlayback();
      const token = ++runTokenRef.current;
      const ac = new AbortController();
      abortRef.current = ac;
      setPlaying(true);
      onModeChange('auto');

      try {
        if (hasFusedService) {
          hostRef.current.onToast('info', '检测到已熔断服务，放映前自动冷重启干净副本...');
          await onResetBeforeTheater();
          if (token !== runTokenRef.current || ac.signal.aborted) return;
        }
        for (let i = startIdx; i < manifest.cues.length; i++) {
          if (token !== runTokenRef.current || ac.signal.aborted) return;
          const cue = manifest.cues[i];
          setCueIndex(i);
          setElapsedInCue(0);
          hostRef.current.setActiveTab(cue.view);
          hostRef.current.setSelectedService(cue.focusService);

          // Dual-condition event barrier:
          // Advance ONLY when BOTH narration barrier AND real QEMU action complete.
          let audioDone = false;
          let guestDone = false;

          const audioPromise = playAudioOrSubtitleBarrier(cue, ac.signal).then(() => {
            audioDone = true;
            if (!guestDone && !ac.signal.aborted) {
              setWaitingGuest(true);
            }
          });

          const guestPromise = executeCueGuestAction(
            cue.id,
            hostRef.current,
            ac.signal
          ).then(() => {
            guestDone = true;
            setWaitingGuest(false);
          });

          await Promise.all([audioPromise, guestPromise]);
          if (audioDone && guestDone) {
            setWaitingGuest(false);
          }
        }

        if (token === runTokenRef.current && !ac.signal.aborted) {
          setPlaying(false);
          onModeChange('explore');
          hostRef.current.onToast(
            'success',
            '7 段放映已完成，已自动切换至自由探索模式'
          );
        }
      } catch (err) {
        if ((err as Error)?.name === 'AbortError') return;
        setPlaying(false);
        setWaitingGuest(false);
        onModeChange('explore');
        hostRef.current.onToast(
          'error',
          `放映暂停：${err instanceof Error ? err.message : String(err)}`
        );
      }
    },
    [
      ready,
      hasFusedService,
      manifest.cues,
      stopPlayback,
      onModeChange,
      onResetBeforeTheater,
      playAudioOrSubtitleBarrier,
    ]
  );

  const currentCue = manifest.cues[cueIndex] ?? manifest.cues[0];
  const prevDuration = manifest.cues
    .slice(0, cueIndex)
    .reduce((acc, c) => acc + c.durationSec, 0);
  const displayElapsed = prevDuration + elapsedInCue;

  const audioModeTag =
    currentCue.audioAvailable && !muted
      ? `离线语音 · Cue 0${currentCue.index}/0${manifest.cues.length}`
      : `字幕节奏 · Cue 0${currentCue.index}/0${manifest.cues.length}`;

  return (
    <footer className="bottom-bar" aria-label="底部离线中文语音放映栏">
      <div className="audio-controls">
        <button
          type="button"
          className="play-btn"
          title={playing ? '暂停放映' : '开始/继续 7 段实机放映'}
          onClick={() => {
            if (playing) {
              stopPlayback();
              onModeChange('explore');
            } else {
              void runFromCue(cueIndex >= manifest.cues.length - 1 ? 0 : cueIndex);
            }
          }}
        >
          {playing ? '❚❚' : '▶'}
        </button>

        <span className="timecode">
          {formatSec(displayElapsed)} / {formatSec(manifest.totalDurationSec)}
        </span>

        <div className="cue-dots" role="tablist" aria-label="放映章节切换">
          {manifest.cues.map((c, idx) => (
            <button
              key={c.id}
              type="button"
              className={`cue-dot ${
                idx === cueIndex ? 'active' : idx < cueIndex ? 'done' : ''
              }`}
              title={`Cue 0${c.index} · ${c.title}`}
              onClick={() => void runFromCue(idx)}
            />
          ))}
        </div>

        {playing && !muted && (
          <div className="vu-meter" aria-hidden="true">
            {vuLevels.map((h, i) => (
              <span key={i} className="vu-bar" style={{ height: `${h}px` }} />
            ))}
          </div>
        )}

        <button
          type="button"
          className="mute-btn"
          onClick={() => {
            const nextMuted = !muted;
            setMuted(nextMuted);
            if (audioRef.current) {
              audioRef.current.muted = nextMuted;
            }
          }}
          title={muted ? '取消静音' : '切换为纯字幕静音模式'}
        >
          {muted ? '🔇 静音' : '🔊 语音'}
        </button>
      </div>

      <div className="subtitle-track" title={currentCue.subtitle}>
        <span className="subtitle-tag">[{audioModeTag}]</span>
        <span>{currentCue.subtitle}</span>
        {waitingGuest && (
          <span
            style={{
              marginLeft: 8,
              fontFamily: 'var(--font-mono)',
              fontSize: 11,
              color: 'var(--braun-orange)',
              fontWeight: 700,
            }}
          >
            · 等待实机回执
          </span>
        )}
      </div>

      <div className="mode-switch" role="group" aria-label="放映与探索模式切换">
        <button
          type="button"
          className={`mode-btn ${mode === 'auto' ? 'active' : ''}`}
          onClick={() => {
            if (!playing) void runFromCue(cueIndex >= manifest.cues.length - 1 ? 0 : cueIndex);
          }}
        >
          自动放映
        </button>
        <button
          type="button"
          className={`mode-btn ${mode === 'explore' ? 'active' : ''}`}
          onClick={() => {
            stopPlayback();
            onModeChange('explore');
          }}
        >
          自由探索
        </button>
      </div>
    </footer>
  );
}
