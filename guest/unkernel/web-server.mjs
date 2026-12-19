import { once } from 'node:events';
import { readFile } from 'node:fs/promises';
import { createServer, request } from 'node:http';
import { createConnection } from 'node:net';
import { extname } from 'node:path';
import { messages, portSocket } from './control.mjs';
import { moonlightPort } from './options.mjs';

const streamPath = '/api/host/stream/web_socket';
const assets = /^\/(?:(?:config|stream|common|\d+)\.js|[0-9a-f]+\.(?:wasm|png|svg)|(?:resources\/)?moonlight\.svg)$/;
const staticRoot = new URL('./node_modules/.virland-moonlight/static/', import.meta.url);
const types = { '.html': 'text/html', '.js': 'text/javascript', '.wasm': 'application/wasm',
  '.svg': 'image/svg+xml', '.png': 'image/png' };

// Only a private socket to the VM worker can start a session. Keep it open
// through teardown so a snapshot can't race the guest processes exiting.
function startSession() {
  const socket = createConnection('moonlight.sock');
  const reader = messages(socket);
  const closed = new Promise(resolve => socket.once('close', resolve));
  const ready = (async () => {
    const [line] = await once(reader, 'line', { signal: AbortSignal.timeout(135_000) });
    const result = JSON.parse(line);
    if (result.type === 'error') throw new Error(result.message);
    if (![result.hostId, result.appId].every(Number.isInteger)) throw new Error('Invalid Moonlight IDs');
    return result;
  })();
  socket.on('error', () => socket.destroy());
  reader.on('error', () => socket.destroy());
  socket.write('{"type":"stream"}\n');
  return {
    ready, closed,
    connect: () => createConnection(portSocket('moonlight')),
    close() {
      if (!socket.destroyed) socket.write('{"type":"stop"}\n');
    },
  };
}

function localHost(req) {
  const port = req.socket.localPort;
  const suffix = port === 80 ? '' : ':' + port;
  return req.headers.host === '127.0.0.1' + suffix || req.headers.host === 'localhost' + suffix;
}

function upstream(session, path, headers = {}) {
  return request({
    path, createConnection: session.connect,
    headers: { Host: '127.0.0.1:' + moonlightPort, 'X-Virland-User': 'virland', Connection: 'close', ...headers },
  });
}

function streamUrl({ hostId, appId }) {
  return '/stream.html?' + new URLSearchParams({
    hostId, appId, dataTransport: 'websocket', videoSize: 'custom',
    'videoSizeCustom.width': 1280, 'videoSizeCustom.height': 800, fps: 15, bitrate: 5000,
  });
}

