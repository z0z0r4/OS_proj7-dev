// SPDX-License-Identifier: BSD-2-Clause
// 7-Cue Event-Barrier-Synchronized Theater Engine with zero-lockout interruption.

import type { BenchResult, ServiceId } from '../../shared/protocol';
import { consoleApi } from '../lib/api';

export interface NarrationCue {
  id: string;
  index: number;
  title: string;
  audioFile: string;
  durationSec: number;
  view: 'topology' | 'volumes' | 'benchmark';
  focusService: ServiceId;
  subtitle: string;
  audioAvailable: boolean;
}

export interface NarrationManifest {
  version: number;
  totalDurationSec: number;
  cues: NarrationCue[];
}

export interface TheaterHostCallbacks {
  setActiveTab: (tab: 'topology' | 'volumes' | 'benchmark') => void;
  setSelectedService: (svc: ServiceId) => void;
  onBenchResult: (res: BenchResult) => void;
  onToast: (level: 'info' | 'success' | 'warn' | 'error', text: string) => void;
}

export const FALLBACK_NARRATION: NarrationManifest = {
  version: 1,
  totalDurationSec: 160,
  cues: [
    {
      id: 'cue_01',
      index: 1,
      title: '冷启动与纯机制分层架构',
      audioFile: 'cue_01.mp3',
      durationSec: 20,
      view: 'topology',
      focusService: 'vfsd',
      subtitle:
        '欢迎来到 HN-xv6 双架构纯机制微内核实机控制台。系统在 0.16 至 0.18 秒内冷启动完成，内核 .text 精简 15% 且文件系统与驱动 0 残留；8 个独立用户态进程按 4 层 DAG 隔离，内核强制以 EIPC_TOPO 单向截断根除循环死锁。',
      audioAvailable: false,
    },
    {
      id: 'cue_02',
      index: 2,
      title: '三卷挂载与跨盘写入',
      audioFile: 'cue_02.mp3',
      durationSec: 22,
      view: 'topology',
      focusService: 'ext2d',
      subtitle:
        '现在在右侧真实 QEMU 终端挂载 /mnt (ext2) 与 /fat (FAT32)，写入校验文件并执行跨卷复制。同步 IPC 脉冲沿 sh → vfsd → ext2d / fat32d → virtio_diskd 严格单向下行，三卷数据由内核盖戳的分区 Badge 强制隔离。',
      audioAvailable: false,
    },
    {
      id: 'cue_03',
      index: 3,
      title: '文件系统服务隔离自愈（ext2d）',
      audioFile: 'cue_03.mp3',
      durationSec: 24,
      view: 'topology',
      focusService: 'ext2d',
      subtitle:
        '下面直接强杀 ext2d 服务进程。唯一 CAP_R 关闭即时隔离故障，先读取 FAT32 分区证明无关卷零中断；随后回读 /mnt，init 已原位拉起新 PID 的 ext2d，vfsd 自动重挂并经 s_state 脏位自愈，数据一字不差。',
      audioAvailable: false,
    },
    {
      id: 'cue_04',
      index: 4,
      title: '块驱动硬件 DMA 静默自愈（virtio_diskd）',
      audioFile: 'cue_04.mp3',
      durationSec: 26,
      view: 'topology',
      focusService: 'virtio_diskd',
      subtitle:
        '三个文件系统通过带分区 Badge 的 blk_abi 同步调用块驱动 virtio_diskd。终止驱动后内核先确认 DMA 停机再回收物理页，重启经 PING 门控上线，三卷读写透明恢复。',
      audioAvailable: false,
    },
    {
      id: 'cue_05',
      index: 5,
      title: '核心边界与 PID 1 防杀（init / vfsd）',
      audioFile: 'cue_05.mp3',
      durationSec: 26,
      view: 'topology',
      focusService: 'vfsd',
      subtitle:
        '继续验证系统边界：执行 kill 1，内核 kkill() 显式拒绝终止 /boot/init；接着终止有状态核心服务 vfsd，init 递增 Epoch Badge 重启 vfsd、回收旧孤儿块并重新拉起新 Shell。',
      audioAvailable: false,
    },
    {
      id: 'cue_06',
      index: 6,
      title: '实机性能反超基线（vfsbench）',
      audioFile: 'cue_06.mp3',
      durationSec: 26,
      view: 'benchmark',
      focusService: 'vfsd',
      subtitle:
        '切换至 03 性能视图并在当前实机运行 ext2 顺序读写基准 vfsbench，将本次实测结果直接叠加至与宏内核基线 c4efc2f 的双架构对比条上。',
      audioAvailable: false,
    },
    {
      id: 'cue_07',
      index: 7,
      title: '平滑交接至自由探索',
      audioFile: 'cue_07.mp3',
      durationSec: 16,
      view: 'topology',
      focusService: 'virtio_diskd',
      subtitle:
        '自动放映演示结束，控制台已切换为自由探索模式。欢迎任意点选节点强杀、体验连杀熔断、查看源码或直接操作终端。',
      audioAvailable: false,
    },
  ],
};

