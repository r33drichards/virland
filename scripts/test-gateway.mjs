// Run against a checkout or the unpacked release, including its pinned gateway.
import assert from 'node:assert/strict';
import { once } from 'node:events';
import { mkdir, mkdtemp, readdir, rm, writeFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import { createRequire } from 'node:module';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { test } from 'node:test';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { controlSocket, listenControl } from '../guest/unkernel/control.mjs';

const cli = process.env.VIRLAND_CLI || fileURLToPath(new URL('./virland', import.meta.url));
const runtime = process.env.VIRLAND_CLI
  ? join(dirname(cli), '../lib/virland')
  : fileURLToPath(new URL('../guest/unkernel/', import.meta.url));
const require = createRequire(join(runtime, 'package.json'));
const { Client } = require('@modelcontextprotocol/sdk/client/index.js');
const { StdioClientTransport } = require('@modelcontextprotocol/sdk/client/stdio.js');
const extension = 'io.modelcontextprotocol/tasks';

async function guest(t, root, name, minimal = false) {
  const state = { phase: 'waiting', ready: false, requests: [], tasks: true };
  const server = createServer(async (req, res) => {
    state.requests.push(req.method);
    assert.equal(req.headers.authorization, undefined);
    if (!state.ready) return res.writeHead(503).end();
    if (req.method !== 'POST') return res.writeHead(405, { Allow: 'POST' }).end();
    let body = '';
    for await (const chunk of req) body += chunk;
    const { method, id, params } = JSON.parse(body);
    if (id === undefined) return res.writeHead(202).end();
    const task = {
      taskId: 'same-id', status: 'working', createdAt: '2025-11-25T10:00:00Z',
      lastUpdatedAt: '2025-11-25T10:00:00Z', ttlMs: 60000,
    };
    let result;
    if (method === 'initialize') {
      assert.equal(Boolean(params.capabilities.extensions?.[extension]), state.tasks);
      result = {
        protocolVersion: params.protocolVersion, serverInfo: { name, version: '1' },
        capabilities: { tools: {}, extensions: state.tasks ? { [extension]: {} } : undefined },
      };
      res.setHeader('Mcp-Session-Id', name);
    } else {
      assert.equal(req.headers['mcp-session-id'], name);
      if (method === 'tools/list') {
        result = { tools: [{ name: 'run_js', inputSchema: { type: 'object' } }] };
      } else if (method === 'tools/call') {
        assert.equal(params.name, 'run_js');
        result = { resultType: 'task', ...task };
      } else {
        assert.equal(params.taskId, task.taskId);
        result = { ...task, status: method === 'tasks/cancel' ? 'cancelled' : 'completed' };
        if (method === 'tasks/get') result.result = { content: [{ type: 'text', text: name }] };
      }
    }
    res.writeHead(200, { 'content-type': 'application/json' }).end(JSON.stringify({ jsonrpc: '2.0', id, result }));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  t.after(() => { server.close(); server.closeAllConnections(); });
  const directory = join(root, 'instances', name);
  await mkdir(directory, { recursive: true });
  await writeFile(join(directory, 'config.json'), JSON.stringify({ mcpPort: server.address().port, minimal }));
  t.after(await listenControl(join(directory, controlSocket), async (_, { send }) => {
    if (state.phase === 'disconnected') return;
    await send({ type: 'status', phase: state.phase });
  }));
  return state;
}

test('a client without task support sees guests already running at startup', { timeout: 30_000 }, async t => {
  const root = await mkdtemp(join(tmpdir(), 'vg-'));
  const vm = await guest(t, root, 'work');
  vm.phase = 'running';
  vm.ready = true;
  vm.tasks = false;
  const client = new Client({ name: 'virland-test', version: '1' });
  t.after(async () => {
    await client.close();
    await rm(root, { recursive: true, force: true });
  });
  await client.connect(new StdioClientTransport({
    command: cli, args: ['mcp'], env: { ...process.env, VIRLAND_STATE_DIR: root },
  }));
  const names = (await client.listTools()).tools.map(tool => tool.name);
  assert.ok(names.includes('work_run_js') && names.includes('host_resources'));
  assert.equal(client.getServerCapabilities().extensions?.[extension], undefined);
});

test('one stdio session follows guest membership and preserves MCP-JS task IDs', { timeout: 60_000 }, async t => {
  const root = await mkdtemp(join(tmpdir(), 'vg-'));
  const tmp = join(root, 'tmp');
  await mkdir(tmp);
  const a = await guest(t, root, 'virland');
  const b = await guest(t, root, 'beta');
  const minimal = await guest(t, root, 'tiny', true);
  minimal.phase = 'running';
  const transport = new StdioClientTransport({
    command: cli, args: ['mcp'],
    env: { ...process.env, VIRLAND_STATE_DIR: root, TMPDIR: tmp },
  });
  t.after(async () => {
    await transport.close();
    await rm(root, { recursive: true, force: true });
  });
  const replies = new Map();
  let counter = 0;
  let changes = 0;
  transport.onmessage = message => {
    if (message.method === 'notifications/tools/list_changed') changes++;
    else replies.get(message.id)?.(message);
  };
  await transport.start();
  async function rpc(method, params = {}) {
    const id = ++counter;
    const response = new Promise(resolve => replies.set(id, resolve));
    await transport.send({ jsonrpc: '2.0', method, params, id });
    const { result, error } = await response;
    replies.delete(id);
    assert.ifError(error);
    return result;
  }
  const init = await rpc('initialize', {
    clientInfo: { name: 'virland-test', version: '1' }, protocolVersion: '2025-11-25',
    capabilities: { extensions: { [extension]: {} } },
  });
  assert.equal(init.capabilities.tools.listChanged, true);
  assert.ok(init.capabilities.extensions[extension]);
  await transport.send({ jsonrpc: '2.0', method: 'notifications/initialized' });
  const names = async () => (await rpc('tools/list')).tools.map(tool => tool.name).sort();
  const before = await names();
  assert.ok(before.includes('create') && before.includes('host_resources'));
  const call = name => rpc('tools/call', { name, arguments: {} });
  assert.ok((await call('host_resources')).structuredContent.result.cpu.capacityCores > 0);
  async function change(apply, expected) {
    const previous = changes;
    apply();
    for (let i = 0; i < 120 && previous === changes; i++) await delay(100);
    assert.ok(changes > previous, 'missing tools/list_changed');
    assert.deepEqual(await names(), [...before, ...expected].sort());
  }
  a.phase = 'running';
  for (let i = 0; i < 60 && !a.requests.length; i++) await delay(100);
  assert.equal(a.requests[0], 'HEAD');
  assert.deepEqual(await names(), before);
  assert.deepEqual(b.requests, []);
  assert.deepEqual(minimal.requests, []);
  await change(() => { a.ready = true; }, ['virland_run_js']);
  const first = await call('virland_run_js');
  assert.equal(first.taskId, 'virland+same-id');
  await change(() => { b.phase = 'running'; b.ready = true; }, ['virland_run_js', 'beta_run_js']);
  const second = await call('beta_run_js');
  assert.equal(second.taskId, 'beta+same-id');
  assert.equal((await rpc('tasks/get', { taskId: first.taskId })).result.content[0].text, 'virland');
  await change(() => { a.phase = 'disconnected'; }, ['beta_run_js']);
  assert.equal((await call('host_resources')).isError, true);
  await change(() => { a.phase = 'running'; }, ['virland_run_js', 'beta_run_js']);
  await change(() => { a.phase = 'sleeping'; }, ['beta_run_js']);
  assert.equal((await rpc('tasks/cancel', { taskId: second.taskId })).status, 'cancelled');
  await change(() => { b.phase = 'stopped'; }, []);
  assert.equal((await call('list')).structuredContent.result.length, 3);
  await transport.close();
  assert.deepEqual((await readdir(tmp)).filter(name => name.startsWith('virland-mcp-')), []);
});
