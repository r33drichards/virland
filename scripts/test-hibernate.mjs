// Linux and macOS, no NixOS build required. Use the bundled Linux kernel,
// a background BusyBox server, and a small HTTP fixture on the MCP port.
import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, readFile, rm, stat, writeFile } from 'node:fs/promises';
import { createConnection, createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

const runtime = process.env.VIRLAND_TEST_RUNTIME;
const run = promisify(execFile);
const cli = process.env.VIRLAND_CLI || fileURLToPath(new URL('./virland', import.meta.url));

async function freePort() {
  const server = createServer();
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  const { port } = server.address();
  await new Promise(resolve => server.close(resolve));
  return port;
}

test('on-demand boot, disk hibernation, MCP HTTP and TCP wake', { timeout: 120_000 }, async t => {
  const root = await mkdtemp(join(tmpdir(), 'virland-test-'));
  const env = { ...process.env, VIRLAND_STATE_DIR: root };
  const command = async (verb, ...args) => {
    const { stdout } = await run(cli, [verb, 'test', ...args], { env, timeout: 60_000 });
    return stdout.trim();
  };
  const inspect = async () => JSON.parse(await command('inspect'));
  async function waitFor(state) {
    for (let i = 0; i < 60; i++) {
      if ((await inspect()).state === state) return;
      await delay(150);
    }
    assert.fail(`Expected ${state}, saw ${(await inspect()).state}`);
  }
  // Other test files use their own registry and can pick the same default MCP port.
  const [port, mcpPort] = await Promise.all([freePort(), freePort()]);
  await command('create', '--minimal', ...(runtime ? ['--runtime', runtime] : []), '--cpus', '2', '--memory-mib', '384',
    '--idle-timeout', '2s', '--mcp-port', String(mcpPort), '--forward', `${port}:8500`);
  t.after(async () => {
    await command('stop');
    await rm(root, { recursive: true, force: true });
  });
  const { mcp, directory, runtime: selected } = await inspect();
  assert.equal(selected, runtime ?? 'clever-wasm');
  const saved = join(directory, 'hibernate');
  const memory = join(saved, 'memory');
  await command('start', '--on-demand');
  assert.equal((await inspect()).state, 'waiting');

  const guest = script => command('exec', '--', 'sh', '-ec', script);
  const id = await guest(`
    cat > /tmp/reply <<'SH'
#!/bin/sh
read -r request
while read -r header; do [ "$header" = "$(printf '\\r')" ] && break; done
case "$request" in
  *slow*) sleep 3 ;;
esac
printf 'HTTP/1.1 200 OK\\r\\nContent-Type: text/event-stream\\r\\nConnection: close\\r\\n\\r\\ndata: %s\\n\\n' "$TOKEN"
SH
    chmod +x /tmp/reply
    export TOKEN=$(cat /proc/sys/kernel/random/uuid)
    setsid nc -lk -s 127.0.0.1 -p 8080 -e /tmp/reply </dev/null >/dev/null 2>&1 &
    setsid nc -lk -s 127.0.0.1 -p 8500 -e /bin/cat </dev/null >/dev/null 2>&1 &
    echo "$TOKEN"
  `);
  assert.match(id, /^[0-9a-f-]{36}$/);
  const call = async (suffix = '') => {
    const response = await fetch(mcp + suffix, { method: 'POST', signal: AbortSignal.timeout(20_000) });
    assert.equal(response.status, 200);
    assert.equal(await response.text(), `data: ${id}\n\n`);
  };
  await call('/slow');
  assert.equal((await inspect()).state, 'running');
  await waitFor('sleeping');
  assert.equal((await stat(memory)).mode & 0o077, 0);
  assert.ok((await stat(memory)).size > 0);

  // Starting the TCP service from a fresh boot could never return this
  // process's environment. Both requests must share one resume.
  await Promise.all([call(), call()]);
  assert.equal((await inspect()).state, 'running');
  await assert.rejects(stat(saved), { code: 'ENOENT' });
  await command('hibernate');
  await command('stop');
  assert.equal((await inspect()).state, 'hibernated');
  await assert.rejects(command('update', '--cpus', '1'), /hibernated VM/);
  await assert.rejects(command('snapshot', 'stale'), /hibernated VM/);

  // A rejected restore must retain the original memory and never cold boot.
  const manifest = join(saved, 'manifest.json');
  const original = JSON.parse(await readFile(manifest, 'utf8'));
  // Existing V8 checkpoints predate runtime selection.
  assert.equal(original.runtime, selected);
  if (selected === 'node') {
    delete original.runtime;
    const configPath = join(directory, 'config.json');
    const config = JSON.parse(await readFile(configPath, 'utf8'));
    delete config.runtime;
    await writeFile(configPath, JSON.stringify(config));
    assert.equal((await inspect()).runtime, 'node');
  }
  await writeFile(manifest, JSON.stringify({ ...original, sha256: 'broken' }));
  await command('start', '--on-demand');
  await assert.rejects(command('start'), /checksum mismatch/);
  assert.equal((await inspect()).state, 'sleeping');
  await writeFile(manifest, JSON.stringify(original));

  const socket = createConnection(port, '127.0.0.1');
  try {
    socket.write('first request');
    assert.equal(String((await once(socket, 'data'))[0]), 'first request');
    await delay(2400);
    assert.equal((await inspect()).state, 'running');
    await assert.rejects(command('hibernate'), /active commands or connections/);
  } finally {
    socket.destroy();
  }
  await waitFor('sleeping');
  assert.equal(await guest('sleep 3; echo awake'), 'awake');
  await call();

  // A failed save must leave the running process usable.
  await writeFile(saved, 'occupied');
  await assert.rejects(command('hibernate'), /already exists/);
  await rm(saved);
  await call();
  assert.equal((await inspect()).state, 'running');
});
