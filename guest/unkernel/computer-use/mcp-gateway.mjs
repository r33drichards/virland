// The guest's two MCP surfaces share one forwarded port and the desktop's
// environment. Agentgateway owns sessions and dispatches to native MCP workers;
// direct tools never pass through run_js or MCP-JS's instructional stubs.
import { randomBytes } from 'node:crypto';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { pathToFileURL } from 'node:url';

export function guestGatewayConfig({ bindAddress = '127.0.0.1', port = 8080, codePort,
  servers, rootless = false }) {
  // Share the downstream inventory with MCP-JS instead of maintaining two lists.
  const targets = servers.map(({ name, transport, command, args }) => {
    if (transport !== 'stdio') throw new Error('Guest downstream MCP servers must use stdio');
    return { name, stdio: { cmd: command, args } };
  });
  return {
    config: {
      session: { key: randomBytes(32).toString('hex') },
      mcp: { sessionTasks: true },
    },
    gateways: { guest: { bindAddress, port } },
    mcp: {
      gateways: ['guest'],
      dnsRebindingProtection: true,
      policies: { timeout: { requestTimeout: '5m', backendRequestTimeout: '5m' } },
      // One code target keeps the existing, unprefixed run_js surface.
      prefixMode: 'conditional',
      // Preserve independent MCP-JS HTTP sessions (and JS state) per client.
      targets: [{
        name: 'code', mcp: { host: '127.0.0.1', port: codePort, path: '/mcp' },
        policies: { transformations: { request: {
          set: { ':authority': `'127.0.0.1:${codePort}'` }, remove: ['origin'],
        } } },
      }],
      endpoints: [{
        path: '/mcp/direct',
        prefixMode: 'always',
        server: {
          name: 'virland-direct', version: '0.2.0',
          instructions: 'Call the browser and exec tools directly with their JSON arguments.' +
            (rootless ? ' desktop_execute controls Wayland windows. Call getWindows for window IDs, then pass windowId; coordinates are relative to that window.' : ''),
        },
        targets,
      }],
    },
  };
}

async function serve(codeCommand, gatewayCommand, serversFile) {
  const probe = createServer();
  probe.listen(0, '127.0.0.1');
  await once(probe, 'listening');
  const codePort = probe.address().port;
  await new Promise(resolve => probe.close(resolve));
  const directory = await mkdtemp(join(tmpdir(), 'virland-guest-mcp-'));
  const configFile = join(directory, 'config.json');
  const controller = new AbortController();
  const { signal } = controller;
  const children = [];
  const stop = () => controller.abort();
  process.once('SIGINT', stop);
  process.once('SIGTERM', stop);
  function start(command, args, env) {
    const child = spawn(command, args, { env, stdio: ['ignore', 2, 2] });
    const exited = new Promise(resolve => {
      child.once('error', error => { controller.abort(error); resolve(); });
      child.once('exit', (code, reason) => {
        controller.abort(new Error(`Guest MCP process exited (${reason ?? code})`));
        resolve();
      });
    });
    children.push({ child, exited });
  }
  try {
    start(codeCommand, [], {
      ...process.env, MCP_V8_BIND_HOST: '127.0.0.1', MCP_V8_HTTP_PORT: String(codePort),
    });
    // Do not advertise a ready code endpoint until MCP-JS is accepting clients.
    const deadline = Date.now() + 90_000;
    while (true) {
      signal.throwIfAborted();
      const response = await fetch(`http://127.0.0.1:${codePort}/mcp`, {
        method: 'HEAD', signal: AbortSignal.any([signal, AbortSignal.timeout(1000)]),
      }).catch(() => undefined);
      if (response?.ok || (response?.status === 405 && response.headers.get('allow')?.includes('POST'))) break;
      if (Date.now() >= deadline) throw new Error('Timed out waiting for the guest code MCP server');
      await delay(100, undefined, { signal });
    }
    const config = guestGatewayConfig({
      bindAddress: process.env.MCP_V8_BIND_HOST,
      port: Number(process.env.MCP_V8_HTTP_PORT || 8080), codePort,
      rootless: process.env.COMPUTER_USE_ROOTLESS === '1',
      servers: JSON.parse(await readFile(serversFile, 'utf8')),
    });
    // Agentgateway expands environment variables before parsing configuration.
    await writeFile(configFile, JSON.stringify(config).replaceAll('$', '\\u0024'), { mode: 0o600 });
    start(gatewayCommand, ['-f', configFile], {
      ...process.env, ADMIN_ADDR: 'off', STATS_ADDR: 'off', READINESS_ADDR: 'off',
    });
    if (!signal.aborted) await once(signal, 'abort');
    signal.throwIfAborted();
  } catch (error) {
    if (!signal.aborted || signal.reason.name !== 'AbortError') throw signal.reason ?? error;
  } finally {
    stop();
    await Promise.all(children.map(async ({ child, exited }) => {
      if (child.pid && child.exitCode === null && !child.signalCode) {
        child.kill('SIGTERM');
        const timer = setTimeout(() => child.kill('SIGKILL'), 1000);
        await exited;
        clearTimeout(timer);
      }
    }));
    await rm(directory, { recursive: true, force: true });
  }
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  serve(process.argv[2], process.argv[3], process.argv[4]).catch(error => {
    console.error(error.message);
    process.exitCode = 1;
  });
}
