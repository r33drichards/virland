// Keep only the listeners, disk lock and lifecycle state between requests.
// A disposable process owns the whole VM, including decoded RAM, Wasm code,
// compositor and kernel threads. Waiting for exit frees them before wake.
import { fork } from 'node:child_process';
import { once } from 'node:events';
import { existsSync } from 'node:fs';
import { createServer as httpServer, request } from 'node:http';
import { createConnection, createServer } from 'node:net';
import { controlSocket, listenControl, portSocket, relayControl } from './control.mjs';
import { mappings, parseOptions, sleepDirectory } from './options.mjs';

const [image, directory, managed, ...args] = process.argv.slice(2);
const onDemand = args.at(-1) === '--on-demand';
if (onDemand) args.pop();
if (managed !== '--managed') throw new Error('Use virland start to launch a managed instance');
const options = parseOptions(args);
const gui = process.platform === 'darwin' && process.env.VIRLAND_WINDOW_HOST === '1';
const lockFd = process.platform === 'linux' ? 3 : Number(process.env.VIRLAND_LOCK_FD);
process.umask(0o077);
process.chdir(directory);

let phase = restingPhase();
let worker, exited, starting, saving, timer, closeControl;
let active = 0;
let stopping = false;
const servers = [];
const clients = new Set();

function restingPhase() {
  return existsSync(sleepDirectory) ? 'sleeping' : 'waiting';
}

function idle() {
  clearTimeout(timer);
  if (!options.idleTimeoutMs || active || stopping || phase !== 'running') return;
  timer = setTimeout(() => {
    hibernate(true).catch(error => console.error('Idle hibernation deferred:', error.message));
  }, options.idleTimeoutMs);
}

function acquire() {
  clearTimeout(timer);
  active++;
  let held = true;
  return () => {
    if (!held) return;
    held = false;
    active--;
    idle();
  };
}

async function wake() {
  if (saving) await saving.promise.catch(() => {});
  if (stopping) throw new Error('Instance is shutting down');
  if (starting) return starting.promise;
  if (phase === 'running') return idle();

  const boot = Promise.withResolvers();
  // Keep the lock in both processes in case the supervisor is killed.
  const child = fork(new URL('./guest.mjs', import.meta.url), [image, directory, managed, ...args], {
    stdio: [gui ? 'pipe' : 'ignore', 'inherit', 'inherit', 'ipc', lockFd],
  });
  starting = boot;
  phase = 'starting';
  worker = child;
  if (gui) {
    process.stdin.pipe(child.stdin);
    child.stdin.on('error', () => {});
  }
  let failure;
  let saved = false;
  child.on('message', message => {
    switch (message.type) {
      case 'ready':
        starting = undefined;
        phase = 'running';
        idle();
        boot.resolve();
        break;
      case 'save-failed':
        phase = 'running';
        saving.reject(new Error(message.message));
        saving = undefined;
        idle();
        break;
      case 'saved':
        saved = true;
        break;
      case 'error':
        failure = new Error(message.message);
        break;
    }
  });
  child.on('error', error => { failure = error; });
  exited = new Promise(done => child.once('close', code => {
    if (gui) {
      process.stdin.unpipe(child.stdin);
      if (!stopping) process.stdin.resume();
    }
    worker = undefined;
    clearTimeout(timer);
    phase = restingPhase();
    const error = failure ?? new Error(`Guest exited with status ${code}`);
    if (starting) {
      starting = undefined;
      boot.reject(error);
    } else if (saving) {
      if (saved && phase === 'sleeping') saving.resolve();
      else saving.reject(error);
      saving = undefined;
    } else if (!stopping) {
      // An unsolicited guest shutdown is not a request to boot it again.
      if (code || failure) console.error(error);
      void stop();
    }
    done();
  }));
  return boot.promise;
}

async function hibernate(automatic) {
  if (stopping) throw new Error('Instance is shutting down');
  if (saving) return saving.promise;
  if (phase === 'sleeping') return;
  if (phase !== 'running') throw new Error('Guest is not running');
  if (active) throw new Error('Guest has active commands or connections');
  clearTimeout(timer);
  phase = 'hibernating';
  saving = Promise.withResolvers();
  worker.send({ type: 'hibernate', automatic });
  return saving.promise;
}