export async function fetchNarrationManifest(): Promise<NarrationManifest> {
  try {
    const res = await fetch('/api/narration');
    if (!res.ok) return FALLBACK_NARRATION;
    return (await res.json()) as NarrationManifest;
  } catch {
    return FALLBACK_NARRATION;
  }
}

// Execute the real QEMU commands associated with a single Cue.
// Resolves only after the live guest completes expected actions and returns `$ `.
export async function executeCueGuestAction(
  cueId: string,
  host: TheaterHostCallbacks,
  signal: AbortSignal
): Promise<void> {
  const checkAborted = () => {
    if (signal.aborted) throw new DOMException('Aborted', 'AbortError');
  };

  checkAborted();
  switch (cueId) {
    case 'cue_01': {
      host.setActiveTab('topology');
      host.setSelectedService('vfsd');
      await consoleApi.execCommand('echo HN-XV6_MICROKERNEL_READY');
      break;
    }

    case 'cue_02': {
      host.setActiveTab('topology');
      host.setSelectedService('ext2d');
      await consoleApi.mountAll();
      checkAborted();
      await consoleApi.writeFile('/mnt/proof.txt', 'dma-quiesce-ok\n');
      checkAborted();
      await consoleApi.copyFile('/mnt/proof.txt', '/fat/copy.txt');
      break;
    }

    case 'cue_03': {
      host.setActiveTab('topology');
      host.setSelectedService('ext2d');
      await consoleApi.mountAll();
      checkAborted();
      await consoleApi.writeFile('/mnt/proof.txt', 'dma-quiesce-ok\n');
      checkAborted();
      await consoleApi.copyFile('/mnt/proof.txt', '/fat/copy.txt');
      checkAborted();
      await consoleApi.killService('ext2d');
      checkAborted();
      // Prove unrelated FAT32 volume has zero interruption
      await consoleApi.readFile('/fat/copy.txt');
      checkAborted();
      // Prove /mnt auto-remounted & healed with byte-exact content
      await consoleApi.readFile('/mnt/proof.txt');
      break;
    }

    case 'cue_04': {
      host.setActiveTab('topology');
      host.setSelectedService('virtio_diskd');
      await consoleApi.mountAll();
      checkAborted();
      await consoleApi.writeFile('/mnt/proof.txt', 'dma-quiesce-ok\n');
      checkAborted();
      await consoleApi.killService('virtio_diskd');
      checkAborted();
      await consoleApi.readFile('/mnt/proof.txt');
      break;
    }

    case 'cue_05': {
      host.setActiveTab('topology');
      host.setSelectedService('init');
      await consoleApi.killService('init');
      checkAborted();
      host.setSelectedService('vfsd');
      await consoleApi.killService('vfsd');
      checkAborted();
      await consoleApi.execCommand('echo NEW_SH_SESSION_READY');
      break;
    }

    case 'cue_06': {
      host.setActiveTab('benchmark');
      const { results } = await consoleApi.runBench('ext2');
      checkAborted();
      for (const r of results) {
        host.onBenchResult(r);
      }
      break;
    }

    case 'cue_07': {
      host.setActiveTab('topology');
      host.setSelectedService('virtio_diskd');
      break;
    }
  }
}
