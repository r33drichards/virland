import { namePattern, parseCommand } from './idl.mjs';
import { execFile, spawn, spawnSync } from 'node:child_process';
import { randomUUID } from 'node:crypto';
import { once } from 'node:events';
import { existsSync } from 'node:fs';
import { mkdir, mkdtemp, readFile, readdir, realpath, rename, rm, stat, writeFile } from 'node:fs/promises';
import { createServer } from 'node:net';
import { homedir } from 'node:os';
import { basename, join, resolve } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';
import { connectControl, controlSocket, messages, sendMessage } from './control.mjs';
import { dataLockFile, diskTools, spawnDetached, withFlock } from './host.mjs';
import { pullGuestImage } from './registry.mjs';
import { checkGuestImage } from './image.mjs';
import { bootImageFile, dataDiskFile, defaults, hostPorts, linuxHost as linux, nodeDefaults, parseOptions, sleepDirectory } from './options.mjs';

const repo = fileURLToPath(new URL('../../', import.meta.url));
const build = join(repo, 'build/unkernel');
const invocationDirectory = process.cwd();
const installed = Boolean(process.env.VIRLAND_APP || process.env.VIRLAND_INSTALLED);
const defaultState = installed
  ? join(process.env.XDG_STATE_HOME || join(homedir(), '.local/state'), 'virland')
  : join(repo, '.state/unkernel');
const stateRoot = resolve(process.env.VIRLAND_STATE_DIR || defaultState);
const app = process.env.VIRLAND_APP || join(build, 'Virland Unkernel.app');
const guestImage = process.env.VIRLAND_GUEST_IMAGE
  ? resolve(process.env.VIRLAND_GUEST_IMAGE)
  : join(build, 'computer-use-image/computer-use.wasm');
const binary = join(app, 'Contents/MacOS/virland-unkernel-host');
const disks = diskTools(binary);
const prepareScript = join(repo, 'scripts/start-unkernel.sh');
const guestScript = fileURLToPath(new URL('./supervisor.mjs', import.meta.url));
const registry = 'instances';
const snapshotVersion = 2;
const execute = promisify(execFile);

function instanceName(name) {
  if (!namePattern.test(name ?? '')) throw new Error('Use an instance name of 1–32 lowercase letters, digits or hyphens, starting with a letter or digit');
  return name;
}

function instancePath(name) {
  return join(registry, instanceName(name));
}

function snapshotPath(name, label) {
  return join(stateRoot, 'snapshots', name, label);
}

async function loadConfig(name, missingOk = false) {
  try {
    const config = JSON.parse(await readFile(join(instancePath(name), 'config.json'), 'utf8'));
    return { ...nodeDefaults, ...config, name, ...(linux ? { headless: true } : {}) };
  } catch (error) {
    if (missingOk && error.code === 'ENOENT') return null;
    if (error.code === 'ENOENT') throw new Error(`No instance named "${name}"`);
    throw error;
  }
}

async function configs({ live = false, skipUnavailable = false } = {}) {
  const entries = await readdir(registry, { withFileTypes: true });
  const found = await Promise.all(entries.filter(entry => entry.isDirectory() && namePattern.test(entry.name))
    .sort((a, b) => a.name.localeCompare(b.name)).map(async entry => {
      try {
        const config = await loadConfig(entry.name, true);
        return live && config ? await inspect(config) : config;
      } catch (error) {
        // A supervisor can exit during discovery. Omit it until the next
        // poll, but never return incomplete inventory for capacity checks.
        if (skipUnavailable) return null;
        throw error;
      }
    }));
  return found.filter(Boolean);
}

async function withRegistryLock(action) {
  if (linux) return withFlock(join(registry, '.registry.lock'), 15, 'Another command is changing the registry', action);
  // shlock supplies atomic acquisition and reclaims the lock if a CLI
  // process died. The managed guests keep their own disk flock.
  const path = join(registry, '.lock');
  const deadline = Date.now() + 15_000;
  for (;;) {
    const result = spawnSync('/usr/bin/shlock', ['-f', path, '-p', String(process.pid)]);
    if (result.error) throw result.error;
    if (result.status === 0) break;
    if (Date.now() >= deadline) throw new Error('Another Virland command is changing the instance registry');
    await delay(150);
  }
  try {
    return await action();
  } finally {
    await rm(path, { force: true });
  }
}