export function createWebServer({ acquire, wake, start = startSession, files = staticRoot }) {
  let session, viewer, timeout, closing;

  function dispose() {
    clearTimeout(timeout);
    const current = session;
    session = undefined;
    current?.stop();
    viewer?.destroy();
  }

  function begin() {
    const release = acquire();
    const done = Promise.withResolvers();
    const ids = Promise.withResolvers();
    const current = { ready: ids.promise, stop: done.resolve, loading: 0 };
    const previous = closing;
    closing = (async () => {
      let stream;
      try {
        await previous;
        if (current !== session) throw new Error('Moonlight request cancelled');
        await Promise.race([wake(), done.promise]);
        if (current !== session) throw new Error('Moonlight request cancelled');
        stream = start();
        const ended = stream.closed.then(() => { throw new Error('Moonlight Web exited'); });
        const result = await Promise.race([stream.ready, ended, done.promise]);
        if (!result) throw new Error('Moonlight request cancelled');
        current.connect = stream.connect;
        ids.resolve(result);
        await Promise.race([stream.closed, done.promise]);
      } catch (error) {
        ids.reject(error);
      } finally {
        if (session === current) dispose();
        if (stream) {
          stream.close();
          await stream.closed;
        }
        release();
      }
    })();
    return current;
  }

  const server = createServer(async (req, res) => {
    const path = req.url.split('?')[0];
    const origin = req.headers.origin;
    if (!localHost(req) || (origin && origin !== 'http://' + req.headers.host)) return res.writeHead(403).end();
    if (req.method !== 'GET' && req.method !== 'HEAD') return res.writeHead(405).end();
    const page = ['/', '/desktop', '/stream.html'].includes(path);
    const api = path === '/api/authenticate' || path === '/api/role';
    if (!page && (!session || (!api && !assets.test(path)))) return res.writeHead(404).end();
    if (req.method === 'HEAD' && page) return res.writeHead(200, { 'Content-Type': 'text/html' }).end();
    if (page && req.headers['sec-fetch-site'] === 'cross-site') return res.writeHead(403).end();
    res.setHeader('Cache-Control', 'no-store');
    res.setHeader('Content-Security-Policy', "frame-ancestors 'none'; base-uri 'none'; object-src 'none'");
    res.setHeader('Cross-Origin-Resource-Policy', 'same-origin');
    res.setHeader('X-Content-Type-Options', 'nosniff');
    res.setHeader('Referrer-Policy', 'no-referrer');
    // Chrome can request the new document before closing its old WebSocket.
    // Commit a small response first so the old tab releases its seat. A
    // redirect alone keeps the old page alive until navigation completes.
    if (page && viewer) {
      if (path === '/stream.html') {
        return res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' }).end(
          '<!doctype html><meta http-equiv="refresh" content="1;url=/desktop">' +
          '<title>Moonlight Web</title>Reconnecting to the desktop…');
      }
      return res.writeHead(409).end('Another viewer is connected. Close that tab and reload this page.\n');
    }
    function fail(error) {
      if (res.destroyed) return;
      console.error('Moonlight Web:', error.message);
      if (res.headersSent) res.destroy();
      else res.writeHead(503).end('Moonlight Web unavailable. See the instance guest.log.\n');
    }
    try {
      const current = session ??= begin();
      if (page) {
        current.loading++;
        res.once('close', () => {
          current.loading--;
          if (session === current && !current.loading && !res.writableFinished && !viewer) dispose();
        });
      }
      const ids = await current.ready;
      if (res.destroyed) return;
      if (session !== current) return res.writeHead(503).end('Stream ended. Reload the page.\n');
      // Start the idle viewer deadline after boot and pairing have finished.
      if (!viewer) {
        clearTimeout(timeout);
        timeout = setTimeout(dispose, 90_000);
      }
      const url = streamUrl(ids);
      if (page && req.url !== url) return res.writeHead(302, { location: url }).end();
      // A guest controls its loopback services. Never execute scripts supplied
      // by it in the browser. Only data and the stream cross the VM boundary.
      if (!api) {
        const name = path === '/resources/moonlight.svg' ? 'moonlight.svg' : path.slice(1);
        const bytes = await readFile(new URL(name, files));
        return res.writeHead(200, { 'Content-Type': types[extname(name)] }).end(bytes);
      }
      const proxy = upstream(current, path);
      res.once('close', () => proxy.destroy());
      proxy.on('error', fail);
      proxy.on('response', response => {
        res.statusCode = response.statusCode;
        res.setHeader('Content-Type', 'application/json');
        response.on('error', () => res.destroy());
        response.pipe(res);
      });
      proxy.end();
    } catch (error) {
      if (error.code === 'ENOENT' && !page) return res.writeHead(404).end();
      fail(error);
    }
  });

  server.on('upgrade', async (req, socket, head) => {
    const { headers } = req;
    if (!session?.connect || !localHost(req) || headers.origin !== 'http://' + headers.host ||
        req.url !== streamPath || req.method !== 'GET' || headers.upgrade?.toLowerCase() !== 'websocket' ||
        headers['sec-websocket-version'] !== '13' || !/^[+/0-9A-Za-z]{22}==$/.test(headers['sec-websocket-key'])) {
      return socket.end('HTTP/1.1 403 Forbidden\r\nConnection: close\r\n\r\n');
    }
    if (viewer) return socket.end('HTTP/1.1 409 Conflict\r\nConnection: close\r\n\r\n');
    viewer = socket;
    clearTimeout(timeout);
    const current = session;
    let proxy, remote;
    socket.on('error', () => socket.destroy());
    socket.once('end', () => socket.destroy());
    socket.once('close', () => {
      viewer = undefined;
      proxy?.destroy();
      remote?.destroy();
      if (session === current) dispose();
    });
    try {
      await current.ready;
      if (socket.destroyed) return;
      proxy = upstream(current, streamPath, {
        Connection: 'Upgrade', Upgrade: 'websocket', 'Sec-WebSocket-Version': '13',
        'Sec-WebSocket-Key': headers['sec-websocket-key'],
      });
      proxy.on('error', () => socket.destroy());
      proxy.on('response', () => socket.destroy());
      proxy.on('upgrade', (response, pipe, first) => {
        remote = pipe;
        if (socket.destroyed) return pipe.destroy();
        pipe.on('error', () => socket.destroy());
        pipe.once('close', () => socket.destroySoon());
        socket.write('HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n' +
          'Sec-WebSocket-Accept: ' + response.headers['sec-websocket-accept'] + '\r\n\r\n');
        if (first.length) socket.write(first);
        if (head.length) pipe.write(head);
        socket.pipe(pipe).pipe(socket);
      });
      proxy.end();
    } catch (error) {
      console.error('Moonlight Web wake:', error.message);
      socket.destroy();
    }
  });
  server.on('close', dispose);
  return server;
}
