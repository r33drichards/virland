import { execFile, spawn, spawnSync } from 'node:child_process';
import { randomUUID } from 'node:crypto';
import { once } from 'node:events';
import { existsSync } from 'node:fs';
import { mkdir, mkdtemp, open, readFile, readdir, rename, rm, writeFile } from 'node:fs/promises';
import { createServer } from 'node:net';
import { homedir } from 'node:os';
import { join, resolve } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';
import { connectControl, controlSocket, messages, sendMessage } from './control.mjs';
import { defaults, mappings, parseOptions } from './options.mjs';

const repo = fileURLToPath(new URL('../../', import.meta.url));
const build = join(repo, 'build/unkernel');
const installed = Boolean(process.env.VIRLAND_APP && process.env.VIRLAND_GUEST_IMAGE);
const defaultState = installed
  ? join(process.env.XDG_STATE_HOME || join(homedir(), '.local/state'), 'virland')
  : join(repo, '.state/unkernel');
const stateRoot = resolve(process.env.VIRLAND_STATE_DIR || defaultState);
const app = process.env.VIRLAND_APP || join(build, 'Virland Unkernel.app');
const guestImage = process.env.VIRLAND_GUEST_IMAGE || join(build, 'computer-use-image/computer-use.ext4');
const binary = join(app, 'Contents/MacOS/virland-unkernel-host');
const prepareScript = join(repo, 'scripts/start-unkernel.sh');
const guestScript = fileURLToPath(new URL('./guest.mjs', import.meta.url));
const registry = 'instances';
const namePattern = /^[a-z0-9][a-z0-9-]{0,31}$/;
const execute = promisify(execFile);

function usage() {
  console.log(`Usage: virland COMMAND

  create NAME [OPTIONS]             Register an instance
  list [--json]                     List instances and MCP endpoints
  inspect NAME                      Show settings, state path and live status as JSON
  update NAME [OPTIONS]             Update a stopped instance
  start NAME                        Boot an instance
  stop NAME                         Shut down an instance
  delete NAME                       Stop and archive an instance directory
  exec NAME [-t] [--user USER] [--cwd DIR] [--] COMMAND [ARG...]

Options for create and update
  --mcp-port PORT                   Host port, assigned automatically on create
  --forward HOST:GUEST              Set extra forwards, repeat for multiple ports
  --clear-forwards                  Remove extra forwards
  --cpus N  --memory-mib N          Guest resources
  --headless | --gui                Enable or omit the native windows
  --desktop | --rootless            XFCE desktop or per-app windows

Exec streams stdin, stdout and stderr and returns the guest exit code.
Use exec NAME -t for an interactive guest shell.`);
}

function instanceName(name) {
  if (!namePattern.test(name ?? '')) throw new Error('Use an instance name of 1–32 lowercase letters, digits or hyphens, starting with a letter or digit');
  return name;
}

function instancePath(name) {
  return join(registry, instanceName(name));
}

async function loadConfig(name, missingOk = false) {
  try {
    const config = JSON.parse(await readFile(join(instancePath(name), 'config.json'), 'utf8'));
    return { ...config, name };
  } catch (error) {
    if (missingOk && error.code === 'ENOENT') return null;
    if (error.code === 'ENOENT') throw new Error(`No instance named "${name}"`);
    throw error;
  }
}

async function configs() {
  const entries = await readdir(registry, { withFileTypes: true });
  const found = await Promise.all(entries.filter(entry => entry.isDirectory() && namePattern.test(entry.name))
    .sort((a, b) => a.name.localeCompare(b.name)).map(entry => loadConfig(entry.name, true)));
  return found.filter(Boolean);
}

