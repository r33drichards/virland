export const dataDiskFile = 'nixos-computer-use-data.img';
export const bootImageFile = 'boot-image';

export const sleepDirectory = 'hibernate';
export const linuxHost = process.platform === 'linux';
export const moonlightPort = 18883;
// Moonlight Web and Sunshine's HTTP, HTTPS, configuration and RTSP
// listeners belong to the guest. Never publish them as generic forwards.
const streamingPorts = new Set([moonlightPort, 47984, 47989, 47990, 48010]);
export const defaults = {
  mcpPort: 18081,
  webPort: 0,
  forwards: [],
  cpus: 4,
  memoryMiB: 3072,
  desktop: false,
  headless: linuxHost,
  minimal: false,
  runtime: 'clever-wasm',
  idleTimeoutMs: 0,
};

// Guests saved before runtime selection and the standalone launcher use V8.
export const nodeDefaults = { ...defaults, runtime: 'node' };

function positiveInteger(value, label) {
  const number = Number(value);
  if (!/^\d+$/.test(value) || !Number.isSafeInteger(number) || number < 1) {
    throw new Error(`${label} must be a positive integer`);
  }
  return number;
}

function idleTimeout(value) {
  if (value === '0') return 0;
  const match = /^(\d+)(s|m|h)$/.exec(value);
  if (!match) throw new Error('Use --idle-timeout 30s, 10m, 1h or 0 to disable');
  const ms = positiveInteger(match[1], 'Idle timeout') * { s: 1000, m: 60000, h: 3600000 }[match[2]];
  if (ms > 2147483647) throw new Error('Idle timeout exceeds the timer limit');
  return ms;
}

function tcpPort(value) {
  const number = positiveInteger(value, 'Port');
  if (number > 65535) throw new Error('TCP ports must be between 1 and 65535');
  return number;
}

export function mappings(options) {
  return [[options.mcpPort, 8080], ...options.forwards];
}

// The browser endpoint is served on the host, never forwarded into the VM.
export function hostPorts(options) {
  const ports = mappings(options).map(([host]) => host).filter(port => port !== undefined);
  if (options.webPort) ports.push(options.webPort);
  return ports;
}

export function parseOptions(args, base = defaults) {
  const options = { ...base };
  let replaceForwards = true;
  let rootless = false;
  for (let i = 0; i < args.length; i++) {
    const flag = args[i];
    switch (flag) {
      case '--runtime':
        options.runtime = args[++i];
        break;
      case '--minimal':
        options.minimal = true;
        options.headless = true;
        break;
      case '--idle-timeout':
        options.idleTimeoutMs = idleTimeout(args[++i]);
        break;
      case '--mcp-port':
        options.mcpPort = tcpPort(args[++i]);
        break;
      case '--web-port': {
        const value = args[++i];
        options.webPort = value === '0' ? 0 : tcpPort(value);
        break;
      }
      case '--forward': {
        const pair = /^(\d+):(\d+)$/.exec(args[++i]);
        if (!pair) throw new Error('Use --forward HOST_PORT:GUEST_PORT');
        if (replaceForwards) options.forwards = [];
        replaceForwards = false;
        options.forwards.push([tcpPort(pair[1]), tcpPort(pair[2])]);
        break;
      }
      case '--clear-forwards':
        options.forwards = [];
        replaceForwards = false;
        break;
      case '--cpus':
        options.cpus = positiveInteger(args[++i], 'CPU count');
        break;
      case '--memory-mib':
        options.memoryMiB = positiveInteger(args[++i], 'Memory in MiB');
        break;
      case '--desktop':
      case '--rootless':
        options.desktop = flag === '--desktop';
        rootless = !options.desktop;
        break;
      case '--headless':
      case '--gui':
        options.headless = flag === '--headless';
        break;
      default:
        throw new Error(`Unknown option: ${flag}`);
    }
  }
  if (!['node', 'clever-wasm'].includes(options.runtime)) throw new Error('Use --runtime node or --runtime clever-wasm');
  if (options.runtime === 'clever-wasm') {
    if (options.cpus > 16) throw new Error('clever-wasm supports 1–16 CPUs');
    if (options.memoryMiB < 32 || options.memoryMiB > 4095) throw new Error('clever-wasm supports 32–4095 MiB of memory');
  }
  if (options.minimal && (options.desktop || !options.headless)) throw new Error('The minimal guest is headless only');
  if (linuxHost && !options.headless) throw new Error('Linux hosts require --headless');
  if (options.webPort) {
    if (options.minimal || rootless) throw new Error('--web-port streams XFCE and cannot be used with --minimal or --rootless');
    if (options.forwards.some(([, guest]) => streamingPorts.has(guest))) {
      throw new Error('Cannot forward a private Sunshine or Moonlight Web port while streaming');
    }
    options.desktop = true;
  }
  const ports = hostPorts(options);
  if (new Set(ports).size !== ports.length) throw new Error('Each host port must be unique');
  return options;
}
