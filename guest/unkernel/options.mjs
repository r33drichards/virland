export const dataDiskFile = 'nixos-computer-use-data.img';
export const bootImageFile = 'boot-image';
export const linuxHost = process.platform === 'linux';

export const defaults = {
  mcpPort: 18081,
  forwards: [],
  cpus: 4,
  memoryMiB: 3072,
  desktop: false,
  headless: linuxHost,
};

function positiveInteger(value, label) {
  const number = Number(value);
  if (!/^\d+$/.test(value) || !Number.isSafeInteger(number) || number < 1) {
    throw new Error(`${label} must be a positive integer`);
  }
  return number;
}

function tcpPort(value) {
  const number = positiveInteger(value, 'Port');
  if (number > 65535) throw new Error('TCP ports must be between 1 and 65535');
  return number;
}

export function mappings(options) {
  return [[options.mcpPort, 8080], ...options.forwards];
}

export function parseOptions(args, base = defaults) {
  const options = { ...base };
  let replaceForwards = true;
  for (let i = 0; i < args.length; i++) {
    const flag = args[i];
    switch (flag) {
      case '--mcp-port':
        options.mcpPort = tcpPort(args[++i]);
        break;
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
        break;
      case '--headless':
      case '--gui':
        options.headless = flag === '--headless';
        break;
      default:
        throw new Error(`Unknown option: ${flag}`);
    }
  }
  if (linuxHost && !options.headless) throw new Error('Linux guests run headless. Native windows require an Apple Silicon Mac');
  const hostPorts = mappings(options).map(([host]) => host);
  if (new Set(hostPorts).size !== hostPorts.length) throw new Error('Each forwarded host port must be unique');
  return options;
}
