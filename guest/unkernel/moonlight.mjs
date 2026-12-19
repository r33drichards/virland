// The Unkernel guest is ARM64 on every supported host. Its own Xwayland
// supplies the screen and XTest input. No host display or device is opened.
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { randomUUID } from 'node:crypto';
import { createInterface } from 'node:readline';
import { Readable } from 'node:stream';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { fetchOver, nodeFs } from 'unkernel/node';
import { guestPath, listenControl } from './control.mjs';
import { moonlightPort } from './options.mjs';

const payload = fileURLToPath(new URL('./node_modules/.virland-moonlight/guest/', import.meta.url));
const mountPoint = '/run/virland-moonlight';
// A stable read-only mount across hibernation and relocation of the CLI.
// No user data, writable host paths or session credentials live here.
export const mounts = { [mountPoint]: { fs: nodeFs(payload), readOnly: true, inodes: 'path' } };
const address = '127.0.0.1:' + moonlightPort;
const config = {
  web_server: {
    bind_address: address, first_login_create_admin: false, first_login_assign_global_hosts: false,
    forwarded_header: { username_header: 'X-Virland-User' },
  },
  webrtc: { ice_servers: [] },
};

async function listening(vm, port, signal) {
  for (;;) {
    signal.throwIfAborted();
    try {
      const socket = await vm.connect(port, { signal });
      return await socket.close();
    } catch (error) {
      if (error.code !== 'ECONNREFUSED') throw error;
      await delay(100, undefined, { signal });
    }
  }
}

async function pair(vm, sunshine, signal) {
  async function api(path, body) {
    const response = await fetchOver(vm.connect.bind(vm), 'http://' + address + '/api/' + path, {
      signal, method: body ? 'POST' : 'GET', body: JSON.stringify(body),
      headers: { 'Content-Type': 'application/json', 'X-Virland-User': 'virland' },
    });
    if (!response.ok) throw new Error('Moonlight Web ' + path + ' returned ' + response.status);
    return response;
  }
  await Promise.all([47989, moonlightPort].map(port => listening(vm, port, signal)));
  const { host } = await (await api('host', { address: '127.0.0.1' })).json();
  const hostId = host.host_id;
  const response = await api('pair', { host_id: hostId });
  // The pairing request stays open until Sunshine accepts the PIN on stdin.
  const input = Readable.fromWeb(response.body);
  // Aborting fetch can error the body after readline has removed its
  // listeners. Keep the error local to this viewer, including during teardown.
  const lines = createInterface({ input });
  input.on('error', () => lines.close());
  let paired = false;
  for await (const line of lines) {
    const message = JSON.parse(line);
    if (message.Pin && /^\d{4}$/.test(message.Pin)) {
      const writer = sunshine.stdin.getWriter();
      try { await writer.write(message.Pin + '\n'); } finally { writer.releaseLock(); }
    } else if (message.Paired?.host_id === hostId) {
      paired = true;
      break;
    } else throw new Error('Invalid Moonlight pairing response');
  }
  if (!paired) throw new Error('Sunshine pairing failed');
  const { apps } = await (await api('apps?host_id=' + hostId)).json();
  const appId = apps.find(app => app.title === 'Desktop')?.app_id;
  if (![hostId, appId].every(Number.isInteger)) throw new Error('No Moonlight desktop');
  return { hostId, appId };
}

// The native runtime exposes the guest command channel without 9p mounts.
// Stream only the packaged binaries into the private session directory.
async function copyPayload(vm, command, directory, signal) {
  const unpack = await vm.spawn('tar', ['-xf', '-'], { ...command, cwd: directory, pty: false, signal });
  const tar = spawn('tar', ['-cf', '-', 'lib', 'sunshine', 'web-server'], {
    cwd: payload, stdio: ['ignore', 'pipe', 'inherit'], env: { ...process.env, COPYFILE_DISABLE: '1' },
  });
  try {
    const [[code], result] = await Promise.all([
      once(tar, 'close'), unpack.ended, Readable.toWeb(tar.stdout).pipeTo(unpack.stdin, { signal }),
      unpack.stdout.cancel(), unpack.stderr.cancel(),
    ]);
    if (code || result.code !== 0) throw new Error('Could not unpack the streaming bundle in the guest');
  } finally {
    if (tar.exitCode === null) tar.kill();
    await unpack.close();
  }
}

async function stream(vm, { lines, send, signal }) {
  const directory = '/tmp/virland-' + randomUUID();
  const root = vm.mount ? mountPoint : directory;
  const command = { user: 'computer-use', env: { PATH: guestPath }, cwd: '/', timeout: 15_000 };
  const children = [];
  const ended = new AbortController();
  const stop = lines.next().finally(() => ended.abort());
  const ready = AbortSignal.any([signal, ended.signal, AbortSignal.timeout(120_000)]);
  async function start(name, ...args) {
    const child = await vm.spawn(root + '/lib/ld-linux-aarch64.so.1', [
      '--library-path', root + '/lib', root + '/' + name, ...args,
    ], {
      ...command, pty: false, cwd: directory,
      env: { ...command.env, HOME: directory, XDG_RUNTIME_DIR: directory, DISPLAY: ':99' },
    });
    children.push(child);
    for (const pipe of [child.stdout, child.stderr]) {
      Readable.fromWeb(pipe).on('error', () => {}).pipe(process.stderr, { end: false });
    }
    child.ended.then(() => ended.abort(new Error(name + ' stopped')));
    return child;
  }

  try {
    // The guest's command service can become available before the desktop.
    const setup = await vm.exec('bash', ['-ec', `
      umask 077
      mkdir "$1"
      cd "$1"
      mkdir server static
      printf '%s' "$2" > server/config.json
      echo '{"env":{},"apps":[{"name":"Desktop"}]}' > apps.json
      for i in {1..200}; do
        if [[ -r /run/computer-use/session-env ]] && grep -q '/tmp/.X11-unix/X99$' /proc/net/unix; then exit 0; fi
        sleep 0.2
      done
      echo "XFCE failed to start" >&2
      exit 1
    `, 'virland', directory, JSON.stringify(config)], { ...command, signal: ready, timeout: 45_000 });
    if (setup.exitCode !== 0) throw new Error(setup.stderr || 'Could not prepare Moonlight Web');
    ready.throwIfAborted();
    if (!vm.mount) await copyPayload(vm, command, directory, ready);
    const sun = await start('sunshine', '-0', 'capture=x11', 'encoder=software', 'sw_preset=ultrafast',
      'min_threads=4', 'fec_percentage=1', 'minimum_fps_target=5', 'bind_address=127.0.0.1',
      'system_tray=disabled', 'upnp=disabled', 'controller=disabled', 'stream_audio=disabled',
      'file_apps=' + directory + '/apps.json');
    await start('web-server');
    await send(await pair(vm, sun, ready));
    // The private supervisor socket owns both processes until the viewer
    // disconnects. End the commands before allowing a hibernation snapshot.
    await Promise.race([stop, ...children.map(child => child.ended)]);
  } finally {
    for (const child of children) child.kill('SIGKILL');
    await Promise.allSettled(children.map(child => child.ended));
    await vm.exec('rm', ['-rf', '--', directory], command).catch(() => {});
  }
}

export function listenMoonlight(vm) {
  return listenControl('moonlight.sock', async (request, connection) => {
    if (request.type !== 'stream') throw new Error('Unexpected Moonlight request');
    await stream(vm, connection);
  });
}