async function controlRequest(name, type, fields = {}, timeout = 5000) {
  let socket;
  try {
    socket = await connectControl(join(instancePath(name), controlSocket));
  } catch (error) {
    if (error.code === 'ENOENT' || error.code === 'ECONNREFUSED') return null;
    throw error;
  }
  const signal = AbortSignal.timeout(timeout);
  const reader = messages(socket);
  signal.addEventListener('abort', () => socket.destroy(), { once: true });
  try {
    await sendMessage(socket, { type, ...fields }, signal);
    for await (const line of reader) {
      const response = JSON.parse(line);
      if (response.type === 'error') {
        if (response.message === 'Unknown Virland control request' && ['detach', 'open-detached'].includes(type)) {
          throw new Error(`Restart "${name}" with the updated Virland CLI to use this command`);
        }
        throw new Error(response.message);
      }
      return response;
    }
    if (signal.aborted) throw new Error(`Timed out waiting for "${name}" to respond`);
    throw new Error(`No response from "${name}"`);
  } finally {
    socket.destroy();
  }
}

function mcpUrl(config) {
  return `http://127.0.0.1:${config.mcpPort}/mcp`;
}

function webUrl(config) {
  return config.webPort ? `http://127.0.0.1:${config.webPort}/desktop` : null;
}

function endpoints(config) {
  return mcpUrl(config) + (config.webPort ? `\nDesktop ${webUrl(config)}` : '');
}

function hasCheckpoint(name) {
  return existsSync(join(instancePath(name), sleepDirectory));
}

function requireCold(name) {
  if (hasCheckpoint(name)) throw new Error(`Resume "${name}" with start and shut it down with stop first. Its disk belongs to a hibernated VM`);
}

// Keep the configured web port reserved even while an old rootless
// checkpoint must resume without streaming. Switch to XFCE on cold boot.
function runtimeConfig(config, live) {
  if (!config.webPort || config.desktop) return config;
  if (live?.options) return { ...config, desktop: live.options.desktop, webPort: live.options.webPort };
  return hasCheckpoint(config.name) ? { ...config, webPort: 0 } : { ...config, desktop: true };
}

async function inspect(config) {
  const live = await controlRequest(config.name, 'status');
  config = runtimeConfig(config, live);
  return {
    ...config,
    state: live?.phase ?? (hasCheckpoint(config.name) ? 'hibernated' : 'stopped'),
    listening: Boolean(live && live.phase !== 'stopping'),
    mcp: mcpUrl(config),
    web: webUrl(config),
    directory: join(stateRoot, instancePath(config.name)),
  };
}

async function portAvailable(port) {
  const server = createServer();
  try {
    server.listen({ host: '127.0.0.1', port, exclusive: true });
    await once(server, 'listening');
    return true;
  } catch (error) {
    if (error.code === 'EADDRINUSE') return false;
    throw error;
  } finally {
    await new Promise(resolve => server.close(resolve));
  }
}

async function choosePorts(config) {
  const ports = new Set((await configs()).filter(other => other.name !== config.name).flatMap(hostPorts));
  for (const port of hostPorts(config)) {
    if (ports.has(port)) throw new Error(`Host port ${port} is assigned to another instance`);
    ports.add(port);
  }
  if (config.mcpPort !== undefined) return config;
  for (let port = defaults.mcpPort; port <= 65535; port++) {
    if (!ports.has(port) && await portAvailable(port)) return { ...config, mcpPort: port };
  }
  throw new Error('Could not find a free MCP port');
}

async function saveConfig(config, creating) {
  const directory = instancePath(config.name);
  const data = JSON.stringify(config, null, 2) + '\n';
  if (creating) {
    const temporary = await mkdtemp(join(registry, '.new-'));
    try {
      await writeFile(join(temporary, 'config.json'), data);
      await rename(temporary, directory);
    } finally {
      await rm(temporary, { recursive: true, force: true });
    }
  } else {
    const temporary = join(directory, `.config-${randomUUID()}`);
    try {
      await writeFile(temporary, data);
      await rename(temporary, join(directory, 'config.json'));
    } finally {
      await rm(temporary, { force: true });
    }
  }
}

async function prepareDiskTools() {
  if (!installed && !linux) await execute(prepareScript, ['--prepare-host'], { cwd: repo });
}

