import { once } from 'node:events';
import { rm } from 'node:fs/promises';
import { createConnection, createServer } from 'node:net';
import { createInterface } from 'node:readline';

export const runtimeSocket = 'vm.sock';
export const portSocket = port => 'port-' + port + '.sock';
export const controlSocket = 'control.sock';
export const guestPath = '/run/wrappers/bin:/run/current-system/sw/bin:/run/kw/bin:/usr/bin:/bin';

export function messages(socket) {
  const lines = createInterface({ input: socket, crlfDelay: Infinity });
  socket.once('close', () => lines.close());
  return lines;
}

export async function sendMessage(socket, message, signal) {
  signal.throwIfAborted();
  if (!socket.write(JSON.stringify(message) + '\n')) await once(socket, 'drain', { signal });
}

function commandStatus(end) {
  if (end.type === 'exit') return end.code;
  if (end.type === 'signal') return 128 + end.signal;
  throw new Error('The guest command disconnected before it exited');
}

async function serveExec(vm, request, socket, lines, signal, defaultUser) {
  const { argv, tty, cols, rows, user, cwd } = request;
  if (!Array.isArray(argv) || !argv.length || !argv[0] || argv.some(arg => typeof arg !== 'string')) {
    throw new Error('An executable and its arguments are required');
  }
  if (!vm) throw new Error('The guest is still starting');
  const config = {
    user: user ?? defaultUser,
    cwd,
    env: { PATH: guestPath },
    timeout: 90_000,
    signal,
  };
  const child = tty
    ? await vm.spawn(argv[0], argv.slice(1), { ...config, cols, rows })
    : await vm.spawn(argv[0], argv.slice(1), { ...config, pty: false });
  const writer = tty ? null : child.stdin.getWriter();

  async function input() {
    for await (const line of lines) {
      const message = JSON.parse(line);
      if (message.type === 'input') {
        const bytes = Buffer.from(message.data, 'base64');
        if (writer) await writer.write(bytes);
        else await child.write(bytes);
      } else if (message.type === 'eof') {
        if (writer) await writer.close();
        else await child.write('\x04');
      } else if (message.type === 'resize' && tty) {
        child.resize(message.cols, message.rows);
      }
    }
  }

  async function output(stream, type) {
    for await (const bytes of stream) {
      await sendMessage(socket, { type, data: Buffer.from(bytes).toString('base64') }, signal);
    }
  }

  const hangup = () => { void child.close().catch(() => {}); };
  signal.addEventListener('abort', hangup, { once: true });
  try {
    signal.throwIfAborted();
    // A closed stdin can race the guest exiting. Let the output and EXIT
    // streams report the result even if a final stdin write was too late.
    void input().catch(() => {});
    const streams = tty ? [output(child.output, 'stdout')] : [
      output(child.stdout, 'stdout'), output(child.stderr, 'stderr'),
    ];
    const [end] = await Promise.all([child.ended, ...streams]);
    await sendMessage(socket, { type: 'exit', code: commandStatus(end) }, signal);
  } finally {
    signal.removeEventListener('abort', hangup);
    await child.close();
    writer?.releaseLock();
  }
}

// Only the disk owner may remove a socket left by an earlier process.
export async function listenControl(path, handle) {
  await rm(path, { force: true });
  const clients = new Set();
  const server = createServer(socket => {
    clients.add(socket);
    const controller = new AbortController();
    socket.on('error', () => {});
    socket.once('close', () => {
      clients.delete(socket);
      controller.abort();
    });
    const reader = messages(socket);
    const lines = reader[Symbol.asyncIterator]();
    const send = message => sendMessage(socket, message, controller.signal);
    void (async () => {
      try {
        const { value: first } = await lines.next();
        if (first === undefined) return;
        const request = JSON.parse(first);
        await handle(request, { socket, lines, send, signal: controller.signal });
      } catch (error) {
        if (!controller.signal.aborted) await send({ type: 'error', message: error.message }).catch(() => {});
      } finally {
        reader.close();
        socket.end();
      }
    })();
  });
  server.listen(path);
  await once(server, 'listening');
  return async () => {
    for (const client of clients) client.destroy();
    await new Promise(resolve => server.close(resolve));
  };
}

export async function connectControl(path) {
  const socket = createConnection(path);
  socket.on('error', () => {});
  try {
    await once(socket, 'connect');
    return socket;
  } catch (error) {
    socket.destroy();
    throw error;
  }
}

export function listenRuntime({ vm, windows, setAttached, openDetached, defaultUser }) {
  return listenControl(runtimeSocket, async (request, { socket, lines, send, signal }) => {
    switch (request.type) {
      case 'windows':
        return send({ type: 'windows', windows: windows() });
      case 'connect':
      case 'detach':
        setAttached(request.window, request.type === 'connect');
        return send({ type: request.type === 'connect' ? 'connected' : 'detached' });
      case 'open-detached':
        await openDetached(request.argv);
        return send({ type: 'opened' });
      case 'exec':
        return serveExec(vm, request, socket, lines, signal, defaultUser);
      default:
        throw new Error('Unknown Virland control request');
    }
  });
}

// Relay only while the VM exists. The supervisor keeps the public control
// socket and holds an activity lease until the command has completed.
export async function relayControl(request, { lines, socket, signal }) {
  const remote = await connectControl(runtimeSocket);
  const close = () => remote.destroy();
  signal.addEventListener('abort', close, { once: true });
  try {
    await sendMessage(remote, request, signal);
    if (request.type === 'exec') {
      void (async () => {
        for await (const line of lines) {
          if (!remote.write(line + '\n')) await once(remote, 'drain', { signal });
        }
      })().catch(close);
    }
    remote.pipe(socket, { end: false });
    await once(remote, 'close');
  } finally {
    signal.removeEventListener('abort', close);
    close();
  }
}
