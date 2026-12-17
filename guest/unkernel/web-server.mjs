import { once } from 'node:events';
import { readFile, rm } from 'node:fs/promises';
import { createServer } from 'node:http';
import { createConnection } from 'node:net';
import { WebSocketServer } from 'ws';

const webSocket = 'web.sock';
const assets = new Map([
  ['/index.html', 'text/html; charset=utf-8'],
  ['/styles.css', 'text/css; charset=utf-8'],
  ['/app.mjs', 'text/javascript; charset=utf-8'],
  ['/pointer.mjs', 'text/javascript; charset=utf-8'],
  ['/favicon.svg', 'image/svg+xml'],
  ['/wallpaper.svg', 'image/svg+xml'],
]);

// Loopback binding alone doesn't prevent a different site from opening a
// socket from the user's browser. Only accept this listener's own origins.
function localHost(req) {
  const port = req.socket.localPort;
  const suffix = port === 80 ? '' : `:${port}`;
  return req.headers.host === '127.0.0.1' + suffix || req.headers.host === 'localhost' + suffix;
}

async function serve(req, res) {
  if (!localHost(req)) return res.writeHead(403).end();
  if (req.method !== 'GET' && req.method !== 'HEAD') return res.writeHead(405).end();
  const page = req.url === '/' || req.url === '/desktop' || /^\/windows\/h?c\d+s\d+$/.test(req.url);
  const path = page ? '/index.html' : req.url;
  if (!assets.has(path)) return res.writeHead(404).end();
  try {
    const bytes = await readFile(new URL('./public' + path, import.meta.url));
    res.writeHead(200, {
      'Content-Type': assets.get(path),
      'Cache-Control': 'no-store',
      'Content-Security-Policy': `default-src 'self'; connect-src 'self' ws://${req.headers.host}; frame-ancestors 'none'; base-uri 'none'; object-src 'none'`,
      'Cross-Origin-Resource-Policy': 'same-origin',
      'X-Content-Type-Options': 'nosniff',
      'Referrer-Policy': 'no-referrer',
    }).end(bytes);
  } catch (error) {
    console.error('Web desktop asset:', error.message);
    res.writeHead(500).end();
  }
}

// Serve the shell even when sleeping. Only a live viewer holds an activity
// lease. Leave all WebSocket framing and compression in the disposable VM
// process, and pipe its replies with backpressure through the supervisor.
export function createWebServer({ acquire, wake }) {
  const server = createServer(serve);
  server.on('upgrade', async (req, socket, head) => {
    const { headers } = req;
    if (!localHost(req) || headers.origin !== 'http://' + headers.host ||
        req.url !== '/ws' || req.method !== 'GET' || headers.upgrade?.toLowerCase() !== 'websocket' ||
        headers['sec-websocket-version'] !== '13' || !/^[+/0-9A-Za-z]{22}==$/.test(headers['sec-websocket-key'])) {
      return socket.end('HTTP/1.1 403 Forbidden\r\nConnection: close\r\n\r\n');
    }
    const release = acquire();
    let remote;
    // A browser can abandon its handshake during a slow boot.
    socket.once('end', () => { if (!remote) socket.destroy(); });
    socket.once('close', () => {
      remote?.destroy();
      release();
    });
    try {
      await wake();
      if (socket.destroyed) return;
      remote = createConnection({ path: webSocket });
      remote.on('error', () => socket.destroy());
      // Upgraded HTTP sockets allow half-closes. A disconnected VM must
      // release the viewer even if its browser has not closed its side.
      remote.once('close', () => socket.destroySoon());
      const handshake = [
        'GET /ws HTTP/1.1', 'Host: localhost', 'Connection: Upgrade', 'Upgrade: websocket',
        'Sec-WebSocket-Version: 13', 'Sec-WebSocket-Key: ' + headers['sec-websocket-key'],
      ];
      const extensions = headers['sec-websocket-extensions'];
      if (extensions) handshake.push('Sec-WebSocket-Extensions: ' + extensions);
      remote.write(handshake.join('\r\n') + '\r\n\r\n');
      if (head.length) remote.write(head);
      socket.pipe(remote).pipe(socket);
    } catch (error) {
      console.error('Web desktop wake:', error.message);
      socket.destroy();
    }
  });
  return server;
}

export async function listenWebRuntime(onConnection) {
  await rm(webSocket, { force: true });
  const server = createServer();
  server.listen(webSocket);
  await once(server, 'listening');
  const viewers = new WebSocketServer({
    server, path: '/ws', maxPayload: 64 * 1024,
    perMessageDeflate: {
      serverNoContextTakeover: true, clientNoContextTakeover: true,
      threshold: 1024, zlibDeflateOptions: { level: 1 },
    },
  });
  viewers.on('connection', socket => {
    socket.on('error', () => socket.terminate());
    onConnection(socket);
  });
  return async () => {
    for (const socket of viewers.clients) socket.terminate();
    viewers.close();
    await new Promise(resolve => server.close(resolve));
  };
}