async function withRegistryLock(action) {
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

async function controlRequest(name, type) {
  let socket;
  try {
    socket = await connectControl(join(instancePath(name), controlSocket));
  } catch (error) {
    if (error.code === 'ENOENT' || error.code === 'ECONNREFUSED') return null;
    throw error;
  }
  const signal = AbortSignal.timeout(5000);
  const reader = messages(socket);
  signal.addEventListener('abort', () => socket.destroy(), { once: true });
  try {
    await sendMessage(socket, { type }, signal);
    for await (const line of reader) {
      const response = JSON.parse(line);
      if (response.type === 'error') throw new Error(response.message);
      return response;
    }
    throw new Error(`No response from "${name}"`);
  } finally {
    socket.destroy();
  }
}

function mcpUrl(config) {
  return `http://127.0.0.1:${config.mcpPort}/mcp`;
}

async function inspect(config) {
  const live = await controlRequest(config.name, 'status');
  return {
    ...config,
    state: live?.phase ?? 'stopped',
    mcp: mcpUrl(config),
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
  const ports = new Set((await configs()).filter(other => other.name !== config.name)
    .flatMap(other => mappings(other).map(([port]) => port)));
  for (const [port] of mappings(config)) {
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

function cliOptions(options) {
  return [
    '--managed', '--mcp-port', String(options.mcpPort),
    '--cpus', String(options.cpus), '--memory-mib', String(options.memoryMiB),
    ...(options.desktop ? ['--desktop'] : []),
    ...(options.headless ? ['--headless'] : []),
    ...options.forwards.flatMap(([host, guest]) => ['--forward', `${host}:${guest}`]),
  ];
}

async function startProcess(config) {
  const directory = join(stateRoot, instancePath(config.name));
  const argv = [process.execPath, guestScript, guestImage, directory, ...cliOptions(config)];
  const log = join(directory, 'guest.log');
  if (config.headless) {
    const file = await open(log, 'a');
    try {
      const child = spawn(binary, ['--guest', ...argv], { detached: true, stdio: ['ignore', 'ignore', file.fd] });
      await once(child, 'spawn');
      child.unref();
    } finally {
      await file.close();
    }
  } else {
    await execute('/usr/bin/open', ['-n', '--stderr', log, app, '--args', ...argv]);
  }
}

async function start(name) {
  const config = await withRegistryLock(async () => {
    const config = await loadConfig(name);
    const current = await controlRequest(name, 'status');
    if (current?.phase === 'stopping') throw new Error(`"${name}" is shutting down`);
    if (current) return config;
    for (const [port] of mappings(config)) {
      if (!await portAvailable(port)) throw new Error(`Host port ${port} is already in use`);
    }
    if (!installed) {
      const buildProcess = spawn(prepareScript, ['--prepare'], { cwd: repo, stdio: 'inherit' });
      const [code] = await once(buildProcess, 'exit');
      if (code !== 0) throw new Error('Could not prepare the Virland host and guest image');
    }
    await startProcess(config);
    for (let attempt = 0; attempt < 50; attempt++) {
      if (await controlRequest(name, 'status')) return config;
      await delay(200);
    }
    throw new Error(`"${name}" did not launch. See ${join(stateRoot, instancePath(name), 'guest.log')}`);
  });
  const deadline = Date.now() + 110_000;
  for (;;) {
    const current = await controlRequest(name, 'status');
    if (current?.phase === 'running') break;
    if (!current || current.phase === 'stopping' || Date.now() >= deadline) {
      throw new Error(`"${name}" did not finish booting. See ${join(stateRoot, instancePath(name), 'guest.log')}`);
    }
    await delay(300);
  }
  console.log(`${name} is running. MCP ${mcpUrl(config)}`);
}

async function stop(name) {
  if (!await controlRequest(name, 'stop')) return;
  for (let attempt = 0; attempt < 60; attempt++) {
    if (!await controlRequest(name, 'status')) return;
    await delay(250);
  }
  throw new Error(`"${name}" is still shutting down`);
}

function execOptions(args) {
  const options = { type: 'exec', tty: false };
  while (args.length) {
    if (args[0] === '--') { args.shift(); break; }
    if (!args[0].startsWith('-')) break;
    const flag = args.shift();
    if (flag === '-t' || flag === '--tty') options.tty = true;
    else if (flag === '--user' || flag === '--cwd') {
      const value = args.shift();
      if (!value || value.startsWith('--')) throw new Error(`Missing argument for ${flag}`);
      options[flag.slice(2)] = value;
    } else throw new Error(`Unknown exec option: ${flag}`);
  }
  if (!args.length && !options.tty) throw new Error('Pass a guest command or use -t for a shell');
  if (options.tty && !process.stdin.isTTY) throw new Error('-t requires a terminal');
  return { ...options, argv: args.length ? args : ['/bin/sh'], cols: process.stdout.columns, rows: process.stdout.rows };
}

async function execGuest(name, args) {
  const options = execOptions(args);
  const status = await controlRequest(name, 'status');
  if (status?.phase !== 'running') throw new Error(`"${name}" is not running`);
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

async function main([command, ...args]) {
  if (!command || command === 'help' || command === '--help' || args[0] === '--help') return usage();
  if (process.platform !== 'darwin' || process.arch !== 'arm64') throw new Error('Virland requires an Apple Silicon Mac');
  process.umask(0o077);
  await mkdir(join(stateRoot, registry), { recursive: true });
  process.chdir(stateRoot);
  if (command === 'list') {
    if (args.length && (args.length !== 1 || args[0] !== '--json')) throw new Error('Use list or list --json');
    const instances = await Promise.all((await configs()).map(inspect));
    if (args[0] === '--json') console.log(JSON.stringify(instances, null, 2));
    else {
      console.log('NAME\tSTATE\tMCP');
      for (const instance of instances) console.log(`${instance.name}\t${instance.state}\t${instance.mcp}`);
    }
    return;
  }
  const name = instanceName(args.shift());
  if (command === 'create' || command === 'update') {
    await withRegistryLock(async () => {
      const creating = command === 'create';
      if (creating && existsSync(instancePath(name))) throw new Error(`"${name}" already exists`);
      const base = creating ? { ...defaults, name, mcpPort: undefined } : await loadConfig(name);
      if (!creating && await controlRequest(name, 'status')) throw new Error(`Stop "${name}" before updating it`);
      const config = await choosePorts(parseOptions(args, base));
      await saveConfig(config, creating);
      console.log(`${name} ${creating ? 'created' : 'updated'}. MCP ${mcpUrl(config)}`);
    });
    return;
  }
  if (command === 'exec') {
    await loadConfig(name);
    return execGuest(name, args);
  }
  if (args.length) throw new Error(`Unexpected argument: ${args[0]}`);
  switch (command) {
    case 'inspect':
      console.log(JSON.stringify(await inspect(await loadConfig(name)), null, 2));
      break;
    case 'start':
      await start(name);
      break;
    case 'stop':
    case 'delete':
      await withRegistryLock(async () => {
        await loadConfig(name);
        await stop(name);
        const directory = join(stateRoot, instancePath(name));
        const hasDiskLock = existsSync(join(directory, 'data.lock'));
        if (!installed && (hasDiskLock || command === 'delete')) {
          await execute(prepareScript, ['--prepare-host'], { cwd: repo });
        }
        if (command === 'stop') {
          if (hasDiskLock) await execute(binary, ['--wait-for-guest-disk', directory]);
          console.log(`${name} stopped`);
          return;
        }
        await mkdir('deleted', { recursive: true });
        const archive = join(stateRoot, 'deleted', `${name}-${randomUUID()}`);
        await execute(binary, ['--archive-guest', directory, archive]);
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