async function pinWasmImage(image, minimal) {
  const source = await realpath(image);
  if (!minimal) await checkGuestImage(source);
  const imageDirectory = join(stateRoot, 'images');
  await mkdir(imageDirectory, { recursive: true });
  const images = await realpath(imageDirectory);
  const store = /^(\/nix\/store\/[^/]+)\//.exec(source);
  if (store) {
    // Nix registers the root by its absolute location. Keep it outside
    // snapshot and instance directories, which can be renamed.
    const root = join(images, basename(store[1]));
    if (!existsSync(root)) await execute('nix-store', ['--realise', store[1], '--add-root', root]);
    return source;
  }
  if (source.startsWith(images + '/')) return source;
  const directory = await mkdtemp(join(images, 'local-'));
  const copy = join(directory, basename(source));
  try {
    await disks.clone(source, copy);
    return copy;
  } catch (error) {
    await rm(directory, { recursive: true, force: true });
    throw error;
  }
}

async function takeSnapshot(name, label) {
  await withRegistryLock(async () => {
    const config = await loadConfig(name);
    if (await controlRequest(name, 'status')) throw new Error(`Stop "${name}" before taking a disk snapshot`);
    requireCold(name);
    const destination = snapshotPath(name, label);
    if (existsSync(destination)) throw new Error(`Snapshot "${name}/${label}" already exists`);
    const directory = join(stateRoot, instancePath(name));
    const disk = join(directory, dataDiskFile);
    if (!existsSync(disk)) throw new Error(`Start and stop "${name}" once to initialize its disk`);
    const lastBoot = await readFile(join(directory, bootImageFile), 'utf8').catch(error => {
      if (error.code !== 'ENOENT') throw error;
      return config.wasmImage;
    });
    if (!lastBoot) throw new Error(`Start and stop "${name}" with a Wasm image before taking a snapshot`);
    await prepareDiskTools();
    const wasmImage = await pinWasmImage(lastBoot, config.minimal);
    if (wasmImage !== config.wasmImage) delete config.image;
    const parent = join(stateRoot, 'snapshots', name);
    await mkdir(parent, { recursive: true });
    const temporary = await mkdtemp(join(parent, '.new-'));
    try {
      await disks.cloneGuest(disk, join(temporary, dataDiskFile));
      const snapshot = { version: snapshotVersion, createdAt: new Date().toISOString(), config: { ...config, wasmImage } };
      await writeFile(join(temporary, 'snapshot.json'), JSON.stringify(snapshot, null, 2) + '\n');
      await rename(temporary, destination);
    } finally {
      await rm(temporary, { recursive: true, force: true });
    }
    console.log(`Saved snapshot ${name}/${label}`);
  });
}

async function loadSnapshot(name, label) {
  try {
    const snapshot = JSON.parse(await readFile(join(snapshotPath(name, label), 'snapshot.json'), 'utf8'));
    return { ...snapshot, name, label };
  } catch (error) {
    if (error.code === 'ENOENT') throw new Error(`No snapshot named "${name}/${label}"`);
    throw error;
  }
}

async function listSnapshots(name, json) {
  const entries = await readdir(join(stateRoot, 'snapshots', name), { withFileTypes: true }).catch(error => {
    if (error.code === 'ENOENT') return [];
    throw error;
  });
  const saved = await Promise.all(entries.filter(entry => entry.isDirectory() && namePattern.test(entry.name))
    .map(entry => loadSnapshot(name, entry.name)));
  const snapshots = saved.filter(snapshot => snapshot.version === snapshotVersion);
  snapshots.sort((a, b) => b.createdAt.localeCompare(a.createdAt) || a.label.localeCompare(b.label));
  if (json) console.log(JSON.stringify(snapshots, null, 2));
  else {
    console.log('LABEL\tCREATED');
    for (const snapshot of snapshots) console.log(`${snapshot.label}\t${snapshot.createdAt}`);
  }
}

