import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, readFile, readdir, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

const script = fileURLToPath(new URL('./computer-use/mcp-gateway.mjs', import.meta.url));

test('guest launcher isolates the internal code listener and cleans up children on shutdown', { timeout: 10_000 }, async t => {
  const root = await mkdtemp(join(tmpdir(), 'vg-launch-'));
  const code = join(root, 'code');
  const gateway = join(root, 'gateway');
  const report = join(root, 'report.json');
  const servers = join(root, 'servers.json');
  await writeFile(servers, JSON.stringify([{ name: 'browser', transport: 'stdio', command: 'browser-mcp', args: ['--example'] }]));
  await writeFile(code, `#!${process.execPath}
import { createServer } from 'node:http';
import { writeFileSync } from 'node:fs';
writeFileSync(${JSON.stringify(join(root, 'code-pid'))}, String(process.pid));
createServer((req, res) => res.writeHead(405, { Allow: 'POST' }).end())
  .listen(Number(process.env.MCP_V8_HTTP_PORT), process.env.MCP_V8_BIND_HOST);
`, { mode: 0o700 });
  await writeFile(gateway, `#!${process.execPath}
import { readFileSync, writeFileSync } from 'node:fs';
writeFileSync(${JSON.stringify(report)}, JSON.stringify({
  config: JSON.parse(readFileSync(process.argv[3])), pid: process.pid,
  admin: process.env.ADMIN_ADDR, stats: process.env.STATS_ADDR, readiness: process.env.READINESS_ADDR,
}));
setInterval(() => {}, 1000);
`, { mode: 0o700 });
  const child = spawn(process.execPath, [script, code, gateway, servers], {
    env: { ...process.env, TMPDIR: root, MCP_V8_BIND_HOST: '0.0.0.0', MCP_V8_HTTP_PORT: '8788', COMPUTER_USE_ROOTLESS: '1' },
    stdio: ['ignore', 'ignore', 'pipe'],
  });
  let log = '';
  child.stderr.on('data', data => { log += data; });
  const exited = once(child, 'exit');
  t.after(async () => { child.kill(); await exited; await rm(root, { recursive: true, force: true }); });
  let result;
  for (let i = 0; i < 60 && !result && child.exitCode === null; i++) {
    result = await readFile(report, 'utf8').then(JSON.parse).catch(() => undefined);
    if (!result) await delay(50);
  }
  assert.ok(result, log);
  assert.deepEqual(result.config.gateways.guest, { bindAddress: '0.0.0.0', port: 8788 });
  const backend = result.config.mcp.targets[0].mcp;
  assert.equal(backend.host, '127.0.0.1');
  assert.notEqual(backend.port, 8788);
  assert.equal(result.admin, 'off');
  assert.equal(result.stats, 'off');
  assert.equal(result.readiness, 'off');
  assert.match(result.config.mcp.endpoints[0].server.instructions, /Wayland/);
  assert.deepEqual(result.config.mcp.endpoints[0].targets, [{ name: 'browser', stdio: { cmd: 'browser-mcp', args: ['--example'] } }]);
  const codePid = Number(await readFile(join(root, 'code-pid'), 'utf8'));
  child.kill();
  assert.equal((await exited)[0], 0, log);
  for (const pid of [codePid, result.pid]) assert.throws(() => process.kill(pid, 0), { code: 'ESRCH' });
  assert.deepEqual((await readdir(root)).filter(name => name.startsWith('virland-guest-mcp-')), []);
});

test('guest launcher fails promptly if the code child fails before readiness', { timeout: 10_000 }, async t => {
  const root = await mkdtemp(join(tmpdir(), 'vg-launch-'));
  t.after(() => rm(root, { recursive: true, force: true }));
  const code = join(root, 'code');
  await writeFile(code, '#!/bin/sh\nexit 42\n', { mode: 0o700 });
  await assert.rejects(promisify(execFile)(process.execPath, [script, code, '/must-not-start'], {
    env: { ...process.env, TMPDIR: root }, timeout: 5000,
  }), /Guest MCP process exited \(42\)/);
  assert.deepEqual((await readdir(root)).filter(name => name.startsWith('virland-guest-mcp-')), []);
});
