import { once } from 'node:events';
import { existsSync } from 'node:fs';
import { readFile, realpath, rename, rm, writeFile } from 'node:fs/promises';
import { createServer } from 'node:net';
import { basename, join, resolve } from 'node:path';
import { createInterface } from 'node:readline';
import { Duplex } from 'node:stream';
import { setTimeout as delay } from 'node:timers/promises';
import {
  bundledBoot, createImageFromKwsparse, createKernel, loadKernelModule,
} from 'unkernel/node';
import { ROLE_POPUP, ROLE_SUBSURFACE } from 'wland/engine';
import { createHeadless } from 'wland/headless';
import { guestPath, listenRuntime, portSocket } from './control.mjs';
import { consumeHibernation, hibernate, readHibernation } from './hibernate.mjs';
import { openGuestImage } from './image.mjs';
import { bootImageFile, dataDiskFile, mappings, nodeDefaults, parseOptions } from './options.mjs';

const [imagePath, statePath, ...arguments_] = process.argv.slice(2);
const managed = arguments_[0] === '--managed';
const image = imagePath && resolve(imagePath);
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
const KEY_LEFTCTRL = 29;
const KEY_LEFTSHIFT = 42;
const KEY_C = 46;
const KEY_V = 47;
const KEY_LEFTALT = 56;
const maxFrameDimension = 3000;
function send(header, pixels) {
  if (!showFrames) return;
  process.stdout.cork();
  process.stdout.write(JSON.stringify(header) + '\n');
  if (pixels) process.stdout.write(pixels);
  process.stdout.uncork();
}

async function dataDisk(template) {
  const disk = join(stateDirectory, dataDiskFile);
  if (existsSync(disk)) return disk;
  // The host holds the per-state file lock through the Node exec.
  const temporary = disk + '.new';
  try {
    await rm(temporary, { force: true });
    await createImageFromKwsparse(temporary, template);
    await rename(temporary, disk);
  } finally {
    await rm(temporary, { force: true });
  }
  return disk;
}

