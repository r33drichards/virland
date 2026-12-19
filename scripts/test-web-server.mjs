import assert from 'node:assert/strict';
import { once } from 'node:events';
import { createServer } from 'node:http';
import { createRequire } from 'node:module';
import { createConnection } from 'node:net';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';
import { test } from 'node:test';
import { createWebServer } from '../guest/unkernel/web-server.mjs';

const { WebSocket, WebSocketServer } = createRequire(new URL('../guest/unkernel/package.json', import.meta.url))('ws');

async function serve(t, wake = () => {}) {
  const dir = await mkdtemp(join(tmpdir(), 'virland-web-assets-'));
  t.after(() => rm(dir, { force: true, recursive: true }));
  for (const name of ['stream.html', 'stream.js', 'config.js', '019abc.wasm']) {
    await writeFile(join(dir, name), '/' + name);
  }
  const upstream = createServer((req, res) => {
    assert.ok(['/api/authenticate', '/api/role'].includes(req.url));
    assert.equal(req.headers['x-virland-user'], 'virland');
    assert.equal(req.headers.authorization, undefined);
    assert.equal(req.headers.cookie, undefined);
    res.setHeader('content-type', 'text/plain');
    res.end(req.url);
  });
  const path = '/api/host/stream/web_socket';
  const clients = new WebSocketServer({ server: upstream, path });
  clients.on('connection', socket => socket.on('message', data => socket.send(data)));
  upstream.listen(0, '127.0.0.1');
  await once(upstream, 'listening');
  const count = { starts: 0, active: 0, stops: 0 };
  const server = createWebServer({
    files: pathToFileURL(dir + '/'),
    acquire() {
      count.active++;
      return () => count.active--;
    },
    wake,
    start() {
      const { promise, resolve } = Promise.withResolvers();
      count.starts++;
      return {
        ready: Promise.resolve({ hostId: count.starts, appId: 45 }),
        closed: promise,
        connect: () => createConnection(upstream.address().port, '127.0.0.1'),
        close() { count.stops++; resolve(); },
      };
    },
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  t.after(() => {
    for (const ws of clients.clients) ws.terminate();
    clients.close();
    upstream.close();
    server.close();
  });
  const host = '127.0.0.1:' + server.address().port;
  return { origin: 'http://' + host, url: 'ws://' + host + path, count };
}

test('only the Moonlight stream page, assets and read-only bootstrap APIs are available', async t => {
  const { origin, url, count } = await serve(t);
  for (const path of ['/windows/c1s3', '/app.mjs', '/guest.mjs', '/stream.js', '/admin.html']) {
    assert.equal((await fetch(origin + path)).status, 404);
  }
  assert.equal((await fetch(origin, { headers: { origin: 'https://example.org' } })).status, 403);
  assert.equal((await fetch(origin + '/desktop', { method: 'HEAD' })).status, 200);
  assert.equal(count.starts, 0);
  const page = await fetch(origin + '/desktop');
  assert.equal(await page.text(), '/stream.html');
  assert.match(page.headers.get('content-security-policy'), /frame-ancestors 'none'/);
  const query = new URL(page.url).searchParams;
  assert.equal(query.get('hostId'), '1');
  assert.equal(query.get('appId'), '45');
  assert.equal(query.get('dataTransport'), 'websocket');
  assert.equal(query.get('videoSizeCustom.width'), '1280');
  for (const path of ['/api/role', '/api/authenticate', '/config.js', '/stream.js', '/019abc.wasm']) {
    const headers = { 'X-Virland-User': 'other', Cookie: 'unrelated', Authorization: 'private' };
    assert.equal(await (await fetch(origin + path, { headers })).text(), path);
  }
  for (const path of ['/api/host', '/api/hosts', '/api/pair', '/admin.js', '/api/role/anything', '/1234.wasm', '/sunshine', '/licenses/sources.json']) {
    assert.equal((await fetch(origin + path)).status, 404);
  }
  assert.equal((await fetch(origin + '/api/role', { method: 'POST' })).status, 405);
  for (const args of [
    [url], [url, { origin: 'https://example.org' }],
    [url, { origin: 'http://example.org', headers: { host: 'example.org' } }],
    [url + '?x', { origin }], [origin.replace('http:', 'ws:') + '/ws', { origin }],
  ]) {
    await assert.rejects(once(new WebSocket(...args), 'open'), /403/);
  }
  assert.deepEqual(count, { starts: 1, active: 1, stops: 0 });
});

test('closing during a cold boot releases the lease and the pending pairing', async t => {
  const boot = Promise.withResolvers();
  const { origin, count } = await serve(t, () => boot.promise);
  const cancel = new AbortController();
  const page = fetch(origin, { signal: cancel.signal });
  await t.waitFor(() => assert.equal(count.active, 1));
  cancel.abort();
  await assert.rejects(page, { name: 'AbortError' });
  await t.waitFor(() => assert.equal(count.active, 0));
  boot.resolve();
  assert.equal(count.starts, 0);
});

test('a failed boot frees the lease and a later request can retry', async t => {
  let failed = false;
  const { origin, count } = await serve(t, () => {
    if (!failed) {
      failed = true;
      throw new Error('guest boot failed');
    }
  });
  assert.equal((await fetch(origin)).status, 503);
  assert.equal(count.active, 0);
  assert.equal((await fetch(origin)).status, 200);
  assert.equal(count.starts, 1);
});

test('the stream is exclusive, bidirectional and gets a new pairing on reconnect', async t => {
  const { origin, url, count } = await serve(t);
  const page = await fetch(origin + '/desktop');
  for (const hostId of ['1', '2']) {
    const current = await fetch(page.url);
    assert.equal(new URL(current.url).searchParams.get('hostId'), hostId);
    const tab = new WebSocket(url, { origin });
    await once(tab, 'open');
    t.after(() => tab.terminate());
    assert.equal(count.active, 1);
    assert.match(await (await fetch(current.url)).text(), /refresh.*url=\/desktop/);
    assert.equal((await fetch(origin + '/desktop')).status, 409);
    await assert.rejects(once(new WebSocket(url, { origin }), 'open'), /409/);
    const bytes = Buffer.alloc(130000, 42);
    tab.send(bytes);
    assert.deepEqual(await once(tab, 'message'), [bytes, true]);
    tab.terminate();
    await t.waitFor(() => assert.equal(count.active, 0));
    assert.equal(count.stops, Number(hostId));
  }
});
