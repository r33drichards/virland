import { spawn } from 'node:child_process';
import { createHash, randomBytes } from 'node:crypto';
import { once } from 'node:events';
import { access, constants, mkdtemp, rename, rm, writeFile } from 'node:fs/promises';
import { get } from 'node:http';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { StreamableHTTPClientTransport } from '@modelcontextprotocol/sdk/client/streamableHttp.js';
import { StdioServerTransport } from '@modelcontextprotocol/sdk/server/stdio.js';
import { namePattern, tools } from './idl.mjs';

// A period cannot occur in a VM name. Stdio strips this prefix for compatibility.
const host = 'virland.host';
const prefix = host + '_';
const hostTools = new Set(tools.map(tool => tool.name));
const loopback = '127.0.0.1';
const cli = fileURLToPath(new URL('./cli.mjs', import.meta.url));

async function localPort(requested = 0) {
  const probe = createServer();
  probe.listen(requested, loopback);
  await once(probe, 'listening');
  const { port } = probe.address();
  await new Promise(resolve => probe.close(resolve));
  return port;
}

// The supervisor can be running before MCP-JS is ready. Probe only new
// targets so discovery neither boots sleeping VMs nor resets their idle timers.
async function ready(port, signal) {
  try {
    const response = await fetch(`http://${loopback}:${port}/mcp`, {
      method: 'HEAD', redirect: 'error',
      signal: AbortSignal.any([signal, AbortSignal.timeout(1500)]),
    });
    return response.ok || (response.status === 405 && response.headers.get('allow')?.includes('POST'));
  } catch {
    return false;
  }
}

async function guestTargets(instances, active, port, signal) {
  const targets = await Promise.all(instances.map(async vm => {
    if (vm.state !== 'running' || vm.minimal) return;
    const { name, mcpPort } = vm;
    if (!namePattern.test(name) || !Number.isInteger(mcpPort) || mcpPort < 1 || mcpPort > 65535 ||
        mcpPort === port || vm.mcp !== `http://${loopback}:${mcpPort}/mcp`) return;
    if (active.get(name) !== mcpPort && !await ready(mcpPort, signal)) return;
    return [name, mcpPort];
  }));
  return new Map(targets.filter(Boolean));
}

function configuration(port, token) {
  const keyHash = 'sha256:' + createHash('sha256').update(token).digest('hex');
  return {
    config: {
      session: { key: randomBytes(32).toString('hex') },
      mcp: { dynamicTargets: true, sessionTasks: true, sessionTtl: '24h' },
    },
    gateways: {
      local: {
        bindAddress: loopback, port,
        // Route authentication can reject a request before route response filters run.
        transformations: {
          response: { set: { 'www-authenticate': `response.code == 401 ? 'Bearer realm="virland"' : null` } },
        },
      },
    },
    mcp: {
      gateways: ['local'],
      prefixMode: 'always',
      dnsRebindingProtection: true,
      // A VM may close its event stream before it leaves the registry.
      failureMode: 'failOpen',
      policies: {
        timeout: { requestTimeout: '5m', backendRequestTimeout: '5m' },
        apiKey: { mode: 'strict', keys: [{ keyHash }] },
        requestHeaderModifier: { remove: ['authorization'] },
      },
      targets: [],
    },
  };
}

async function configure(file, config, guests) {
  config.mcp.targets = [
    { name: host, stdio: { cmd: process.execPath, args: [cli, 'mcp', '--host-only'] } },
    ...Array.from(guests, ([name, port]) => ({ name, mcp: { host: loopback, port, path: '/mcp' } })),
  ];
  // Agentgateway expands environment variables before parsing the file.
  const contents = JSON.stringify(config).replaceAll('$', '\\u0024');
  await writeFile(file + '.tmp', contents, { mode: 0o600 });
  await rename(file + '.tmp', file);
}

async function waitForGateway(socketPath, signal) {
  const deadline = Date.now() + 15_000;
  while (Date.now() < deadline) {
    signal.throwIfAborted();
    const ready = await new Promise(resolve => {
      const req = get({
        socketPath, path: '/healthz/ready',
        signal: AbortSignal.any([signal, AbortSignal.timeout(500)]),
      }, response => {
        response.resume();
        resolve(response.statusCode === 200);
      });
      req.on('error', () => resolve(false));
    });
    if (ready) return;
    await delay(50, undefined, { signal });
  }
  throw new Error('Timed out waiting for the local MCP gateway');
}

