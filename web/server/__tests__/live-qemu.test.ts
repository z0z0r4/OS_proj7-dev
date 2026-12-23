// SPDX-License-Identifier: BSD-2-Clause
// Live dual-architecture QEMU integration tests for QemuSession + FsBridge.
// Runs when RUN_LIVE_QEMU=1 (e.g. `npm run test:live`).

import path from 'node:path';
import { afterAll, describe, expect, it } from 'vitest';
import type { Arch } from '../../shared/protocol.js';
import { FsBridge } from '../fs-bridge.js';
import { QemuSession } from '../qemu-session.js';
import { parseVfsBenchOutput } from '../telemetry-parser.js';

const REPO_ROOT = path.resolve(import.meta.dirname, '..', '..', '..');
const LIVE = process.env.RUN_LIVE_QEMU === '1';

describe.skipIf(!LIVE)('live dual-arch QEMU bridge', () => {
  const session = new QemuSession(REPO_ROOT);
  const fsBridge = new FsBridge(session);

  afterAll(async () => {
    await session.stop();
  });

  for (const arch of ['riscv', 'loongarch'] as Arch[]) {
    it(
      `verifies ${arch}: boot PIDs, mount/write/copy/fsck, kill ext2d/virtio_diskd/vfsd/init, and crash-loop fuse`,
      async () => {
        const snap = await session.start(arch, 'test');
        expect(snap.ready).toBe(true);
        expect(snap.arch).toBe(arch);
        expect(snap.services.init.pid).toBe(1);
        expect(snap.services.vfsd.pid).toBeGreaterThan(1);
        expect(snap.services.ext2d.pid).toBeGreaterThan(1);
        expect(snap.services.virtio_diskd.pid).toBeGreaterThan(1);
        expect(snap.shPid).toBeGreaterThan(1);

        // 1. Mount ext2 + fat32, write, copy across volumes, verify mounted fsck rejection + cycle
        const mounted = await fsBridge.mountAll();
        expect(mounted.ext2).toBe(true);
        expect(mounted.fat32).toBe(true);

        await fsBridge.writeFile('/mnt/proof.txt', 'hello-dual-arch\n');
        const readBack = await fsBridge.readFile('/mnt/proof.txt');
        expect(readBack.content.trim()).toBe('hello-dual-arch');

        await fsBridge.copyFile('/mnt/proof.txt', '/fat/copy.txt');
        const fatRead = await fsBridge.readFile('/fat/copy.txt');
        expect(fatRead.content.trim()).toBe('hello-dual-arch');

        const rejectedFsck = await fsBridge.runFsck('ext2');
        expect(rejectedFsck.ok).toBe(false);
        expect(rejectedFsck.mountedRejected).toBe(true);

        const cycle = await fsBridge.runFsckCycle('ext2');
        expect(cycle.umounted).toBe(true);
        expect(cycle.fsck.ok).toBe(true);
        expect(cycle.remounted).toBe(true);

        // 2. Kill ext2d -> FAT32 untouched, /mnt auto-remounted with data intact
        const kExt2 = await session.killService('ext2d');
        expect(kExt2.outcome).toBe('restarted');
        expect(kExt2.newPid).not.toBe(kExt2.oldPid);
        expect((await fsBridge.readFile('/fat/copy.txt')).content.trim()).toBe('hello-dual-arch');
        expect((await fsBridge.readFile('/mnt/proof.txt')).content.trim()).toBe('hello-dual-arch');

        // 3. Kill virtio_diskd -> DMA quiesce + transparent recovery
        const kBlk = await session.killService('virtio_diskd');
        expect(kBlk.outcome).toBe('restarted');
        expect((await fsBridge.readFile('/mnt/proof.txt')).content.trim()).toBe('hello-dual-arch');

        // 4. Kill PID 1 -> protected
        const kInit = await session.killService('init');
        expect(kInit.outcome).toBe('protected');
        expect(session.getSnapshot().services.init.pid).toBe(1);

        // 5. Kill vfsd -> new vfsd + new sh spawned cleanly
        const kVfs = await session.killService('vfsd');
        expect(kVfs.outcome).toBe('restarted');
        expect(kVfs.newPid).not.toBe(kVfs.oldPid);
        const pingEcho = await session.execCommand('echo POST_VFSD_OK');
        expect(pingEcho.body).toContain('POST_VFSD_OK');

        // 6. Quick vfsbench parse check
        const bench = await session.execCommand('vfsbench /b.tmp 1 64', { timeoutMs: 25000 });
        const parsed = parseVfsBenchOutput(bench.body);
        expect(parsed).not.toBeNull();
        expect(parsed!.iters).toBe(1);

        // 7. Rapid-kill crash-loop circuit breaker on ext2d
        const fuse = await session.crashLoopService('ext2d');
        expect(fuse.fused).toBe(true);
        expect(session.getSnapshot().services.ext2d.status).toBe('fused');

        // Shell and root remain alive after ext2d circuit break!
        const stillAlive = await session.execCommand('echo SHELL_ALIVE_AFTER_FUSE');
        expect(stillAlive.body).toContain('SHELL_ALIVE_AFTER_FUSE');
      },
      60000
    );
  }
});