async function stop() {
  if (stopping) return;
  stopping = true;
  clearTimeout(timer);
  for (const server of servers) server.close();
  for (const socket of clients) socket.destroy();
  if (saving) await saving.promise.catch(() => {});
  if (worker?.connected) worker.send({ type: 'stop' });
  await exited;
  await closeControl?.();
  process.stdin.pause();
}

async function control(command, stream) {
  const { send } = stream;
  switch (command.type) {
    case 'status':
      return send({ type: 'status', phase: stopping ? 'stopping' : phase, options });
    case 'stop':
      // With no guest process, shutdown can close the control server
      // immediately. Flush the acknowledgement before dropping clients.
      stream.socket.once('finish', stop);
      return send({ type: 'stopping' });
    case 'hibernate':
      await hibernate(false);
      return send({ type: 'hibernated' });
    case 'wake':
      await wake();
      return send({ type: 'status', phase });
    case 'windows':
      if (phase !== 'running') return send({ type: 'windows', windows: [] });
      return relayControl(command, stream);
    case 'detach':
    case 'connect':
    case 'open-detached':
    case 'exec': {
      const release = acquire();
      try {
        await wake();
        await relayControl(command, stream);
      } finally {
        release();
      }
      return;
    }
    default:
      throw new Error('Unknown Virland control request');
  }
}

// MCP uses Streamable HTTP. Count requests through the end of the streamed
// response, not idle keep-alive sockets. Never replay a submitted tool call.
async function mcp(req, res) {
  const release = acquire();
  let upstream;
  res.once('close', () => {
    upstream?.destroy();
    release();
  });
  const fail = error => {
    console.error('MCP forwarding:', error.message);
    if (res.destroyed) return;
    if (res.headersSent) res.destroy();
    else res.writeHead(503, { connection: 'close' }).end('Guest unavailable\n');
  };
  try {
    await wake();
    if (res.destroyed) return;
    upstream = request({
      socketPath: portSocket(options.mcpPort), method: req.method, path: req.url,
      headers: { ...req.headers, connection: 'close' }, agent: false,
    }, response => {
      const { connection, ...headers } = response.headers;
      res.writeHead(response.statusCode, headers);
      response.on('error', () => res.destroy());
      response.pipe(res);
    });
    upstream.on('error', fail);
    req.pipe(upstream);
  } catch (error) {
    fail(error);
  }
}

// Arbitrary forwards may be server-first or silent mid-operation. Keep
// the guest awake for their entire connection, including half-closes.
async function forward(client, port) {
  const release = acquire();
  let remote;
  client.once('close', () => {
    remote?.destroy();
    release();
  });
  try {
    await wake();
    if (client.destroyed) return;
    remote = createConnection({ path: portSocket(port), allowHalfOpen: true });
    remote.on('error', () => client.destroy());
    client.pipe(remote).pipe(client);
  } catch (error) {
    console.error('Forwarding:', error.message);
    client.destroy();
  }
}

async function listen(server, port) {
  server.on('connection', socket => {
    clients.add(socket);
    socket.on('error', () => {});
    socket.once('close', () => clients.delete(socket));
  });
  server.listen(port, '127.0.0.1');
  await once(server, 'listening');
  servers.push(server);
}

process.once('SIGTERM', stop);
process.once('SIGINT', stop);
// AppKit signals Quit by closing stdin, even while no VM is attached.
if (gui) process.stdin.once('end', stop).resume();
try {
  for (const [port] of mappings(options)) {
    const server = port === options.mcpPort
      ? httpServer(mcp)
      : createServer({ allowHalfOpen: true, pauseOnConnect: true }, socket => forward(socket, port));
    await listen(server, port);
  }
  if (options.webPort) {
    const { createWebServer } = await import('./web-server.mjs');
    await listen(createWebServer({ acquire, wake }), options.webPort);
  }
  closeControl = await listenControl(controlSocket, control);
  if (!onDemand) await wake();
} catch (error) {
  console.error(error);
  process.exitCode = 1;
  await stop();
}