// Use transports directly. The agent owns initialization, negotiated
// extensions, request IDs and cancellation. Never replay a tools/call.
async function bridge(stdio, http, signal) {
  const pending = new Map();
  const report = error => { if (!signal.aborted) console.error('virland mcp:', error.message); };
  stdio.onerror = report;
  http.onerror = report;
  http.onmessage = message => {
    if ('id' in message && !('method' in message)) {
      const method = pending.get(message.id);
      pending.delete(message.id);
      if (method === 'initialize' && message.result?.protocolVersion) {
        http.setProtocolVersion(message.result.protocolVersion);
      }
      if (method === 'tools/list' && message.result?.tools) {
        for (const tool of message.result.tools) {
          if (tool.name.startsWith(prefix)) tool.name = tool.name.slice(prefix.length);
        }
      }
    }
    stdio.send(message).catch(report);
  };
  stdio.onmessage = message => {
    const request = 'id' in message && 'method' in message;
    if (request) pending.set(message.id, message.method);
    if (message.method === 'tools/call' && hostTools.has(message.params?.name)) {
      message.params.name = prefix + message.params.name;
    }
    http.send(message).catch(error => {
      if (request && pending.delete(message.id)) {
        stdio.send({ jsonrpc: '2.0', id: message.id, error: { code: -32000, message: error.message } }).catch(report);
      }
    });
  };
  await http.start();
  await stdio.start();
}

export async function serveGateway(executable, cwd, instances, listener) {
  if (listener && (!listener.token || !/^[A-Za-z0-9._~+/-]+=*$/.test(listener.token))) {
    throw new Error('Set VIRLAND_MCP_TOKEN to a valid bearer token for --transport http');
  }
  try {
    await access(executable, constants.X_OK);
  } catch {
    throw new Error('Agentgateway is missing. Run scripts/prepare-agentgateway.sh in a checkout, or use mcp --host-only.');
  }
  const port = await localPort(listener?.port);
  const url = new URL(`http://${loopback}:${port}/mcp`);
  const token = listener?.token ?? randomBytes(32).toString('hex');
  const config = configuration(port, token);
  const directory = await mkdtemp(join(tmpdir(), 'virland-mcp-'));
  const file = join(directory, 'config.yaml');
  const readiness = join(directory, 'ready.sock');
  const controller = new AbortController();
  const { signal } = controller;
  const stop = () => controller.abort();
  let stdio, http;
  let child, exited;
  process.once('SIGINT', stop);
  process.once('SIGTERM', stop);
  try {
    let active = await guestTargets(await instances(), new Map(), port, signal);
    await configure(file, config, active);
    const env = {
      RUST_LOG: 'warn', ...process.env,
      ADMIN_ADDR: 'off', STATS_ADDR: 'off', READINESS_ADDR: 'unix:' + readiness,
    };
    delete env.VIRLAND_HTTP_TOKEN;
    child = spawn(executable, ['-f', file], { cwd, env, stdio: ['ignore', 2, 2] });
    exited = new Promise(resolve => {
      child.once('error', error => { controller.abort(error); resolve(); });
      child.once('exit', (code, reason) => {
        controller.abort(new Error(`Agentgateway exited (${reason ?? code})`));
        resolve();
      });
    });
    await waitForGateway(readiness, signal);
    if (listener) {
      // Agentgateway owns HTTP sessions, including GET event streams and DELETE.
      console.error(`Virland MCP listening at ${url}`);
    } else {
      stdio = new StdioServerTransport();
      http = new StreamableHTTPClientTransport(url, {
        requestInit: { headers: { authorization: 'Bearer ' + token } },
      });
      process.stdin.once('end', stop);
      process.stdout.once('error', stop);
      stdio.onclose = stop;
      await bridge(stdio, http, signal);
    }
    while (!signal.aborted) {
      await delay(1000, undefined, { signal });
      const guests = await guestTargets(await instances(), active, port, signal);
      if (guests.size === active.size && Array.from(guests).every(([name, p]) => active.get(name) === p)) continue;
      await configure(file, config, guests);
      active = guests;
    }
    signal.throwIfAborted();
  } catch (error) {
    if (!signal.aborted) throw error;
    if (signal.reason.name !== 'AbortError') throw signal.reason;
  } finally {
    stop();
    await stdio?.close();
    if (http?.sessionId && child?.exitCode === null) {
      await Promise.race([http.terminateSession().catch(() => {}), delay(500, undefined, { ref: false })]);
    }
    await http?.close();
    if (child?.pid && child.exitCode === null && !child.signalCode) {
      child.kill('SIGTERM');
      const timer = setTimeout(() => child.kill('SIGKILL'), 1000);
      await exited;
      clearTimeout(timer);
    }
    await rm(directory, { recursive: true, force: true });
  }
}