async function forwardPorts(vm, mappings) {
  const readyBy = Date.now() + 30_000;
  for (const [host, guest] of mappings) {
    const path = portSocket(host);
    if (managed) await rm(path, { force: true });
    const server = createServer({ allowHalfOpen: true, pauseOnConnect: true }, async client => {
      client.on('error', () => {});
      try {
        let connection;
        // The guest command service can be ready before MCP. Retry only
        // connection refusal, before forwarding any request bytes.
        const deadline = guest === 8080 ? Date.now() + 30_000 : readyBy;
        for (;;) {
          try {
            connection = await vm.connect(guest, { signal });
            break;
          } catch (error) {
            if (error.code !== 'ECONNREFUSED' || Date.now() >= deadline || client.destroyed) throw error;
            await delay(200, undefined, { signal });
          }
        }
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
    server.listen(managed ? { path, signal } : { host: '127.0.0.1', port: host, signal });
    await once(server, 'listening');
    server.on('error', error => process.stderr.write(`Port ${host}: ${error.message}\n`));
    process.stderr.write(`Forwarding 127.0.0.1:${host} to guest 127.0.0.1:${guest}\n`);
  }
}

function compositionBounds(desktop, window) {
  let x = Infinity;
  let y = Infinity;
  let right = -Infinity;
  let bottom = -Infinity;
  for (const surface of desktop.surfaces()) {
    if (surface.conn !== window.conn) continue;
    const child = surface.root === window.surface &&
      (surface.role === ROLE_POPUP || surface.role === ROLE_SUBSURFACE);
    if (surface.surface !== window.surface && !child) continue;
    x = Math.min(x, surface.x);
    y = Math.min(y, surface.y);
    right = Math.max(right, surface.x + surface.logicalWidth);
    bottom = Math.max(bottom, surface.y + surface.logicalHeight);
  }
  return { x, y, width: Math.round(right - x), height: Math.round(bottom - y) };
}

function isFrameSize(width, height) {
  return width > 0 && height > 0 && width <= maxFrameDimension && height <= maxFrameDimension;
}

function pressShortcut(desktop, keys, heldModifiers) {
  for (const code of heldModifiers) desktop.keyUp(code);
  desktop.press(...keys);
  for (const code of heldModifiers) desktop.keyDown(code);
}

function handleInput(desktop, window, event, frame) {
  switch (event.type) {
    case 'key':
      if (event.down) desktop.keyDown(event.code);
      else desktop.keyUp(event.code);
      break;
    case 'shortcut':
    case 'copy':
    case 'paste': {
      if (desktop.focused()?.key !== window.key) desktop.focus(window.key);
      if (event.type === 'paste' && !desktop.writeClipboard(event.text)) {
        process.stderr.write('Could not send the Mac clipboard to the guest.\n');
        send({ type: 'paste-unavailable' });
        break;
      }
      const keys = [KEY_LEFTCTRL];
      if (event.type === 'shortcut') {
        if (event.shift) keys.push(KEY_LEFTSHIFT);
        if (event.option) keys.push(KEY_LEFTALT);
        keys.push(event.code);
      } else {
        if (event.terminal || window.appId === 'foot') keys.push(KEY_LEFTSHIFT);
        keys.push(event.type === 'copy' ? KEY_C : KEY_V);
      }
      pressShortcut(desktop, keys, event.modifiers);
      break;
    }
    case 'button':
      if (event.down) desktop.pointerDown(event.code);
      else desktop.pointerUp(event.code);
      break;
    case 'move': {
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

const displays = new Map();
const frames = new Map();
const pendingFrames = new Set();
const overrides = new Map();
let pointer;
let windowsChanged = true;
let clipboardRevision = 0;
const detachedDisplay = 'virland-detached';
const detachedPort = 1024;
let preparingDetachedDisplay;
let vm;

function attached(display, id) {
  return showFrames && (overrides.get(id) ?? display.attachedByDefault);
}

function windowList() {
  return [...displays.values()].flatMap(display => display.desktop.windows().map(window => {
    const id = display.prefix + window.key;
    return { id, appId: window.appId, title: window.title, focused: window.focused, attached: attached(display, id) };
  }));
}

function findWindow(id) {
  if (typeof id !== 'string') return;
  const prefix = id.startsWith('h') ? 'h' : '';
  const display = displays.get(prefix);
  const window = display?.desktop.window(id.slice(prefix.length));
  if (window) return { display, window };
}

function sendPointerPosition(id) {
  const frame = frames.get(id);
  if (pointer?.id !== id || !pointer.automated || !frame) return;
  send({ type: 'pointer', window: id, x: pointer.x / frame.width, y: pointer.y / frame.height });
}

function setPointer(id, point, automated = true) {
  if (automated || pointer?.automated) web?.changed();
  if (pointer?.automated && (pointer.id !== id || !automated) && frames.has(pointer.id)) {
    send({ type: 'pointer-hidden', window: pointer.id });
  }
  pointer = { id, ...point, automated };
  if (automated) sendPointerPosition(id);
}

function setAttached(id, visible) {
  const route = findWindow(id);
  if (!route) throw new Error('No guest window with that ID');
  if (visible && !showFrames) throw new Error('Attaching requires a macOS graphical login');
  if (visible === route.display.attachedByDefault) overrides.delete(id);
  else overrides.set(id, visible);
  if (visible) {
    pendingFrames.add(id);
    if (frames.has(id)) send({ type: 'focus-window', window: id });
  } else {
    pendingFrames.delete(id);
    if (frames.delete(id)) send({ type: 'window-detached', window: id });
  }
}

function forgetWindow(id) {
  if (pointer?.id === id) pointer = undefined;
  overrides.delete(id);
  pendingFrames.delete(id);
  if (frames.delete(id)) send({ type: 'window-closed', window: id });
}

async function startDisplay(prefix, port, attachedByDefault, desktopMode = false) {
  const synced = Promise.withResolvers();
  const display = { prefix, attachedByDefault, desktopMode, connected: false, synced: synced.promise };
  const link = vm.vsock.listen(port);
  try {
    display.desktop = await createHeadless({
      link,
      decorations: 'server',
      shortcuts: false,
      buffers: vm.shm && {
        open: handle => vm.shm.openId(handle.id),
        view(file, offset, length) {
          try { return file.inPlace ? file.views(offset, length) : null; }
          catch { return null; }
        },
        async read(file, offset, dst) { dst.set(await file.read(offset, dst.length)); },
        close: file => void file.close(),
      },
      onEvent(event) {
        web?.event(display, event);
        if (event.type === 'open') display.connected = true;
        if (event.type === 'close') display.connected = false;
        if (event.type === 'synced') synced.resolve();
        if (!showFrames) return;
        if (event.type === 'commit' || event.type === 'position') {
          const key = `c${event.conn}s${event.root || event.surface}`;
          const id = prefix + key;
          if (attached(display, id) && display.desktop?.window(key)) pendingFrames.add(id);
        } else if (event.type === 'destroy') {
          forgetWindow(`${prefix}c${event.conn}s${event.surface}`);
        } else if (event.type === 'selection') {
          const revision = ++clipboardRevision;
          const window = display.desktop?.focused();
          // Connection zero owns selections supplied by the host.
          if (!event.conn || !event.mimes.length || !window) return;
          const id = prefix + window.key;
          if (!attached(display, id)) return;
          void display.desktop.readClipboard().then(text => {
            if (!text || signal.aborted || revision !== clipboardRevision || !attached(display, id)) return;
            const bytes = Buffer.from(text);
            if (bytes.length <= 36_000_000) send({ type: 'clipboard', window: id, bytes: bytes.length }, bytes);
          }, () => {});
        }
      },
      onWindowsChange() {
        windowsChanged = true;
        web?.changed();
      },
    });
    displays.set(prefix, display);
    windowsChanged = true;
  } catch (error) {
    link.close();
    throw error;
  }
}

function displayState(automatic) {
  if (automatic && windowList().some(window => window.attached)) {
    throw new Error('A native window is attached');
  }
  const sessions = {};
  for (const { prefix, desktop, connected } of displays.values()) {
    const session = desktop.engine.session();
    // Older images put the compositor in this process. Exiting it would
    // disconnect all the guest's Wayland clients on restore.
    if (connected && !session) throw new Error('Hibernating this Wayland display requires an updated guest image');
    if (session) sessions[prefix] = { id: session.id, focused: desktop.focused()?.key };
  }
  return { sessions, detached: displays.has('h'), windows: [...overrides] };
}

async function restoreSessions(sessions) {
  // A new viewer initially has no windows. Wait for each relay's replay
  // before serving input or pruning the saved attachment overrides.
  const replay = Promise.all([...displays.values()].map(async ({ prefix, desktop, synced }) => {
    const saved = sessions[prefix];
    if (!saved) return;
    await synced;
    if (desktop.engine.session()?.id === saved.id && saved.focused) desktop.focus(saved.focused);
  }));
  // A failed desktop service must not lock us out of a resumed guest.
  if (!await Promise.race([replay, delay(10_000, undefined, { ref: false })])) {
    console.error('Timed out waiting for the Wayland session to reconnect');
  }
}

const guestOpen = '/run/current-system/sw/bin/virland-open';
const guestExec = (file, args, user = 'root') => vm.exec(file, args, {
  user, env: { PATH: guestPath }, signal, timeout: 12_000, maxBuffer: 16_384,
});

async function launchInGuest(args) {
  const result = await guestExec(guestOpen, args);
  if (result.exitCode !== 0) throw new Error(result.stderr.trim() || 'Could not launch a guest program');
}

async function prepareDetachedDisplay() {
  if (!displays.has('h')) await startDisplay('h', detachedPort, false);
  const socket = `/run/computer-use/${detachedDisplay}`;
  const ready = 'test -S "$1" && grep -Fq " $1" /proc/net/unix';
  const status = await guestExec('/bin/sh', ['-c', ready, 'virland', socket], 'computer-use');
  if (status.exitCode === 0) return;
  const relay = '/usr/lib/kw/wlandr';
  const version = await guestExec(relay, ['--version'], 'computer-use');
  const profile = version.stdout.includes('profile:session')
    ? ['--profile', 'session']
    : ['--buffers', vm.shm ? 'kwshm' : 'copy', '--link-on-demand'];
  await launchInGuest([relay, '--link', `vsock:2:${detachedPort}`, '--display', detachedDisplay, ...profile]);
  const wait = `for attempt in {1..40}; do (${ready}) && exit 0; sleep 0.1; done; exit 1`;
  const started = await guestExec('/bin/sh', ['-c', wait, 'virland', socket], 'computer-use');
  if (started.exitCode !== 0) throw new Error('The detached Wayland display did not start');
}

async function openDetached(argv) {
  if (!Array.isArray(argv) || !argv.length || !argv[0] || argv.some(arg => typeof arg !== 'string')) {
    throw new Error('An executable and its arguments are required');
  }
  if (!displays.has('')) throw new Error('The guest is still starting');
  preparingDetachedDisplay ??= prepareDetachedDisplay().finally(() => { preparingDetachedDisplay = undefined; });
  await preparingDetachedDisplay;
  if (!argv[0].includes('/')) {
    const check = '. /run/computer-use/session-env && export PATH="$PATH:/run/current-system/sw/bin" && type -P -- "$1" >/dev/null';
    const result = await guestExec('/bin/sh', ['-c', check, 'virland', argv[0]], 'computer-use');
    if (result.exitCode !== 0) throw new Error(`Program not available in the graphical session: ${argv[0]}`);
  }
  await launchInGuest(['env', '-u', 'DISPLAY', '--',
    `WAYLAND_DISPLAY=${detachedDisplay}`, 'XDG_SESSION_TYPE=wayland', 'GDK_BACKEND=wayland',
    'COMPUTER_USE_ROOTLESS=1', ...argv]);
}

let frameTimer;
let closeControl;
let closeDesktopBridge;
let web, closeWeb;
let media;
let saving;
let saved = false;
let minimal = false;
if (managed) {
  process.once('disconnect', stop);
  process.on('message', message => {
    if (message.type === 'stop') stop();
  });
}
try {
  const options = managed ? parseOptions(arguments_.slice(1)) : parseOptions(arguments_, nodeDefaults);
  if (!managed && options.webPort) throw new Error('Use virland create or update to enable --web-port');
  const { desktop: desktopMode, headless, memoryMiB, cpus } = options;
  minimal = options.minimal;
  showFrames = process.platform === 'darwin' && (!headless || process.env.VIRLAND_WINDOW_HOST === '1');
  if (!image || !existsSync(image) || !stateDirectory) {
    throw new Error('Start the guest with scripts/start-unkernel.sh');
  }
  process.umask(0o077);
  const wasmImage = await realpath(image);
  process.env.UNKERNEL_CACHE_DIR ??= join(stateDirectory, 'distros');
  if (showFrames) {
    input = createInterface({ input: process.stdin });
    input.once('close', stop);
  }
  const checkpoint = managed ? await readHibernation(options) : undefined;
  send({ type: 'status', message: checkpoint ? 'Resuming…' : 'Starting NixOS…' });
  const desktopBridge = !minimal && !desktopMode ? await import('./desktop.mjs') : undefined;
  if (checkpoint && !existsSync(join(stateDirectory, dataDiskFile))) throw new Error('Hibernated guest disk is missing');
  const flags = [];
  if (managed && !minimal) flags.push('virland.managed=1');
  if (desktopMode) flags.push('virland.desktop=1');
  const native = options.runtime === 'clever-wasm';
  if (native) {
    if (!managed) throw new Error('Use virland create to select --runtime clever-wasm');
    const { createCleverKernel } = await import('./clever.mjs');
    vm = await createCleverKernel({
      image: wasmImage, options, append: flags.join(' '), dataDisk, restore: checkpoint?.restore, signal,
    });
  } else {
    media = minimal ? { kernel: await readFile(wasmImage) } : await openGuestImage(wasmImage, checkpoint?.state.root);
    const kernel = await loadKernelModule(media.kernel, { smp: cpus > 1, signal });
    const boot = bundledBoot(kernel);
    if (!boot.initrd || !boot.datadisk || !boot.cmdline) throw new Error('Wasm image is missing the Unkernel boot bundle');
    const disk = await dataDisk(boot.datadisk);
    signal.throwIfAborted();
    vm = await createKernel({
      ...(checkpoint ? { restore: checkpoint.restore, transferRestore: true } : {}),
      cmdline: [boot.cmdline, ...flags].join(' '),
      kernel,
      distro: media.distro,
      signal,
      shm: true,
      memoryMiB,
      cpus,
      worker: true,
      disks: [{ kind: 'file', path: disk }],
      net: { kind: 'net', backend: { kind: 'direct' } },
    });
  }
  if (checkpoint) {
    checkpoint.restore = undefined;
    // createKernel starts the SDK guest immediately. The native guest is
    // still parked and can retain its checkpoint until the displays exist.
    if (!native) await consumeHibernation();
    for (const [id, visible] of checkpoint.state.windows) overrides.set(id, visible);
  }
  vm.onOutput(bytes => process.stderr.write(bytes));

  if (options.webPort) {
    const { createWebStream } = await import('./web-stream.mjs');
    web = createWebStream({
      name: basename(stateDirectory), displays, findWindow,
      launch: app => launchInGuest(app === 'chromium'
        ? ['chromium', '--new-window', 'about:blank']
        : ['foot', '--title=NixOS Terminal', '--term=xterm-256color']),
      // Web coordinates use the window geometry. MCP uses the bounding
      // rectangle of the toplevel and all of its child surfaces.
      setPointer(id, win, x, y) {
        const bounds = compositionBounds(findWindow(id).display.desktop, win);
        setPointer(id, { x: x + win.x - win.originX - bounds.x, y: y + win.y - win.originY - bounds.y }, false);
      },
      getPointer(id) {
        if (pointer?.id !== id || !pointer.automated) return;
        const { display, window: win } = findWindow(id);
        const bounds = compositionBounds(display.desktop, win);
        return { x: pointer.x + win.originX + bounds.x - win.x, y: pointer.y + win.originY + bounds.y - win.y };
      },
    });
  }
  if (!minimal) await startDisplay('', 1023, !headless, desktopMode);
  if (checkpoint?.state.detached) await startDisplay('h', detachedPort, false);
  if (native) {
    signal.throwIfAborted();
    if (checkpoint) await consumeHibernation();
    vm.start();
  }
  if (checkpoint?.state.sessions) await restoreSessions(checkpoint.state.sessions);
  if (desktopBridge) {
    closeDesktopBridge = desktopBridge.startDesktopBridge(vm.vsock, {
      findWindow, windowList, compositionBounds, isFrameSize, setPointer,
      getPointer: id => pointer?.id === id ? pointer : undefined,
    }, signal);
  }
  input?.on('line', line => {
    const event = JSON.parse(line);
    const route = findWindow(event.window);
    if (!route) return;
    // The Mac releases held inputs when a window is detached.
    const releasesInput = event.type === 'leave' || (['key', 'button'].includes(event.type) && !event.down);
    const visible = attached(route.display, event.window);
    if (visible || releasesInput) {
      const frame = frames.get(event.window);
      if (visible && event.type === 'move' && frame) {
        setPointer(event.window, { x: event.x * frame.width, y: event.y * frame.height }, false);
      } else if (visible && event.type === 'leave' && pointer?.id === event.window && !pointer.automated) {
        pointer = undefined;
      }
      handleInput(route.display.desktop, route.window, event, frame);
    }
  });

  await forwardPorts(vm, mappings(options));
  const name = managed ? basename(stateDirectory) + ' · ' : '';
  if (showFrames) frameTimer = setInterval(() => {
    if (saving || signal.aborted || process.stdout.writableNeedDrain) return;
    if (windowsChanged) {
      const windows = windowList();
      const ids = new Set(windows.map(window => window.id));
      for (const id of frames.keys()) {
        if (!ids.has(id)) forgetWindow(id);
      }
      for (const id of overrides.keys()) {
        if (!ids.has(id)) forgetWindow(id);
      }
      for (const window of windows) {
        if (window.attached) pendingFrames.add(window.id);
      }
      windowsChanged = false;
    }
    // Send at most one frame per tick. Queued surfaces take turns when more
    // than one app is drawing, and a blocked pipe drops obsolete frames.
    for (const id of pendingFrames) {
      pendingFrames.delete(id);
      const route = findWindow(id);
      if (!route || !attached(route.display, id)) continue;
      const { display, window } = route;
      const { desktop } = display;
      const bounds = compositionBounds(desktop, window);
      if (!isFrameSize(bounds.width, bounds.height)) continue;
      const { width, height, data } = desktop.screenshot({ window, scale: 1 });
      if (!isFrameSize(width, height)) continue;
      const previous = frames.get(id);
      if (!previous) process.stderr.write(`Mapped ${window.appId || 'Wayland app'} as ${id}\n`);
      frames.set(id, { x: bounds.x, y: bounds.y, width, height });
      const title = name + (display.desktopMode ? 'Computer Use · NixOS' : (window.title || window.appId || 'Linux app'));
      send({ type: 'frame', window: id, title, width, height, desktop: display.desktopMode, bytes: data.byteLength }, data);
      if (previous?.width !== width || previous?.height !== height) sendPointerPosition(id);
      break;
    }
  }, 33);
  if (managed) {
    const check = await vm.exec(minimal ? '/bin/true' : '/run/current-system/sw/bin/true', [], {
      user: 'root', cwd: '/', timeout: 90_000, signal,
    });
    if (check.exitCode !== 0) throw new Error('Guest did not finish booting');
    const record = join(stateDirectory, bootImageFile);
    await writeFile(`${record}.new`, wasmImage, { flush: true });
    await rename(`${record}.new`, record);
    closeControl = await listenRuntime({
      vm, windows: windowList, setAttached, openDetached, defaultUser: minimal ? 'root' : 'computer-use',
    });
    if (web) {
      const { listenWebRuntime } = await import('./web-server.mjs');
      closeWeb = await listenWebRuntime(web.connect);
    }
    process.on('message', message => {
      if (message.type !== 'hibernate' || saving) return;
      saving = hibernate(vm, () => ({
        cpus, memoryMiB, desktop: desktopMode, minimal, runtime: options.runtime,
        root: media?.root, ...displayState(message.automatic),
      })).then(() => {
        saved = true;
        for (const id of frames.keys()) send({ type: 'window-detached', window: id });
        process.send({ type: 'saved' });
      }, error => {
        saving = undefined;
        process.send({ type: 'save-failed', message: error.message });
      });
    });
    process.send({ type: 'ready' });
  }

  const result = await Promise.race([vm.exited, closing]);
  if (saving) await saving;
  if (!signal.aborted && !saved) {
    if (result.code !== 0) throw new Error(result.reason || `NixOS exited with code ${result.code}`);
    send({ type: 'closed' });
  }
} catch (error) {
  if (!signal.aborted) {
    const message = String(error.message ?? error).slice(-1200);
    process.stderr.write(message + '\n');
    process.send?.({ type: 'error', message });
    send({ type: 'error', message });
    process.exitCode = 1;
  }
} finally {
  clearInterval(frameTimer);
  await closeWeb?.();
  closeDesktopBridge?.();
  for (const display of displays.values()) display.desktop.dispose();
  try {
    if (vm && !saved) {
      const shutdown = minimal ? ['/bin/sh', ['-c', 'sync; poweroff -f']]
        : ['/run/current-system/sw/bin/systemctl', ['poweroff']];
      void vm.exec(...shutdown, { user: 'root', timeout: 3000 }).catch(() => {});
      await Promise.race([vm.exited, delay(6000, undefined, { ref: false })]);
      await vm.stop();
    }
  } finally {
    stop();
    input?.close();
    process.stdin.pause();
    if (process.connected) process.disconnect();
    await Promise.all([closeControl?.(), media?.close?.()]);
  }
}
