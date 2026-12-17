// Exercise both sides of the supervisor/VM connection without a guest image.
import assert from 'node:assert/strict';
import { once } from 'node:events';
import { mkdtemp, rm } from 'node:fs/promises';
import { createRequire } from 'node:module';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { createWebServer, listenWebRuntime } from '../guest/unkernel/web-server.mjs';

const WebSocket = createRequire(new URL('../guest/unkernel/package.json', import.meta.url))('ws');

async function serve(t, wake) {
  let active = 0;
  function acquire() {
    active++;
    return () => active--;
  }
  const server = createWebServer({ acquire, wake });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  t.after(() => server.close());
  const host = '127.0.0.1:' + server.address().port;
  return { origin: 'http://' + host, url: 'ws://' + host + '/ws', active: () => active };
}

test('desktop shell, individual windows and rejected upgrades never wake a guest', async t => {
  let wakes = 0;
  const { origin, url, active } = await serve(t, () => { wakes++; });
  const page = await fetch(origin + '/desktop');
  assert.equal(page.status, 200);
  assert.match(page.headers.get('content-security-policy'), /frame-ancestors 'none'/);
  const html = await page.text();
  for (const path of ['/', '/windows/c1s3', '/windows/hc3s12']) {
    assert.equal(await (await fetch(origin + path)).text(), html);
  }
  for (const [path, type] of [
    ['/app.mjs', 'text/javascript'], ['/pointer.mjs', 'text/javascript'],
    ['/styles.css', 'text/css'], ['/favicon.svg', 'image/svg+xml'],
  ]) {
    const asset = await fetch(origin + path, { method: 'HEAD' });
    assert.equal(asset.status, 200);
    assert.equal(asset.headers.get('content-type').split(';')[0], type);
  }
  assert.equal((await fetch(origin + '/guest.mjs')).status, 404);
  for (const args of [
    [url],
    [url, { origin: 'https://example.org' }],
    [url, { origin: 'http://example.org', headers: { host: 'example.org' } }],
    [url + '?x', { origin }],
  ]) {
    await assert.rejects(once(new WebSocket(...args), 'open'), /403/);
  }
  assert.equal(active(), 0);
  assert.equal(wakes, 0);
});

test('closing a tab during a cold boot releases the pending viewer', async t => {
  const boot = Promise.withResolvers();
  const { origin, url, active } = await serve(t, () => boot.promise);
  const socket = new WebSocket(url, { origin });
  socket.on('error', () => {}); // Terminate before the opening handshake completes.
  await t.waitFor(() => assert.equal(active(), 1));
  socket.terminate();
  await t.waitFor(() => assert.equal(active(), 0));
  boot.resolve();
});

test('a live WebSocket holds a wake lease through the last tab and reconnects to a new runtime', { timeout: 10000 }, async t => {
  const cwd = process.cwd();
  let runtime, boots = 0, messages = 0;
  async function stop() {
    const close = await runtime;
    runtime = undefined;
    await close?.();
  }
  const root = await mkdtemp(join(tmpdir(), 'virland-viewer-'));
  process.chdir(root);
  t.after(async () => {
    await stop();
    process.chdir(cwd);
    await rm(root, { recursive: true, force: true });
  });
  const { origin, url, active } = await serve(t, () => {
    if (!runtime) {
      boots++;
      runtime = listenWebRuntime(socket => socket.on('message', (data, binary) => {
        messages++;
        socket.send(data, { binary });
      }));
    }
    return runtime;
  });
  async function open() {
    const socket = new WebSocket(url, { origin });
    await once(socket, 'open');
    assert.match(socket.extensions, /permessage-deflate/);
    return socket;
  }
  const [desktop, tab] = await Promise.all([open(), open()]);
  assert.equal(boots, 1);
  assert.equal(active(), 2);
  const pixels = Buffer.alloc(32 * 1024, 255);
  tab.send(pixels);
  assert.deepEqual(await once(tab, 'message'), [pixels, true]);
  tab.close();
  await t.waitFor(() => assert.equal(active(), 1));
  desktop.send(Buffer.alloc(64 * 1024 + 1));
  await t.waitFor(() => assert.equal(active(), 0));
  assert.equal(messages, 1);
  await stop();
  const restored = await open();
  assert.equal(boots, 2);
  restored.terminate();
  await t.waitFor(() => assert.equal(active(), 0));
});
