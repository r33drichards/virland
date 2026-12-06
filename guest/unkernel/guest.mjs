import { once } from 'node:events';
import { existsSync } from 'node:fs';
import { rename, rm } from 'node:fs/promises';
import { createServer } from 'node:net';
import { basename, join, resolve } from 'node:path';
import { createInterface } from 'node:readline';
import { Duplex } from 'node:stream';
import { setTimeout as delay } from 'node:timers/promises';
import {
  bundledBoot, bundledKernelUrl, createImageFromKwsparse, createKernel, loadKernelModule,
} from 'unkernel/node';
import { ROLE_POPUP, ROLE_SUBSURFACE } from 'wland/engine';
import { createHeadless } from 'wland/headless';
import { listenControl } from './control.mjs';
import { mappings, parseOptions } from './options.mjs';

const [imagePath, statePath, ...arguments_] = process.argv.slice(2);
const managed = arguments_[0] === '--managed';
const distro = imagePath && resolve(imagePath);
const stateDirectory = statePath && resolve(statePath);
const cancellation = new AbortController();
const { signal } = cancellation;
const stop = () => cancellation.abort();
const closing = new Promise(resolve => signal.addEventListener('abort', resolve, { once: true }));
process.once('SIGTERM', stop);
process.once('SIGINT', stop);
process.stdout.once('error', stop);

let input;
let showFrames = true;
function send(header, pixels) {
  if (!showFrames) return;
  process.stdout.cork();
  process.stdout.write(JSON.stringify(header) + '\n');
  if (pixels) process.stdout.write(pixels);
  process.stdout.uncork();
}

async function dataDisk() {
  const disk = join(stateDirectory, 'nixos-computer-use-data.img');
  if (existsSync(disk)) return disk;
  // The host holds the per-state file lock through the Node exec.
  const temporary = disk + '.new';
  try {
    await rm(temporary, { force: true });
    const kernel = await loadKernelModule(bundledKernelUrl);
    await createImageFromKwsparse(temporary, bundledBoot(kernel).datadisk);
    await rename(temporary, disk);
  } finally {
    await rm(temporary, { force: true });
  }
  return disk;
}

async function forwardPorts(vm, mappings) {
  for (const [host, guest] of mappings) {
    const server = createServer({ allowHalfOpen: true, pauseOnConnect: true }, async client => {
      client.on('error', () => {});
      try {
        const connection = await vm.connect(guest, { signal });
        if (client.destroyed) {
          await connection.close();
          return;
        }
        const remote = Duplex.fromWeb(connection, { allowHalfOpen: true });
        remote.on('error', () => client.destroy());
        client.once('close', () => remote.destroy());
        client.pipe(remote).pipe(client);
        client.resume();
      } catch {
        client.destroy();
      }
    });
    server.listen({ host: '127.0.0.1', port: host, signal });
    await once(server, 'listening');
    server.on('error', error => process.stderr.write(`Port ${host}: ${error.message}\n`));
    process.stderr.write(`Forwarding 127.0.0.1:${host} to guest 127.0.0.1:${guest}\n`);
  }
}

function compositionOffset(desktop, window) {
  let x = 0;
  let y = 0;
  for (const surface of desktop.surfaces()) {
    if (surface.conn === window.conn && surface.root === window.surface &&
        (surface.role === ROLE_POPUP || surface.role === ROLE_SUBSURFACE)) {
      x = Math.min(x, surface.x);
      y = Math.min(y, surface.y);
    }
  }
  return { x, y };
}

function handleInput(desktop, event, frames) {
  if (typeof event.window !== 'string') return;
  const window = desktop.window(event.window);
  if (!window) return;
  switch (event.type) {
    case 'key':
      if (event.down) desktop.keyDown(event.code);
      else desktop.keyUp(event.code);
      break;
    case 'button':
      if (event.down) desktop.pointerDown(event.code);
      else desktop.pointerUp(event.code);
      break;
    case 'move': {
      const frame = frames.get(window.key);
      if (frame) desktop.pointerMove(window.originX + frame.x + event.x * frame.width,
                                    window.originY + frame.y + event.y * frame.height);
      break;
    }
    case 'focus':
      desktop.raise(window.key);
      break;
    case 'close':
      desktop.close(window.key);
      break;
    case 'leave':
      desktop.pointerMove(-1, -1);
      break;
    case 'scroll':
      desktop.scroll(event.y, event.x);
      break;
    case 'resize':
      desktop.resize(window, event.width, event.height);
      break;
  }
}