async function restoreSnapshot(name, label, input, guestArgs) {
  const fork = Boolean(input.as);
  const target = fork ? instanceName(input.as) : name;
  await withRegistryLock(async () => {
    const snapshot = await loadSnapshot(name, label);
    if (snapshot.version !== snapshotVersion || typeof snapshot.config?.wasmImage !== 'string') {
      throw new Error(`Snapshot "${name}/${label}" requires the version ${snapshotVersion} Wasm format`);
    }
    const directory = join(stateRoot, instancePath(target));
    const replacing = existsSync(directory);
    if (fork && replacing) throw new Error(`"${target}" already exists`);
    if (replacing) {
      await loadConfig(target);
      requireCold(target);
      if (await controlRequest(target, 'status')) throw new Error(`Stop "${target}" before restoring a disk snapshot`);
    }
    const base = {
      ...nodeDefaults, ...snapshot.config, ...(linux ? { headless: true } : {}), name: target,
      ...(fork ? { mcpPort: undefined, webPort: 0, forwards: [] } : {}),
    };
    const config = await choosePorts(parseOptions(guestArgs, base));
    await prepareDiskTools();
    config.wasmImage = await pinWasmImage(config.wasmImage, config.minimal);
    const archives = join(stateRoot, 'deleted');
    if (replacing) await mkdir(archives, { recursive: true });
    const temporary = await mkdtemp(replacing ? join(archives, `${target}-before-restore-`) : join(stateRoot, registry, '.new-'));
    const staged = await stat(temporary, { bigint: true });
    try {
      const disk = join(snapshotPath(name, label), dataDiskFile);
      await disks.clone(disk, join(temporary, dataDiskFile));
      await writeFile(join(temporary, 'config.json'), JSON.stringify(config, null, 2) + '\n');
      if (replacing) await disks.swapGuest(directory, temporary);
      else await rename(temporary, directory);
    } finally {
      // After a successful swap the staging path contains the previous guest.
      const remaining = await stat(temporary, { bigint: true }).catch(error => {
        if (error.code === 'ENOENT') return null;
        throw error;
      });
      if (remaining?.ino === staged.ino && remaining.dev === staged.dev) {
        await rm(temporary, { recursive: true, force: true });
      }
    }
    console.log(`${target} restored from ${name}/${label}. MCP ${endpoints(config)}`);
    if (replacing) console.log(`Previous state archived at ${temporary}`);
  });
}

function cliOptions(options) {
  return [
    '--managed', '--mcp-port', String(options.mcpPort), '--runtime', options.runtime,
    ...(options.webPort ? ['--web-port', String(options.webPort)] : []),
    '--cpus', String(options.cpus), '--memory-mib', String(options.memoryMiB),
    ...(options.minimal ? ['--minimal'] : []),
    ...(options.idleTimeoutMs ? ['--idle-timeout', (options.idleTimeoutMs / 1000) + 's'] : []),
    ...(options.desktop ? ['--desktop'] : []),
    ...(options.headless ? ['--headless'] : []),
    ...options.forwards.flatMap(([host, guest]) => ['--forward', `${host}:${guest}`]),
  ];
}

async function startProcess(config, image, onDemand) {
  const directory = join(stateRoot, instancePath(config.name));
  if (config.baseImage !== undefined) throw new Error(`"${config.name}" uses a legacy instance format. Virland requires a Wasm guest image`);
  if (!config.minimal) await checkGuestImage(image);
  const argv = [process.execPath, guestScript, await realpath(image), directory, ...cliOptions(config)];
  if (onDemand) argv.push('--on-demand');
  const log = join(directory, 'guest.log');
  if (linux) {
    return withFlock(join(directory, dataLockFile), 0, 'This guest data disk is already in use.',
      fd => spawnDetached(process.execPath, argv.slice(1), log, [fd]));
  }
  if (!config.minimal) {
    try {
      const activation = config.headless ? ['-g'] : [];
      await execute('/usr/bin/open', ['-n', ...activation, '--stderr', log, app, '--args', ...argv]);
      return;
    } catch (error) {
      if (!config.headless) throw error;
    }
  }
  // A headless instance can also boot without a macOS graphical login.
  await spawnDetached(binary, ['--guest', ...argv], log);
}

