import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';
import {
  collectEvidence,
  createAiTrace,
  findSymbolLine,
  getAiConfig,
  validateModelTrace,
} from './ai-trace.js';
import { traceCommand } from '../src/traces.js';

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const readSourceLine = (relative, lineNumber) => {
  const lines = fs.readFileSync(path.join(REPO_ROOT, relative), 'utf8').split(/\r?\n/);
  return lines[lineNumber - 1] ?? '';
};
// Anchor live-repo tests to permanent, architecture-independent core files rather than
// transitional kernel VFS/FS symbols or hardcoded line numbers.
const baseTrace = {
  command: 'cat',
  raw: 'cat /mnt/hello',
  backend: 'ext2',
  status: 'success',
  nodes: [
    { layer: 'user', title: 'cat 用户程序', fn: 'main()', file: 'src/user/cat.c', line: 1 },
    { layer: 'user', title: 'shell 命令执行', fn: 'runcmd()', file: 'src/user/sh.c', line: 1 },
    { layer: 'syscall', title: '系统调用分派', fn: 'syscall()', file: 'src/kernel/syscall.c', line: 1 },
    { layer: 'syscall', title: '进程退出处理', fn: 'sys_exit()', file: 'src/kernel/sysproc.c', line: 1 },
  ],
};
const payload = {
  command: 'cat /mnt/hello',
  arch: 'riscv',
  terminalMode: 'demo',
  state: { cwd: '/', mounts: { ext2: '/mnt', fat32: '' } },
  result: { success: true, backend: 'ext2' },
  baseTrace,
};

const validNodes = [
  { layer: 'user', title: '解析参数', symbol: 'main', fn: 'main(int argc, char **argv)', file: 'src/user/cat.c', line: 99999, role: '解析文件路径并读取输出内容。' },
  { layer: 'user', title: '执行命令', symbol: 'runcmd', fn: 'runcmd(struct cmd *cmd)', file: 'src/user/sh.c', line: 99999, role: '由 shell 解析并拉起目标用户程序。' },
  { layer: 'syscall', title: '分派系统调用', symbol: 'syscall', fn: 'syscall(void)', file: 'src/kernel/syscall.c', line: 99999, role: '根据系统调用号调用对应的 sys_* 处理函数。' },
  { layer: 'syscall', title: '处理进程退出', symbol: 'sys_exit', fn: 'sys_exit(void)', file: 'src/kernel/sysproc.c', line: 99999, role: '接收退出码并终止当前进程。' },
];

test('AI configuration requires an endpoint and model but supports local services without a key', () => {
  assert.equal(getAiConfig({}).available, false);
  const config = getAiConfig({
    AI_API_URL: 'http://localhost:11434/v1/chat/completions',
    AI_MODEL: 'local-model',
    AI_THINKING: 'disabled',
  });
  assert.equal(config.available, true);
  assert.equal(config.apiKey, '');
  assert.equal(config.thinking, 'disabled');
});

test('source evidence and symbol locations come from the current repository', () => {
  const evidence = collectEvidence(REPO_ROOT, payload);
  assert.ok(evidence.some((item) => item.file === 'src/user/cat.c'));
  assert.ok(evidence.some((item) => item.file === 'src/kernel/syscall.c'));
  assert.ok(evidence.some((item) => item.file === 'src/kernel/sysproc.c'));
  const syscallLine = findSymbolLine(REPO_ROOT, 'src/kernel/syscall.c', 'syscall');
  assert.ok(syscallLine > 0);
  assert.match(readSourceLine('src/kernel/syscall.c', syscallLine), /^\s*syscall\s*\(/);
  const sysExitLine = findSymbolLine(REPO_ROOT, 'src/kernel/sysproc.c', 'sys_exit');
  assert.ok(sysExitLine > 0);
  assert.match(readSourceLine('src/kernel/sysproc.c', sysExitLine), /^\s*sys_exit\s*\(/);
  assert.equal(findSymbolLine(REPO_ROOT, 'src/kernel/syscall.c', 'invented_function'), 0);
});

test('symbol matching supports C functions, assembly labels, and syscall wrappers in an isolated fixture repo', (t) => {
  const fixtureRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'ai-trace-fixture-'));
  t.after(() => fs.rmSync(fixtureRoot, { recursive: true, force: true }));
  fs.mkdirSync(path.join(fixtureRoot, 'src/kernel'), { recursive: true });
  fs.mkdirSync(path.join(fixtureRoot, 'src/user'), { recursive: true });
  fs.writeFileSync(path.join(fixtureRoot, 'src/kernel/trampoline.S'), '.globl uservec\nuservec:\n  ret\n');
  fs.writeFileSync(path.join(fixtureRoot, 'src/user/usys.pl'), 'entry("exit");\n');
  fs.writeFileSync(path.join(fixtureRoot, 'src/kernel/vfs.c'), 'int\nvfs_read(void)\n{\n  return 0;\n}\n');
  fs.writeFileSync(path.join(fixtureRoot, 'README.md'), 'outside allowed source dirs\n');

  assert.equal(findSymbolLine(fixtureRoot, 'src/kernel/trampoline.S', 'uservec'), 2);
  assert.equal(findSymbolLine(fixtureRoot, 'src/user/usys.pl', 'exit'), 1);
  assert.equal(findSymbolLine(fixtureRoot, 'src/kernel/vfs.c', 'vfs_read'), 2);
  assert.equal(findSymbolLine(fixtureRoot, 'README.md', 'outside'), 0);
  assert.equal(findSymbolLine(fixtureRoot, 'src/kernel/../../README.md', 'outside'), 0);
});

