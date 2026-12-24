// SPDX-License-Identifier: BSD-2-Clause
// Live dual-architecture QEMU integration tests for QemuSession + FsBridge.
// Runs when RUN_LIVE_QEMU=1 (e.g. `npm run test:live`).

import path from 'node:path';
import { afterAll, describe, expect, it } from 'vitest';
import type { Arch } from '../../shared/protocol.js';
import { FsBridge } from '../fs-bridge.js';
import { QemuSession } from '../qemu-session.js';
import { parseInvariantOutput, parseVfsBenchOutput } from '../telemetry-parser.js';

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

        // 5. Kill sh, consoled, uartd, xv6fsd, then vfsd -> ensure shell & PIDs stay in sync
        const kSh = await session.killShell();
        expect(kSh.outcome).toBe('restarted');
        expect(kSh.newPid).not.toBe(kSh.oldPid);

        const kCons = await session.killService('consoled');
        expect(kCons.outcome).toBe('restarted');
        expect(kCons.newPid).not.toBe(kCons.oldPid);

        const kUart = await session.killService('uartd');
        expect(kUart.outcome).toBe('restarted');
        expect(kUart.newPid).not.toBe(kUart.oldPid);

        const kXv6 = await session.killService('xv6fsd');
        expect(kXv6.outcome).toBe('restarted');
        expect(kXv6.newPid).not.toBe(kXv6.oldPid);

        const kVfs = await session.killService('vfsd');
        expect(kVfs.outcome).toBe('restarted');
        expect(kVfs.newPid).not.toBe(kVfs.oldPid);
        const pingEcho = await session.execCommand('echo POST_VFSD_OK');
        expect(pingEcho.body).toContain('POST_VFSD_OK');

        // 6. Run ipctest (17/17 incl. AsyncCall), fscktest + svcrecovertest (which print
        // inline `init: restarted ...` across all 7 services), then immediately kill
        // fat32d and ext2d via killService to prove PIDs never desync or hang in `recovering`.
        const ipcRun = await session.execCommand('ipctest', { timeoutMs: 45000 });
        expect(parseInvariantOutput('ipctest', ipcRun.body).passed).toBe(true);

        const fsckRun = await session.execCommand('fscktest', {
          timeoutMs: 45000,
          syncProcsAfter: true,
          resetNonRootMountsAfter: true,
        });
        expect(fsckRun.body).toContain('fscktest: ALL_OK');

        // Wait for init's 5s rapid-restart window to cool down after fscktest
        // before launching svcrecovertest (which uses 5/5 ext2d restarts).
        await session.waitCrashWindowCooldown();

        const svcRecRun = await session.execCommand('svcrecovertest', {
          timeoutMs: 120000,
          syncProcsAfter: true,
          resetNonRootMountsAfter: true,
        });
        expect(svcRecRun.body).toContain('svcrecovertest: ALL_OK');

        const kFatAfterTest = await session.killService('fat32d');
        expect(kFatAfterTest.outcome).toBe('restarted');
        expect(kFatAfterTest.newPid).not.toBe(kFatAfterTest.oldPid);

        const kExtAfterTest = await session.killService('ext2d');
        expect(kExtAfterTest.outcome).toBe('restarted');
        expect(kExtAfterTest.newPid).not.toBe(kExtAfterTest.oldPid);

        // 7. Quick vfsbench parse check
        const bench = await session.execCommand('vfsbench /b.tmp 1 64', { timeoutMs: 25000 });
        const parsed = parseVfsBenchOutput(bench.body);
        expect(parsed).not.toBeNull();
        expect(parsed!.iters).toBe(1);

        // 8. Rapid-kill crash-loop circuit breaker on ext2d
        const fuse = await session.crashLoopService('ext2d');
        expect(fuse.fused).toBe(true);
        expect(session.getSnapshot().services.ext2d.status).toBe('fused');

        // Shell and root remain alive after ext2d circuit break!
        const stillAlive = await session.execCommand('echo SHELL_ALIVE_AFTER_FUSE');
        expect(stillAlive.body).toContain('SHELL_ALIVE_AFTER_FUSE');
      },
      180000
    );
  }
});