async function start(name, onDemand) {
  const config = await withRegistryLock(async () => {
    const stored = await loadConfig(name);
    const current = await controlRequest(name, 'status');
    const config = runtimeConfig(stored, current);
    if (current?.phase === 'stopping') throw new Error(`"${name}" is shutting down`);
    if (current) return config;
    for (const port of hostPorts(config)) {
      if (!await portAvailable(port)) throw new Error(`Host port ${port} is already in use`);
    }
    const restoring = hasCheckpoint(name);
    let image = restoring
      ? await readFile(join(instancePath(name), bootImageFile), 'utf8')
      : config.wasmImage ?? guestImage;
    if (!installed) {
      const prepare = config.minimal ? '--prepare-minimal' : config.webPort ? '--prepare-web' : '--prepare';
      const buildProcess = spawn(prepareScript, [prepare], {
        cwd: repo,
        stdio: 'inherit',
        env: { ...process.env, VIRLAND_GUEST_IMAGE: image, VIRLAND_PREPARE_RUNTIME: config.runtime },
      });
      const [code] = await once(buildProcess, 'exit');
      if (code !== 0) throw new Error('Could not prepare the Virland host and guest image');
    }
    if (config.runtime === 'clever-wasm') {
      const { checkCleverHost } = await import('./clever.mjs');
      await checkCleverHost();
    }
    if (config.minimal && !config.wasmImage && !restoring) {
      image = fileURLToPath(import.meta.resolve('unkernel/unkernel.wasm'));
    }
    if (linux && installed && image === guestImage && !existsSync(image)) {
      throw new Error('Use --image REF, --wasm-image PATH or create a --minimal instance');
    }
    await startProcess(config, image, onDemand);
    for (let attempt = 0; attempt < 50; attempt++) {
      if (await controlRequest(name, 'status')) return config;
      await delay(200);
    }
    throw new Error(`"${name}" did not launch. See ${join(stateRoot, instancePath(name), 'guest.log')}`);
  });
  // A slow resume must not hold the global registry lock.
  const deadline = Date.now() + 180_000;
  for (;;) {
    const current = await controlRequest(name, 'status');
    if (onDemand && current && current.phase !== 'stopping') {
      console.log(`${name} is listening at ${endpoints(config)}`);
      return;
    }
    if (current?.phase === 'running') break;
    if (['sleeping', 'waiting', 'hibernating'].includes(current?.phase)) {
      const response = await controlRequest(name, 'wake', {}, 300_000);
      if (response?.phase !== 'running') throw new Error(`Could not wake "${name}"`);
      break;
    }
    if (!current || current.phase === 'stopping' || Date.now() >= deadline) {
      throw new Error(`"${name}" did not finish booting. See ${join(stateRoot, instancePath(name), 'guest.log')}`);
    }
    await delay(300);
  }
  console.log(`${name} is running. MCP ${endpoints(config)}`);
}

async function stop(name) {
  if (!await controlRequest(name, 'stop')) return;
  // A stop during a commit waits for the checkpoint to finish.
  const deadline = Date.now() + 180_000;
  while (Date.now() < deadline) {
    // Check only that the listener is gone. A status exchange can be
    // reset between connect and read when a sleeping supervisor exits.
    try {
      const socket = await connectControl(join(instancePath(name), controlSocket));
      socket.destroy();
    } catch (error) {
      if (error.code === 'ENOENT' || error.code === 'ECONNREFUSED') return;
      if (error.code !== 'ECONNRESET') throw error;
    }
    await delay(250);
  }
  throw new Error(`"${name}" is still shutting down`);
}