let vm;
let desktop;
let frameTimer;
let closeControl;
try {
  const options = parseOptions(managed ? arguments_.slice(1) : arguments_);
  const { desktop: desktopMode, headless, memoryMiB, cpus } = options;
  showFrames = !headless;
  if (!distro || !existsSync(distro) || !stateDirectory) {
    throw new Error('Start the guest with scripts/start-unkernel.sh');
  }
  process.umask(0o077);
  process.env.UNKERNEL_CACHE_DIR ??= join(stateDirectory, 'distros');
  if (showFrames) {
    input = createInterface({ input: process.stdin });
    input.once('close', stop);
  }
  let phase = 'starting';
  if (managed) {
    // A relative socket path fits the macOS Unix socket limit even when
    // the checkout or the state directory has a long absolute path.
    process.chdir(stateDirectory);
    closeControl = await listenControl({
      status: () => ({ phase: signal.aborted ? 'stopping' : phase, options }),
      getVm: () => vm,
      stop,
    });
  }
  send({ type: 'status', message: 'Starting NixOS…' });
  const disk = await dataDisk();
  const bootOption = desktopMode
    ? { cmdline: bundledBoot(await loadKernelModule(bundledKernelUrl)).cmdline + ' virland.desktop=1' }
    : {};
  signal.throwIfAborted();
  vm = await createKernel({
    ...bootOption,
    kernel: bundledKernelUrl,
    distro,
    signal,
    shm: true,
    memoryMiB,
    cpus,
    worker: true,
    disks: [{ kind: 'file', path: disk }],
    net: { kind: 'net', backend: { kind: 'direct' } },
  });
  vm.onOutput(bytes => process.stderr.write(bytes));

  let windowsChanged = true;
  const pendingFrames = new Set();
  const frames = new Map();
  desktop = await createHeadless({
    link: vm.vsock.listen(1023),
    decorations: 'server',
    shortcuts: false,
    buffers: {
      open: handle => vm.shm.openId(handle.id),
      view(file, offset, length) {
        try { return file.inPlace ? file.views(offset, length) : null; }
        catch { return null; }
      },
      async read(file, offset, dst) { dst.set(await file.read(offset, dst.length)); },
      close: file => void file.close(),
    },
    onEvent(event) {
      if (showFrames && (event.type === 'commit' || event.type === 'position')) {
        pendingFrames.add(`c${event.conn}s${event.root || event.surface}`);
      }
    },
    onWindowsChange() { windowsChanged = true; },
  });
  input?.on('line', line => handleInput(desktop, JSON.parse(line), frames));

  await forwardPorts(vm, mappings(options));
  const name = managed ? basename(stateDirectory) + ' · ' : '';
  if (showFrames) frameTimer = setInterval(() => {
    if (signal.aborted || process.stdout.writableNeedDrain) return;
    if (windowsChanged) {
      const keys = new Set(desktop.windows().map(window => window.key));
      for (const key of frames.keys()) {
        if (!keys.has(key)) {
          frames.delete(key);
          send({ type: 'window-closed', window: key });
        }
      }
      for (const key of keys) pendingFrames.add(key);
      windowsChanged = false;
    }
    // Send at most one frame per tick. Queued surfaces take turns when more
    // than one app is drawing, and a blocked pipe drops obsolete frames.
    for (const key of pendingFrames) {
      pendingFrames.delete(key);
      const window = desktop.window(key);
      if (!window) continue;
      const { width, height, data } = desktop.screenshot({ window, scale: 1 });
      if (!width || !height || width > 3000 || height > 3000) continue;
      if (!frames.has(key)) process.stderr.write(`Mapped ${window.appId || 'Wayland app'} as ${key}\n`);
      frames.set(key, { ...compositionOffset(desktop, window), width, height });
      const title = name + (desktopMode ? 'Computer Use · NixOS' : (window.title || window.appId || 'Linux app'));
      send({ type: 'frame', window: key, title, width, height, bytes: data.byteLength }, data);
      break;
    }
  }, 33);
  if (managed) {
    const check = await vm.exec('/run/current-system/sw/bin/true', [], { user: 'root', cwd: '/', timeout: 90_000, signal });
    if (check.exitCode !== 0) throw new Error('NixOS did not finish booting');
    phase = 'running';
  }

  const result = await Promise.race([vm.exited, closing]);
  if (!signal.aborted) {
    if (result.code !== 0) throw new Error(result.reason || `NixOS exited with code ${result.code}`);
    send({ type: 'closed' });
  }
} catch (error) {
  if (!signal.aborted) {
    const message = String(error.message ?? error).slice(-1200);
    process.stderr.write(message + '\n');
    send({ type: 'error', message });
    process.exitCode = 1;
  }
} finally {
  clearInterval(frameTimer);
  desktop?.dispose();
  if (vm) {
    const systemctl = '/run/current-system/sw/bin/systemctl';
    void vm.exec(systemctl, ['poweroff'], { user: 'root', timeout: 3000 }).catch(() => {});
    await Promise.race([vm.exited, delay(6000, undefined, { ref: false })]);
    await vm.stop();
  }
  stop();
  input?.close();
  process.stdin.pause();
  await closeControl?.();
}
