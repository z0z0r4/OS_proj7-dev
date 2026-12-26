// SPDX-License-Identifier: BSD-2-Clause
// Unit tests for telemetry-parser, source-reader security boundaries, and fs-bridge validation.

import path from 'node:path';
import { describe, expect, it } from 'vitest';
import {
  KERNEL_SOURCES,
  SERVICE_CATALOG,
  SH_SOURCES,
  TOPO_SOURCE_LINK,
  type SourceLink,
} from '../../shared/catalog.js';
import { validateGuestPath } from '../fs-bridge.js';
import { extractCommandBody } from '../qemu-session.js';
import { readRepoSource, SourceAccessError } from '../source-reader.js';
import {
  inferCommandPulses,
  parseInvariantOutput,
  parseLsOutput,
  parseTelemetryLine,
  parseVfsBenchOutput,
  TelemetryStreamParser,
} from '../telemetry-parser.js';

const REPO_ROOT = path.resolve(import.meta.dirname, '..', '..', '..');

describe('telemetry-parser', () => {
  it('parses init restart, crash loop, sh start, and procdump lines', () => {
    expect(parseTelemetryLine('$ init: restarted ext2d (pid 18)')).toEqual({
      kind: 'service_restarted',
      service: 'ext2d',
      pid: 18,
      raw: 'init: restarted ext2d (pid 18)',
    });

    expect(
      parseTelemetryLine('init: ext2d crash loop detected, endpoint closed')
    ).toEqual({
      kind: 'service_fused',
      service: 'ext2d',
      reason: 'crash_loop',
      raw: 'init: ext2d crash loop detected, endpoint closed',
    });

    expect(parseTelemetryLine('init: starting sh')).toEqual({
      kind: 'sh_started',
      raw: 'init: starting sh',
    });

    expect(parseTelemetryLine('5     1     svc   130   live    virtio_diskd')).toEqual({
      kind: 'procdump_row',
      pid: 5,
      procState: 'live',
      name: 'virtio_diskd',
    });

    // Inline restart notices printed without preceding newline (e.g. svcrecovertest)
    expect(
      parseTelemetryLine(
        '[2/9] testing fat32d auto-recovery & stale FD invalidation... init: restarted fat32d (pid 12)'
      )
    ).toEqual({
      kind: 'service_restarted',
      service: 'fat32d',
      pid: 12,
      raw: 'init: restarted fat32d (pid 12)',
    });

    expect(
      parseTelemetryLine(
        '[7/9] testing... init: ext2d crash loop detected, endpoint closed'
      )
    ).toEqual({
      kind: 'service_fused',
      service: 'ext2d',
      reason: 'crash_loop',
      raw: 'init: ext2d crash loop detected, endpoint closed',
    });
  });

  it('handles split chunks seamlessly in TelemetryStreamParser', () => {
    const parser = new TelemetryStreamParser();
    expect(parser.feed('init: restarted vir')).toEqual([]);
    expect(parser.feed('tio_diskd (pid 21)\nmount: ext2 on /mnt dev 2\n')).toEqual([
      {
        kind: 'service_restarted',
        service: 'virtio_diskd',
        pid: 21,
        raw: 'init: restarted virtio_diskd (pid 21)',
      },
      {
        kind: 'mount',
        fstype: 'ext2',
        mountPoint: '/mnt',
        dev: 2,
        raw: 'mount: ext2 on /mnt dev 2',
      },
    ]);
  });

  it('parses ls output including LFN / >14-char names', () => {
    const sample = [
      '.              1 2 1024',
      '..             1 1 1024',
      'lost+found     1 11 12288',
      'hello.c        2 12 95',
      'verylongfilename.txt 2 13 95',
      'console        3 20 0',
    ].join('\n');

    const entries = parseLsOutput(sample, '/mnt');
    expect(entries).toEqual([
      { name: 'lost+found', path: '/mnt/lost+found', type: 'dir', ino: 11, size: 12288 },
      { name: 'console', path: '/mnt/console', type: 'device', ino: 20, size: 0 },
      { name: 'hello.c', path: '/mnt/hello.c', type: 'file', ino: 12, size: 95 },
      {
        name: 'verylongfilename.txt',
        path: '/mnt/verylongfilename.txt',
        type: 'file',
        ino: 13,
        size: 95,
      },
    ]);
  });

  it('parses vfsbench and invariant test results', () => {
    const bench = parseVfsBenchOutput(
      'vfsbench: write 3 x 262144 bytes = 8 ticks\nvfsbench: read 3 x 262144 bytes = 3 ticks\n'
    );
    expect(bench).toEqual({ iters: 3, bytes: 262144, writeTicks: 8, readTicks: 3 });

    expect(parseInvariantOutput('ipctest', '=== ALL IPC TESTS PASSED! ===\n').passed).toBe(true);
    expect(
      parseInvariantOutput('fscktest', 'fscktest: ALL_OK [TOKEN:FSCK_SELF_HEAL_OK_42]\n').passed
    ).toBe(true);
    expect(
      parseInvariantOutput('dvmmap_pmem', 'dvmmaptest: ALL_OK\npmemtest: ALL_OK\n').passed
    ).toBe(true);
    expect(parseInvariantOutput('dvmmap_pmem', 'dvmmaptest: ALL_OK\n').passed).toBe(false);
  });

  it('extracts clean command body without echoed command or trailing prompt', () => {
    expect(extractCommandBody('cat /mnt/demo.txt\nhello world\n$ ', 'cat /mnt/demo.txt')).toBe(
      'hello world'
    );
    expect(inferCommandPulses('cat /mnt/a > /fat/b').length).toBe(2);
  });
});