async function execGuest(name, { argv, tty = false, user, cwd }) {
  if (tty && !process.stdin.isTTY) throw new Error('-t requires a terminal');
  const options = { type: 'exec', tty, user, cwd, argv: argv.length ? argv : ['/bin/sh'],
    cols: process.stdout.columns, rows: process.stdout.rows };
  const status = await controlRequest(name, 'status');
  if (!status || status.phase === 'stopping') throw new Error(`"${name}" is not running`);
  const socket = await connectControl(join(instancePath(name), controlSocket));
  const controller = new AbortController();
  const { signal } = controller;
  const reader = messages(socket);
  let interrupted = false;
  const raw = process.stdin.isRaw;
  const send = message => sendMessage(socket, message, signal);
  const onClose = () => controller.abort();
  const onSignal = () => {
    interrupted = true;
    socket.destroy();
  };
  const onInput = async bytes => {
    process.stdin.pause();
    try { await send({ type: 'input', data: bytes.toString('base64') }); }
    catch { socket.destroy(); }
    if (!signal.aborted) process.stdin.resume();
  };
  const onEof = () => { void send({ type: 'eof' }).catch(() => {}); };
  const onResize = () => {
    void send({ type: 'resize', cols: process.stdout.columns, rows: process.stdout.rows }).catch(() => {});
  };

  socket.on('close', onClose);
  process.on('SIGINT', onSignal);
  process.on('SIGTERM', onSignal);
  try {
    await send(options);
    if (options.tty) {
      process.stdin.setRawMode(true);
      process.stdout.on('resize', onResize);
    }
    if (options.tty || !process.stdin.isTTY) {
      process.stdin.on('data', onInput);
      process.stdin.once('end', onEof);
    } else onEof();
    for await (const line of reader) {
      const response = JSON.parse(line);
      if (response.type === 'exit') {
        process.exitCode = response.code;
        return;
      }
      if (response.type === 'error') throw new Error(response.message);
      const output = response.type === 'stderr' ? process.stderr : process.stdout;
      if (!output.write(Buffer.from(response.data, 'base64'))) await once(output, 'drain');
    }
    if (!interrupted) throw new Error('Guest command disconnected without an exit status');
    process.exitCode = 130;
  } finally {
    if (options.tty) process.stdin.setRawMode(raw);
    process.stdin.removeListener('data', onInput);
    process.stdin.removeListener('end', onEof);
    process.stdin.pause();
    process.stdout.removeListener('resize', onResize);
    process.removeListener('SIGINT', onSignal);
    process.removeListener('SIGTERM', onSignal);
    socket.destroy();
  }
}

