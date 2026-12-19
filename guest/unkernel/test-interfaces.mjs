import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';
import { Client } from '@modelcontextprotocol/sdk/client/index.js';
import { StdioClientTransport } from '@modelcontextprotocol/sdk/client/stdio.js';
import { commandArgs, parseCommand, tools } from './idl.mjs';
import { limits } from './resources.mjs';
import { serveHttp } from './servers.mjs';

const cli = fileURLToPath(new URL('./cli.mjs', import.meta.url));

test('CLI generation preserves aliases, option order and literal guest arguments', () => {
  assert.equal(parseCommand(['connect', 'dev', '42']).command, 'attach');
  const args = ['--clear-forwards', '--forward', '1234:80', '--forward', '1235:81'];
  assert.deepEqual(parseCommand(['update', 'dev', ...args]).guestArgs, args);
  const input = { name: 'dev', user: 'root', argv: ['echo', '--help', '', 'a b'] };
  assert.deepEqual(parseCommand(commandArgs('exec', input)).input, input);
  assert.equal(parseCommand(['exec', 'dev', '-t']).input.tty, true);
  assert.throws(() => parseCommand(['update', 'dev', '--minimal']));
  assert.throws(() => parseCommand(['inspect', 'dev', '--unknown']));
  assert.deepEqual(parseCommand(['mcp', '--port', '9090', '--transport', 'http']).input, { transport: 'http', port: 9090 });
  assert.equal(parseCommand(['mcp', '--tool-mode', 'direct']).input.toolMode, 'direct');
  assert.equal(parseCommand(['mcp', '--transport', 'http', '--tool-mode', 'direct']).input.toolMode, 'direct');
  assert.equal(parseCommand(['mcp', '--tool-mode', 'code']).input.toolMode, 'code');
  assert.throws(() => parseCommand(['mcp', '--tool-mode', 'other']), /--tool-mode/);
  assert.throws(() => parseCommand(['mcp', '--host-only', '--tool-mode', 'direct']), /--host-only/);
  assert.throws(() => parseCommand(['mcp', '--transport', 'unknown']), /--transport/);
  assert.throws(() => parseCommand(['mcp', '--port', '8788']), /--transport http/);
  assert.throws(() => parseCommand(['mcp', '--transport', 'http', '--port', '65536']), /--port/);
  assert.throws(() => parseCommand(['mcp', '--transport', 'http', '--host-only']), /--host-only/);
  const http = (...args) => parseCommand(['mcp', '--transport', 'http', ...args]).input;
  assert.equal(http('--bind', '0.0.0.0').bindAddress, '0.0.0.0');
  assert.equal(http('--bind-address', '::1').bindAddress, '::1');
  assert.throws(() => http('--bind', 'example.com'), /IPv4 or IPv6/);
  assert.throws(() => http('--bind', '127.0.0.1:9000'), /IPv4 or IPv6/);
  assert.throws(() => http('--tls-key', 'key.pem'), /together/);
  assert.throws(() => http('--tls-cert', 'cert.pem'), /together/);
  assert.throws(() => parseCommand(['mcp', '--bind', '0.0.0.0']), /--transport http/);
  for (const tool of tools) assert.match(parseCommand([tool.name, '--help']).help, new RegExp(tool.name));
});

test('create, update and restore preserve the browser port, including zero to disable it', () => {
  for (const command of ['create', 'update', 'restore']) {
    assert.match(parseCommand([command, '--help']).help, /--web-port/);
    for (const webPort of [0, 65535]) {
      const input = { name: 'dev', ...(command === 'restore' ? { label: 'copy' } : {}), webPort };
      const parsed = parseCommand(commandArgs(command, input));
      assert.deepEqual(parsed.input, input);
      assert.deepEqual(parsed.guestArgs, ['--web-port', String(webPort)]);
    }
  }
  assert.throws(() => parseCommand(['create', 'dev', '--web-port', '65536']), /--web-port/);
});