test('model nodes are anchored to real symbols and fabricated files are rejected', () => {
  const evidence = collectEvidence(REPO_ROOT, payload);
  const output = validateModelTrace(REPO_ROOT, {
    nodes: [...validNodes, {
      layer: 'vfs', title: '伪造节点', symbol: 'magic_lookup', file: 'src/kernel/not-real.c', role: '不应通过。',
    }],
  }, evidence);
  assert.equal(output.nodes.length, 4);
  assert.equal(output.nodes[0].line, findSymbolLine(REPO_ROOT, 'src/user/cat.c', 'main'));
  assert.notEqual(output.nodes[0].line, validNodes[0].line);
  assert.match(readSourceLine('src/user/cat.c', output.nodes[0].line), /^\s*main\s*\(/);
  assert.equal(output.warnings.length, 1);
});

test('AI trace request returns a validated trace without trusting model line numbers', async () => {
  const fetchImpl = async (_url, options) => {
    const request = JSON.parse(options.body);
    assert.equal(request.model, 'test-model');
    assert.deepEqual(request.thinking, { type: 'disabled' });
    assert.match(request.messages[1].content, /cat \/mnt\/hello/);
    return {
      ok: true,
      json: async () => ({ choices: [{ message: { content: JSON.stringify({ nodes: validNodes }) } }] }),
    };
  };
  const result = await createAiTrace({
    repoRoot: REPO_ROOT,
    config: { available: true, endpoint: 'https://example.invalid/chat/completions', model: 'test-model', apiKey: 'secret', thinking: 'disabled', timeoutMs: 3000 },
    payload,
    fetchImpl,
  });
  assert.equal(result.trace.analysis, 'ai');
  assert.equal(result.trace.nodes.length, 4);
  const expectedSysExitLine = findSymbolLine(REPO_ROOT, 'src/kernel/sysproc.c', 'sys_exit');
  assert.equal(result.trace.nodes[3].line, expectedSysExitLine);
  assert.notEqual(result.trace.nodes[3].line, validNodes[3].line);
  assert.match(readSourceLine('src/kernel/sysproc.c', result.trace.nodes[3].line), /^\s*sys_exit\s*\(/);
  assert.ok(result.meta.evidenceCount >= 4);
});

test('AI request stops when the browser cancels an obsolete command', async () => {
  const controller = new AbortController();
  const fetchImpl = async (_url, options) => new Promise((_resolve, reject) => {
    options.signal.addEventListener('abort', () => {
      const error = new Error('aborted');
      error.name = 'AbortError';
      reject(error);
    }, { once: true });
  });
  const pending = createAiTrace({
    repoRoot: REPO_ROOT,
    config: { available: true, endpoint: 'https://example.invalid/chat/completions', model: 'test-model', apiKey: '', thinking: '', timeoutMs: 3000 },
    payload,
    fetchImpl,
    signal: controller.signal,
  });
  controller.abort();
  await assert.rejects(pending, /AI 分析已取消/);
});

test('every deterministic trace node resolves its file and symbol dynamically against the live repo', () => {
  const state = { cwd: '/', mounts: { ext2: '/mnt', fat32: '/fat' } };
  const commands = [
    'ls /',
    'cat /README',
    'cat /mnt/hello.c',
    'cat /fat/HELLO.TXT',
    'echo hi',
    'echo hi > /note',
    'echo hi > /mnt/note',
    'echo hi > /fat/NOTE.TXT',
    'mount ext2 /mnt',
    'mount fat32 /fat',
    'umount /mnt',
    'umount /fat',
    'umount /',
    'mkdir /d',
    'mkdir /mnt/d',
    'mkdir /fat/D',
    'rm /a',
    'rm /mnt/a',
    'rm /fat/A',
    'ln /a /b',
    'ln /mnt/a /mnt/b',
    'ln /fat/A /fat/B',
    'cd /mnt',
    'cd /fat',
    'cd /',
    'ps',
  ];
  for (const cmd of commands) {
    const trace = traceCommand(cmd, state);
    assert.ok(trace.nodes.length >= 3, `expected >=3 nodes for "${cmd}"`);
    for (const node of trace.nodes) {
      assert.ok(node.symbol, `missing symbol anchor on ${cmd} -> ${node.id}`);
      const fullPath = path.join(REPO_ROOT, node.file);
      assert.ok(fs.existsSync(fullPath), `missing file ${node.file} for ${cmd} -> ${node.id}`);
      const resolved = findSymbolLine(REPO_ROOT, node.file, node.symbol);
      assert.ok(resolved > 0, `symbol "${node.symbol}" not found in ${node.file} for ${cmd} -> ${node.id}`);
    }
  }
});