describe('fs-bridge path validation', () => {
  it('accepts safe guest paths and rejects traversal / shell metacharacters', () => {
    expect(validateGuestPath('/mnt/demo.txt')).toBe('/mnt/demo.txt');
    expect(validateGuestPath('/fat//sub_1/LongName-2.txt/')).toBe('/fat/sub_1/LongName-2.txt');
    expect(validateGuestPath('/')).toBe('/');

    expect(() => validateGuestPath('/mnt/../etc')).toThrow();
    expect(() => validateGuestPath('/mnt/a; rm /sh')).toThrow();
    expect(() => validateGuestPath('/mnt/space name.txt')).toThrow();
    expect(() => validateGuestPath('/mnt/"quoted"')).toThrow();
    expect(() => validateGuestPath('relative/path')).toThrow();
  });
});

describe('source-reader security whitelist', () => {
  it('resolves dynamic symbol anchors and verifies every catalog SourceLink against live src/', () => {
    const allLinks: SourceLink[] = [
      TOPO_SOURCE_LINK,
      ...SH_SOURCES,
      ...KERNEL_SOURCES('riscv'),
      ...KERNEL_SOURCES('loongarch'),
      ...Object.values(SERVICE_CATALOG).flatMap((svc) => [
        ...svc.sources('riscv'),
        ...svc.sources('loongarch'),
      ]),
    ];

    for (const link of allLinks) {
      const res = readRepoSource(REPO_ROOT, link.path, {
        highlightStart: link.highlightStart,
        highlightEnd: link.highlightEnd,
        anchor: link.anchor,
        span: link.spanLines,
      });
      expect(res.path).toBe(link.path);
      expect(res.lines.length).toBeGreaterThan(0);
      if (link.anchor) {
        const hlLine = res.lines.find((l) => l.line === res.highlightStart);
        expect(hlLine, `${link.label} (${link.path}) anchor "${link.anchor}"`).toBeDefined();
        expect(hlLine!.text).toContain(link.anchor);
      }
    }
  });

  it('blocks path traversal and non-src files', () => {
    expect(() => readRepoSource(REPO_ROOT, '../etc/passwd')).toThrow(SourceAccessError);
    expect(() => readRepoSource(REPO_ROOT, 'src/../../Makefile')).toThrow(SourceAccessError);
    expect(() => readRepoSource(REPO_ROOT, 'docs/web-console.md')).toThrow(SourceAccessError);
    expect(() => readRepoSource(REPO_ROOT, '/etc/passwd')).toThrow(SourceAccessError);
    expect(() => readRepoSource(REPO_ROOT, 'src/kernel/ipc/ipc.c\0.txt')).toThrow(SourceAccessError);
  });
});