test('HTTP, MCP and CLI manage the same registry', async t => {
  const root = await mkdtemp(join(tmpdir(), 'virland-api-'));
  const previous = process.env.VIRLAND_STATE_DIR;
  process.env.VIRLAND_STATE_DIR = root;
  t.after(async () => {
    if (previous === undefined) delete process.env.VIRLAND_STATE_DIR;
    else process.env.VIRLAND_STATE_DIR = previous;
    await rm(root, { recursive: true, force: true });
  });
  await assert.rejects(serveHttp(0, ''), /TOKEN/);
  const server = await serveHttp(0, 'test');
  t.after(() => server.close());
  const url = 'http://127.0.0.1:' + server.address().port + '/v1';
  const headers = { authorization: 'Bearer test', 'content-type': 'application/json' };
  const post = (name, input) => fetch(url + '/' + name, { method: 'POST', headers, body: JSON.stringify(input) });
  assert.equal((await fetch(url)).status, 401);
  const discovery = await (await fetch(url, { headers })).json();
  assert.deepEqual(discovery.tools, tools);
  assert.equal((await post('http', {})).status, 404);
  assert.equal((await post('exec', { name: 'dev', argv: ['sh'], tty: true })).status, 400);
  assert.equal((await post('create', { name: 'dev', cpus: '2' })).status, 400);
  assert.equal((await post('create', { name: 'dev', cpus: 2, minimal: true })).status, 200);

  const client = new Client({ name: 'test', version: '1' });
  await client.connect(new StdioClientTransport({ command: process.execPath, args: [cli, 'mcp', '--host-only'], env: { VIRLAND_STATE_DIR: root } }));
  t.after(() => client.close());
  assert.deepEqual((await client.listTools()).tools, discovery.tools);
  const call = (name, args) => client.callTool({ name, arguments: args });
  assert.equal((await call('inspect', { name: 'dev' })).structuredContent.result.runtime, 'clever-wasm');
  assert.equal((await call('inspect', { name: '../dev' })).isError, true);
  assert.equal((await call('inspect', { name: 'missing' })).isError, true);
  const resources = (await call('host_resources', {})).structuredContent.result;
  assert.ok(resources.cpu.capacityCores > 0);
  assert.ok(resources.memory.availableMiB <= resources.memory.capacityMiB);
  assert.ok(resources.stateDisk.availableMiB <= resources.stateDisk.totalMiB);
  assert.equal(resources.runningGuests.count, 0);
  assert.equal((await post('host_resources', { name: 'dev' })).status, 400);
  const response = await (await post('host_resources', {})).json();
  assert.equal(response.result.stateDisk.totalMiB, resources.stateDisk.totalMiB);
  const inspected = await call('inspect', { name: 'dev' });
  assert.equal(inspected.structuredContent.result.cpus, 2);
  const { stdout } = await promisify(execFile)(process.execPath, [cli, 'list', '--json']);
  assert.deepEqual(JSON.parse(stdout), [inspected.structuredContent.result]);
  assert.deepEqual((await (await post('list', {})).json()).result, JSON.parse(stdout));

  assert.equal((await post('create', { name: 'web', webPort: -1 })).status, 400);
  assert.equal((await post('create', { name: 'web', webPort: 18910 })).status, 200);
  const web = await call('inspect', { name: 'web' });
  assert.equal(web.structuredContent.result.web, 'http://127.0.0.1:18910/desktop');
  assert.ok(!(await call('update', { name: 'web', webPort: 0 })).isError);
  assert.equal((await (await post('inspect', { name: 'web' })).json()).result.web, null);
});

test('resource limits respect CPU affinity, fractional quotas and parent memory pressure', () => {
  assert.deepEqual(limits(4, 100, 80, []), { cores: 4, capacity: 100, available: 80 });
  assert.deepEqual(limits(4, 100, 80, [
    { cpu: '50000 100000', max: '60', current: '20' },
    { cpu: 'max 100000', max: '90', current: '85' },
  ]), { cores: 0.5, capacity: 60, available: 5 });
  assert.deepEqual(limits(2, 100, 80, [
    { cpu: '400000 100000', max: '30', current: '32' },
  ]), { cores: 2, capacity: 30, available: 0 });
});