async function main(argv) {
  const { command, input, guestArgs, help } = parseCommand(argv);
  if (help) return console.log(help);
  // Never pass the MCP bearer token to Agentgateway, host tools or guest supervisors.
  const mcpToken = process.env.VIRLAND_MCP_TOKEN;
  delete process.env.VIRLAND_MCP_TOKEN;
  if (command === 'http' || (command === 'mcp' && input.hostOnly)) {
    const { serve } = await import('./servers.mjs');
    return serve(command, input);
  }
  if (!(linux && ['arm64', 'x64'].includes(process.arch)) && !(process.platform === 'darwin' && process.arch === 'arm64')) {
    throw new Error('Virland requires an Apple Silicon Mac or x86-64/ARM64 Linux');
  }
  process.umask(0o077);
  await mkdir(join(stateRoot, registry), { recursive: true });
  process.chdir(stateRoot);
  if (command === 'mcp') {
    const { serveGateway } = await import('./gateway.mjs');
    const executable = process.env.VIRLAND_AGENTGATEWAY || (installed
      ? fileURLToPath(new URL('../agentgateway', import.meta.url))
      : join(repo, 'build/agentgateway/agentgateway'));
    const listener = input.transport === 'http' ? {
      bindAddress: input.bindAddress, port: input.port ?? 8788, token: mcpToken,
      tls: input.tlsCert ? {
        cert: resolve(invocationDirectory, input.tlsCert),
        key: resolve(invocationDirectory, input.tlsKey),
      } : undefined,
    } : undefined;
    return serveGateway(resolve(invocationDirectory, executable), invocationDirectory,
      () => configs({ live: true, skipUnavailable: true }), listener, input.toolMode);
  }
  if (command === 'host_resources') {
    const { hostResources } = await import('./resources.mjs');
    const instances = await configs({ live: true });
    console.log(JSON.stringify(await hostResources(stateRoot, instances), null, 2));
    return;
  }
  if (command === 'list') {
    const instances = await configs({ live: true });
    if (input.json) console.log(JSON.stringify(instances, null, 2));
    else {
      console.log('NAME\tSTATE\tMCP\tWEB');
      for (const instance of instances) {
        console.log(`${instance.name}\t${instance.state}\t${instance.mcp}\t${instance.web ?? '-'}`);
      }
    }
    return;
  }
  const name = instanceName(input.name);
  if (command === 'snapshots') return listSnapshots(name, input.json);
  if (command === 'snapshot' || command === 'restore') {
    const label = input.label;
    if (!namePattern.test(label ?? '')) {
      throw new Error('Use a snapshot label of 1–32 lowercase letters, digits or hyphens, starting with a letter or digit');
    }
    if (command === 'restore') return restoreSnapshot(name, label, input, guestArgs);
    return takeSnapshot(name, label);
  }
  if (command === 'create' || command === 'update') {
    const creating = command === 'create';
    if (input.image && input.wasmImage) throw new Error('Choose only one of --image and --wasm-image');

    async function settings() {
      if (creating && existsSync(instancePath(name))) throw new Error(`"${name}" already exists`);
      const base = creating ? { ...defaults, name, mcpPort: undefined } : await loadConfig(name);
      if (!creating && await controlRequest(name, 'status')) throw new Error(`Stop "${name}" before updating it`);
      if (!creating) requireCold(name);
      const config = parseOptions(guestArgs, base);
      if (config.minimal && (input.image || input.wasmImage)) throw new Error('A minimal guest uses the bundled kernel');
      return config;
    }

    // A multi-GiB pull must not hold the lock for all instances. Recheck
    // the current settings and instance state under the lock before saving.
    let pulled;
    if (input.image) {
      await settings();
      pulled = await pullGuestImage(stateRoot, input.image);
    }
    await withRegistryLock(async () => {
      const config = await choosePorts(await settings());
      if (pulled) Object.assign(config, pulled);
      if (input.wasmImage) {
        config.wasmImage = resolve(invocationDirectory, input.wasmImage);
        await checkGuestImage(config.wasmImage);
        delete config.image;
      }
      if (creating && linux && !config.minimal && process.env.VIRLAND_GUEST_IMAGE) config.wasmImage ??= guestImage;
      await saveConfig(config, creating);
      console.log(`${name} ${creating ? 'created' : 'updated'}. MCP ${endpoints(config)}`);
    });
    return;
  }
  if (command === 'exec') {
    await loadConfig(name);
    return execGuest(name, input);
  }
  if (command === 'open') {
    if ((await loadConfig(name)).minimal) throw new Error('A minimal guest has no desktop. Use exec instead');
    if (input.headless) {
      const response = await controlRequest(name, 'open-detached', { argv: input.argv }, 300_000);
      if (!response) throw new Error(`"${name}" is not running`);
      return;
    }
    return execGuest(name, { user: 'root', argv: ['/run/current-system/sw/bin/virland-open', ...input.argv] });
  }
  if (command === 'windows') {
    const config = await loadConfig(name);
    const response = await controlRequest(name, 'windows');
    const windows = (response?.windows ?? []).map(window => ({
      ...window,
      attached: window.attached ?? !config.headless,
    }));
    if (input.json) console.log(JSON.stringify(windows, null, 2));
    else {
      console.log('ID\tSTATE\tAPP\tTITLE');
      for (const { id, attached, appId, title } of windows) {
        console.log([id, attached ? 'attached' : 'detached', appId, title]
          .map(cell => cell.replace(/\p{Cc}/gu, ' ')).join('\t'));
      }
    }
    return;
  }
  if (['attach', 'detach'].includes(command)) {
    if (linux) throw new Error('Native windows require an Apple Silicon Mac');
    await loadConfig(name);
    const response = await controlRequest(name, command === 'detach' ? 'detach' : 'connect', { window: input.windowId });
    if (!response) throw new Error(`"${name}" is not running`);
    return;
  }
  switch (command) {
    case 'inspect':
      console.log(JSON.stringify(await inspect(await loadConfig(name)), null, 2));
      break;
    case 'start':
      await start(name, input.onDemand);
      break;
    case 'hibernate':
      await loadConfig(name);
      if (!await controlRequest(name, 'hibernate', {}, 180_000)) throw new Error(`"${name}" is not running`);
      console.log(`${name} hibernated. Listening for connections.`);
      break;
    case 'stop':
    case 'delete':
      await withRegistryLock(async () => {
        await loadConfig(name);
        await stop(name);
        const directory = join(stateRoot, instancePath(name));
        const hasDiskLock = existsSync(join(directory, dataLockFile));
        if (hasDiskLock || command === 'delete') await prepareDiskTools();
        if (command === 'stop') {
          if (hasDiskLock) await disks.waitForGuest(directory);
          console.log(`${name} stopped`);
          return;
        }
        await mkdir('deleted', { recursive: true });
        const archive = join(stateRoot, 'deleted', `${name}-${randomUUID()}`);
        await disks.archiveGuest(directory, archive);
        console.log(`${name} deleted. State archived at ${archive}`);
      });
      break;
    default:
      throw new Error(`Unknown command: ${command}`);
  }
}

try {
  await main(process.argv.slice(2));
} catch (error) {
  console.error(error.stderr?.trim() || `virland: ${error.message}`);
  process.exitCode = 1;
}
