// Run against a checkout or the unpacked release, including its pinned gateway.
import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { randomBytes } from 'node:crypto';
import { once } from 'node:events';
import { mkdir, mkdtemp, readdir, readFile, rm, writeFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import { request as httpsRequest } from 'node:https';
import { createRequire } from 'node:module';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { test } from 'node:test';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';
import { controlSocket, listenControl } from '../guest/unkernel/control.mjs';
import { guestGatewayConfig } from '../guest/unkernel/computer-use/mcp-gateway.mjs';

const cli = process.env.VIRLAND_CLI || fileURLToPath(new URL('./virland', import.meta.url));
const runtime = process.env.VIRLAND_CLI
  ? join(dirname(cli), '../lib/virland')
  : fileURLToPath(new URL('../guest/unkernel/', import.meta.url));
const require = createRequire(join(runtime, 'package.json'));
const { Client } = require('@modelcontextprotocol/sdk/client/index.js');
const { StdioClientTransport } = require('@modelcontextprotocol/sdk/client/stdio.js');
const { StreamableHTTPClientTransport } = require('@modelcontextprotocol/sdk/client/streamableHttp.js');
const extension = 'io.modelcontextprotocol/tasks';
const execute = promisify(execFile);

test('MCP HTTP requires its own bearer token', async t => {
  const root = await mkdtemp(join(tmpdir(), 'vg-'));
  t.after(() => rm(root, { recursive: true, force: true }));
  for (const token of [undefined, ' ', 'Bearer invalid']) {
    const env = { ...process.env, VIRLAND_STATE_DIR: root, VIRLAND_HTTP_TOKEN: 'rest', VIRLAND_MCP_TOKEN: token };
    await assert.rejects(execute(cli, ['mcp', '--transport', 'http'], { env, timeout: 5000 }), /VIRLAND_MCP_TOKEN/);
  }
});

async function startHttp(t, env, { bind, cert, key, toolMode } = {}) {
  const address = bind ?? '127.0.0.1';
  const probe = createServer();
  probe.listen(0, address);
  await once(probe, 'listening');
  const { port } = probe.address();
  await new Promise(resolve => probe.close(resolve));
  const url = new URL(`${cert ? 'https' : 'http'}://${address}:${port}/mcp`);
  const token = randomBytes(32).toString('base64url');
  const args = ['mcp', '--transport', 'http', '--port', String(port)];
  if (bind) args.push('--bind', bind);
  if (cert) args.push('--tls-cert', cert, '--tls-key', key);
  if (toolMode) args.push('--tool-mode', toolMode);
  const server = spawn(cli, args, {
    env: { ...env, VIRLAND_MCP_TOKEN: token }, stdio: ['ignore', 'ignore', 'pipe'],
  });
  const exited = once(server, 'exit');
  let log = '';
  server.stderr.on('data', chunk => { log += chunk; });
  async function stop() {
    if (server.exitCode === null) server.kill();
    assert.equal((await exited)[0], 0);
    assert.ok(!log.includes(token));
  }
  t.after(stop);
  for (let i = 0; i < 200 && !log.includes(`listening at ${url}`) && server.exitCode === null; i++) await delay(100);
  assert.ok(log.includes(`listening at ${url}`), 'MCP HTTP listener failed to start');
  const authorization = 'Bearer ' + token;
  const transport = new StreamableHTTPClientTransport(url, {
    requestInit: { headers: { authorization, origin: url.origin } },
  });
  async function checkAuth() {
    const session = transport.sessionId ? { 'mcp-session-id': transport.sessionId } : {};
    for (const [method, extra, status] of [
      ['POST', {}, 401],
      ['POST', { authorization: 'Basic ' + token }, 401],
      ['GET', { authorization: 'Bearer invalid' }, 401],
      ['DELETE', {}, 401],
      ['POST', { authorization, origin: 'https://other.example' }, 403],
    ]) {
      const response = await fetch(url, {
        method, headers: { ...session, ...extra }, signal: AbortSignal.timeout(3000),
      });
      await response.body?.cancel();
      assert.equal(response.status, status);
      if (status === 401) assert.match(response.headers.get('www-authenticate'), /^Bearer /);
    }
    const dir = (await readdir(env.TMPDIR)).find(name => name.startsWith('virland-mcp-'));
    const config = await readFile(join(env.TMPDIR, dir, 'config.yaml'), 'utf8');
    assert.ok(!config.includes(token));
  }
  return { transport, checkAuth, stop, url, authorization };
}

test('HTTPS authenticates clients on the selected interface and checks Origin', async t => {
  const root = await mkdtemp(join(tmpdir(), 'vg-'));
  t.after(() => rm(root, { recursive: true, force: true }));
  // Linux routes 127/8 to loopback. Use an alternate address to exercise
  // the remote host policy without exposing a test server to the network.
  const bind = process.platform === 'linux' ? '127.0.0.2' : '127.0.0.1';
  const cert = join(root, 'test.pem');
  const key = join(root, 'test.key');
  const config = join(root, 'openssl.cnf');
  await writeFile(config, `[req]
distinguished_name = dn
prompt = no
x509_extensions = extensions
[dn]
CN = virland-test
[extensions]
subjectAltName = IP:${bind}
`);
  await execute('openssl', ['req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
    '-config', config, '-keyout', key, '-out', cert]);
  const env = { ...process.env, VIRLAND_STATE_DIR: root, TMPDIR: root };
  const { url, authorization, stop } = await startHttp(t, env, { bind, cert, key });
  const ca = await readFile(cert);
  async function initialize(headers) {
    const req = httpsRequest(url, {
      method: 'POST', ca, signal: AbortSignal.timeout(5000),
      headers: { accept: 'application/json, text/event-stream', 'content-type': 'application/json', ...headers },
    });
    req.end(JSON.stringify({
      jsonrpc: '2.0', id: 1, method: 'initialize',
      params: { protocolVersion: '2025-11-25', clientInfo: { name: 'test', version: '1' }, capabilities: {} },
    }));
    const [response] = await once(req, 'response');
    response.resume();
    return response;
  }
  assert.equal((await initialize({})).statusCode, 401);
  assert.equal((await initialize({ authorization, origin: 'https://other.example' })).statusCode, 403);
  const accepted = await initialize({ authorization, origin: url.origin });
  assert.equal(accepted.statusCode, 200);
  assert.ok(accepted.headers['mcp-session-id']);
  await stop();
});

async function guest(t, root, name, minimal = false) {
  const state = { phase: 'waiting', ready: false, requests: [], tasks: true };
  const server = createServer(async (req, res) => {
    state.requests.push(req.method);
    assert.equal(req.headers.authorization, undefined);
    assert.equal(req.headers.origin, undefined);
    assert.equal(req.headers.host, `127.0.0.1:${server.address().port}`);
    if (req.url !== '/mcp') return res.writeHead(404).end();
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
  state.port = server.address().port;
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

// Real guest Agentgateway + real stdio workers, behind the real host gateway.
// The HTTP fixture is the separate code endpoint; it must never execute a call
// made in direct mode. Identical worker tool names exercise both namespaces.
async function directGuest(t, root, name) {
  const code = await guest(t, root, name);
  code.tasks = false;
  code.ready = true;
  const directory = join(root, 'instances', name);
  const workers = {};
  for (const server of ['browser', 'exec']) {
    const path = join(directory, server);
    await writeFile(path, `#!${process.execPath}
import { createInterface } from 'node:readline';
const server = ${JSON.stringify(server)};
for await (const line of createInterface({ input: process.stdin })) {
  const { id, method, params } = JSON.parse(line);
  if (id === undefined) continue;
  let result;
  if (method === 'initialize') result = {
    protocolVersion: params.protocolVersion, serverInfo: { name: server, version: '1' }, capabilities: { tools: {} },
  };
  else if (method === 'tools/list') result = { tools: [{
    name: 'echo', description: server + ' echo',
    inputSchema: { type: 'object', properties: { value: { type: 'string' }, fail: { type: 'boolean' } }, required: ['value'] },
    outputSchema: { type: 'object', properties: { server: { type: 'string' }, arguments: { type: 'object' } }, required: ['server', 'arguments'] },
    annotations: { readOnlyHint: true },
  }] };
  else if (method === 'tools/call' && params.name === 'echo') result = {
    isError: Boolean(params.arguments.fail), structuredContent: { server, arguments: params.arguments },
    content: [{ type: 'text', text: JSON.stringify(params.arguments) }, { type: 'image', data: 'aW1hZ2U=', mimeType: 'image/png' }],
  };
  else { console.log(JSON.stringify({ jsonrpc: '2.0', id, error: { code: -32601, message: 'Unknown method or tool' } })); continue; }
  console.log(JSON.stringify({ jsonrpc: '2.0', id, result }));
}
`, { mode: 0o700 });
    workers[server] = path;
  }
  const probe = createServer();
  probe.listen(0, '127.0.0.1');
  await once(probe, 'listening');
  const port = probe.address().port;
  await new Promise(resolve => probe.close(resolve));
  const config = guestGatewayConfig({ port, codePort: code.port,
    servers: Object.entries(workers).map(([name, command]) => ({ name, command, transport: 'stdio' })), rootless: true });
  const path = join(directory, 'gateway.json');
  await writeFile(path, JSON.stringify(config));
  await writeFile(join(directory, 'config.json'), JSON.stringify({ mcpPort: port }));
  const executable = process.env.VIRLAND_AGENTGATEWAY || (process.env.VIRLAND_CLI
    ? join(dirname(cli), '../lib/agentgateway')
    : fileURLToPath(new URL('../build/agentgateway/agentgateway', import.meta.url)));
  const process_ = spawn(executable, ['-f', path], {
    env: { ...process.env, ADMIN_ADDR: 'off', STATS_ADDR: 'off', READINESS_ADDR: 'off' },
    stdio: ['ignore', 'ignore', 'pipe'],
  });
  let log = '';
  process_.stderr.on('data', data => { log += data; });
  const exited = once(process_, 'exit');
  t.after(async () => { process_.kill(); await exited; });
  const url = `http://127.0.0.1:${port}/mcp`;
  let ready = false, readiness;
  for (let i = 0; i < 100 && process_.exitCode === null; i++) {
    const response = await fetch(new URL('/direct/mcp', url), { method: 'HEAD' }).catch(() => undefined);
    readiness = { status: response?.status, allow: response?.headers.get('allow') };
    if (response?.ok || response?.status === 405) { ready = true; break; }
    await delay(100);
  }
  assert.ok(ready, log + JSON.stringify(readiness));
  return { code, url };
}

for (const mode of ['stdio', 'http']) {
  test(`direct ${mode} mode dispatches downstream tools without run_js and follows guest membership`, { timeout: 60_000 }, async t => {
    const root = await mkdtemp(join(tmpdir(), 'vg-'));
    const env = { ...process.env, VIRLAND_STATE_DIR: root, TMPDIR: root };
    const first = await directGuest(t, root, 'work');
    const second = await directGuest(t, root, 'other');
    const old = await guest(t, root, 'old');
    // The old HTTP fixture accepts only /mcp, not the new direct endpoint.
    old.phase = 'running';
    old.ready = true;
    const http = mode === 'http' ? await startHttp(t, env, { toolMode: 'direct' }) : undefined;
    const transport = http?.transport ?? new StdioClientTransport({ command: cli, args: ['mcp', '--tool-mode', 'direct'], env });
    const client = new Client({ name: 'direct-test', version: '1' });
    t.after(async () => { await client.close(); await rm(root, { recursive: true, force: true }); });
    let changes = 0;
    client.setNotificationHandler(require('@modelcontextprotocol/sdk/types.js').ToolListChangedNotificationSchema, () => { changes++; });
    await client.connect(transport);
    const hostPrefix = http ? 'virland.host_' : '';
    const before = (await client.listTools()).tools.map(tool => tool.name).sort();
    assert.ok(before.includes(hostPrefix + 'host_resources'));
    async function membership(change, guests) {
      const previous = changes;
      change();
      for (let i = 0; i < 120 && changes === previous; i++) await delay(100);
      assert.ok(changes > previous, 'missing direct tools/list_changed');
      const tools = (await client.listTools()).tools;
      assert.deepEqual(tools.map(tool => tool.name).sort(), [...before,
        ...guests.flatMap(name => [name + '_browser_echo', name + '_exec_echo'])].sort());
      return tools;
    }
    const tools = await membership(() => { first.code.phase = 'running'; }, ['work']);
    const tool = tools.find(tool => tool.name === 'work_browser_echo');
    assert.equal(tool.inputSchema.properties.value.type, 'string');
    assert.deepEqual(tool.inputSchema.required, ['value']);
    assert.equal(tool.outputSchema.properties.server.type, 'string');
    assert.equal(tool.annotations.readOnlyHint, true);
    await membership(() => { second.code.phase = 'running'; }, ['work', 'other']);
    for (const name of ['work', 'other']) for (const server of ['browser', 'exec']) {
      const arguments_ = { value: 'literal "quotes", $variables and Unicode: λ' };
      const result = await client.callTool({ name: name + '_' + server + '_echo', arguments: arguments_ });
      assert.deepEqual(result.structuredContent, { server, arguments: arguments_ });
      assert.deepEqual(result.content, [
        { type: 'text', text: JSON.stringify(arguments_) },
        { type: 'image', data: 'aW1hZ2U=', mimeType: 'image/png' },
      ]);
      assert.equal(result.isError, false);
    }
    assert.equal((await client.callTool({ name: 'work_exec_echo', arguments: { value: 'failure', fail: true } })).isError, true);
    // No discovery or execution in direct mode should contact the code backend.
    assert.deepEqual(first.code.requests, []);
    assert.deepEqual(second.code.requests, []);
    await http?.checkAuth();
    await membership(() => { first.code.phase = 'sleeping'; }, ['other']);
    await membership(() => { first.code.phase = 'running'; }, ['work', 'other']);
    await membership(() => { second.code.phase = 'stopped'; }, ['work']);
    assert.deepEqual(old.requests, ['HEAD'], 'legacy guests must not be kept awake by repeated probes');
    // The code endpoint remains usable by another client at the same time.
    const codeClient = new Client({ name: 'code-test', version: '1' });
    try {
      await codeClient.connect(new StreamableHTTPClientTransport(new URL(first.url)));
      assert.deepEqual((await codeClient.listTools()).tools.map(tool => tool.name), ['run_js']);
    } finally { await codeClient.close(); }
    if (http) await transport.terminateSession();
    await client.close();
    await http?.stop();
  });
}

test('code tasks remain routable through the guest and host gateways', { timeout: 30_000 }, async t => {
  const root = await mkdtemp(join(tmpdir(), 'vg-'));
  const { code } = await directGuest(t, root, 'work');
  code.phase = 'running';
  code.tasks = true;
  const transport = new StdioClientTransport({ command: cli, args: ['mcp'],
    env: { ...process.env, VIRLAND_STATE_DIR: root } });
  t.after(async () => { await transport.close(); await rm(root, { recursive: true, force: true }); });
  const replies = new Map();
  let seq = 0;
  transport.onmessage = message => replies.get(message.id)?.(message);
  await transport.start();
  async function rpc(method, params = {}) {
    const id = ++seq;
    const reply = new Promise(resolve => replies.set(id, resolve));
    await transport.send({ jsonrpc: '2.0', id, method, params });
    const { result, error } = await reply;
    replies.delete(id);
    assert.ifError(error);
    return result;
  }
  const init = await rpc('initialize', {
    clientInfo: { name: 'nested-task-test', version: '1' }, protocolVersion: '2025-11-25',
    capabilities: { extensions: { [extension]: {} } },
  });
  assert.ok(init.capabilities.extensions[extension]);
  await transport.send({ jsonrpc: '2.0', method: 'notifications/initialized' });
  const listed = (await rpc('tools/list')).tools.map(tool => tool.name);
  assert.ok(listed.includes('work_run_js'));
  assert.ok(!listed.some(name => name.includes('_echo')));
  const task = await rpc('tools/call', { name: 'work_run_js', arguments: {} });
  assert.ok(task.taskId);
  assert.equal((await rpc('tasks/get', { taskId: task.taskId })).result.content[0].text, 'work');
  assert.equal((await rpc('tasks/cancel', { taskId: task.taskId })).status, 'cancelled');
});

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

for (const mode of ['stdio', 'http']) {
  test(`one ${mode} session follows guest membership and preserves MCP-JS task IDs`, { timeout: 60_000 },
    t => exerciseSession(t, mode));
}

async function exerciseSession(t, mode) {
  const root = await mkdtemp(join(tmpdir(), 'vg-'));
  const tmp = join(root, 'tmp');
  await mkdir(tmp);
  const a = await guest(t, root, 'virland');
  const b = await guest(t, root, 'beta');
  const minimal = await guest(t, root, 'tiny', true);
  minimal.phase = 'running';
  const env = { ...process.env, VIRLAND_STATE_DIR: root, TMPDIR: tmp };
  const http = mode === 'http' ? await startHttp(t, env) : undefined;
  const transport = http?.transport ?? new StdioClientTransport({ command: cli, args: ['mcp'], env });
  const host = http ? 'virland.host_' : '';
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
  await http?.checkAuth();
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
  const session = transport.sessionId;
  if (http) {
    assert.ok(session);
    transport.setProtocolVersion(init.protocolVersion);
  }
  await transport.send({ jsonrpc: '2.0', method: 'notifications/initialized' });
  const names = async () => (await rpc('tools/list')).tools.map(tool => tool.name).sort();
  const before = await names();
  assert.ok(before.includes(host + 'create') && before.includes(host + 'host_resources'));
  const call = name => rpc('tools/call', { name, arguments: {} });
  assert.ok((await call(host + 'host_resources')).structuredContent.result.cpu.capacityCores > 0);
  async function change(apply, expected) {
    const previous = changes;
    apply();
    for (let i = 0; i < 120 && previous === changes; i++) await delay(100);
    assert.ok(changes > previous, 'missing tools/list_changed');
    assert.equal(transport.sessionId, session);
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
  await http?.checkAuth();
  assert.equal((await rpc('tasks/get', { taskId: first.taskId })).result.content[0].text, 'virland');
  await change(() => { a.phase = 'disconnected'; }, ['beta_run_js']);
  assert.equal((await call(host + 'host_resources')).isError, true);
  await change(() => { a.phase = 'running'; }, ['virland_run_js', 'beta_run_js']);
  await change(() => { a.phase = 'sleeping'; }, ['beta_run_js']);
  assert.equal((await rpc('tasks/cancel', { taskId: second.taskId })).status, 'cancelled');
  await change(() => { b.phase = 'stopped'; }, []);
  assert.equal((await call(host + 'list')).structuredContent.result.length, 3);
  if (http) await transport.terminateSession();
  await transport.close();
  await http?.stop();
  assert.deepEqual((await readdir(tmp)).filter(name => name.startsWith('virland-mcp-')), []);
}
