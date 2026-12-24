// SPDX-License-Identifier: BSD-2-Clause
// Three-volume filesystem bridge strictly following xv6 sh.c lexicon
// (no &&, no >>, no shell quotes, <= 128B line safety, strict path whitelist).

import type { FsckResult, FsEntry, VolumeId } from '../shared/protocol.js';
import type { QemuSession } from './qemu-session.js';
import { parseLsOutput } from './telemetry-parser.js';

const SAFE_PATH_RE = /^\/[A-Za-z0-9._/-]*$/;

export function validateGuestPath(rawPath: string): string {
  if (!rawPath || typeof rawPath !== 'string') {
    throw new Error('路径不能为空');
  }
  const cleaned = rawPath.replace(/\/+/g, '/');
  if (cleaned.length > 96) {
    throw new Error('路径过长（超过 96 字节安全上限）');
  }
  if (!SAFE_PATH_RE.test(cleaned)) {
    throw new Error('路径仅允许字母、数字、点、下划线、连字符和斜杠（无空格或引号）');
  }
  if (cleaned.split('/').some((seg) => seg === '..')) {
    throw new Error('不允许包含 .. 路径段');
  }
  return cleaned.length > 1 ? cleaned.replace(/\/+$/, '') : '/';
}

export class FsBridge {
  private readonly session: QemuSession;

  constructor(session: QemuSession) {
    this.session = session;
  }

  async mountVolume(volume: VolumeId): Promise<{ mounted: boolean; raw: string }> {
    if (volume === 'xv6') {
      return { mounted: true, raw: 'root volume / is always mounted' };
    }
    const mp = volume === 'ext2' ? '/mnt' : '/fat';
    const fstype = volume === 'ext2' ? 'ext2' : 'fat32';
    const snap = this.session.getSnapshot();
    if (snap.volumes[volume].mounted) {
      return { mounted: true, raw: `${mp} already mounted` };
    }
    // Use `;` (xv6 sh.c does not support `&&`)
    const res = await this.session.execCommand(`mkdir ${mp}; mount ${fstype} ${mp}`, {
      label: `挂载 ${fstype} (${mp})`,
    });
    const ok = res.body.includes(`mount: ${fstype} on ${mp}`);
    return { mounted: ok || this.session.getSnapshot().volumes[volume].mounted, raw: res.body };
  }

  async umountVolume(volume: VolumeId): Promise<{ mounted: boolean; raw: string }> {
    if (volume === 'xv6') {
      throw new Error('根卷 / (xv6fs) 不可卸载');
    }
    const mp = volume === 'ext2' ? '/mnt' : '/fat';
    const res = await this.session.execCommand(`umount ${mp}`, {
      label: `卸载 ${mp}`,
    });
    const ok = res.body.includes(`umount: ${mp}`);
    return { mounted: !ok && this.session.getSnapshot().volumes[volume].mounted, raw: res.body };
  }

  async mountAll(): Promise<{ ext2: boolean; fat32: boolean; raw: string }> {
    const r1 = await this.mountVolume('ext2');
    const r2 = await this.mountVolume('fat32');
    return {
      ext2: r1.mounted,
      fat32: r2.mounted,
      raw: [r1.raw, r2.raw].filter(Boolean).join('\n'),
    };
  }

  async listDir(dirPath: string): Promise<FsEntry[]> {
    const safe = validateGuestPath(dirPath);
    const res = await this.session.execCommand(`ls ${safe}`, {
      label: `列出目录 ${safe}`,
    });
    return parseLsOutput(res.body, safe);
  }

  async readFile(filePath: string): Promise<{ path: string; content: string }> {
    const safe = validateGuestPath(filePath);
    const res = await this.session.execCommand(`cat ${safe}`, {
      label: `读取 ${safe}`,
      quietMs: 120,
    });
    if (res.body.startsWith('cat: cannot open ')) {
      throw new Error(res.body.trim());
    }
    return { path: safe, content: res.body };
  }

  async writeFile(filePath: string, content: string): Promise<{ path: string; bytes: number }> {
    const safe = validateGuestPath(filePath);
    const byteLen = Buffer.byteLength(content, 'utf8');
    if (byteLen > 8192) {
      throw new Error(`在线编辑内容超过 8192 字节上限（当前 ${byteLen} 字节）`);
    }
    await this.session.writeFileViaCat(safe, content);
    return { path: safe, bytes: byteLen };
  }

  async makeDir(dirPath: string): Promise<{ path: string; raw: string }> {
    const safe = validateGuestPath(dirPath);
    const res = await this.session.execCommand(`mkdir ${safe}`, {
      label: `新建目录 ${safe}`,
    });
    if (res.body.includes('failed to create')) {
      throw new Error(res.body.trim());
    }
    return { path: safe, raw: res.body };
  }

  async removePath(targetPath: string): Promise<{ path: string; raw: string }> {
    const safe = validateGuestPath(targetPath);
    if (safe === '/' || safe === '/mnt' || safe === '/fat') {
      throw new Error('不允许删除卷根目录或挂载点');
    }
    const res = await this.session.execCommand(`rm ${safe}`, {
      label: `删除 ${safe}`,
    });
    if (res.body.includes('failed to delete')) {
      throw new Error(res.body.trim());
    }
    return { path: safe, raw: res.body };
  }

  async copyFile(srcPath: string, dstPath: string): Promise<{ src: string; dst: string; raw: string }> {
    const safeSrc = validateGuestPath(srcPath);
    const safeDst = validateGuestPath(dstPath);
    // xv6 does not ship `cp`; use native sh redirection `cat <src> > <dst>`
    const res = await this.session.execCommand(`cat ${safeSrc} > ${safeDst}`, {
      label: `跨卷复制 ${safeSrc} → ${safeDst}`,
    });
    if (res.body.includes('cannot open') || res.body.includes('open ') && res.body.includes('failed')) {
      throw new Error(res.body.trim());
    }
    return { src: safeSrc, dst: safeDst, raw: res.body };
  }

  async runFsck(volume: 'ext2' | 'fat32'): Promise<FsckResult> {
    const snap = this.session.getSnapshot();
    const wasMounted = snap.volumes[volume].mounted;
    const res = await this.session.execCommand(`fsck ${volume}`, {
      label: `离线自检 fsck ${volume}`,
    });
    const m = /fsck:\s+(ext2|fat32)\s+dev\s+\d+\s+clean\s+\((\d+)\s+repaired\)/.exec(res.body);
    if (m) {
      return {
        volume,
        ok: true,
        repaired: Number(m[2]),
        mountedRejected: false,
        raw: m[0],
        at: Date.now(),
      };
    }
    return {
      volume,
      ok: false,
      repaired: 0,
      mountedRejected: wasMounted && res.body.includes('fsck: failed'),
      raw: res.body.trim() || 'fsck: failed',
      at: Date.now(),
    };
  }

  async runFsckCycle(volume: 'ext2' | 'fat32'): Promise<{
    umounted: boolean;
    fsck: FsckResult;
    remounted: boolean;
  }> {
    const snap = this.session.getSnapshot();
    let umounted = !snap.volumes[volume].mounted;
    if (snap.volumes[volume].mounted) {
      const u = await this.umountVolume(volume);
      umounted = !u.mounted;
    }
    const fsck = await this.runFsck(volume);
    const m = await this.mountVolume(volume);
    return { umounted, fsck, remounted: m.mounted };
  }
}
