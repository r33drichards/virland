import { isIP } from 'node:net';

// JSON Schema fields plus bindings for the command line. Object order defines
// positional argument order. CLI-only fields never enter the server schemas.
const string = { type: 'string', minLength: 1, pattern: '^[^\\x00]+$' };
export const namePattern = /^[a-z0-9][a-z0-9-]{0,31}$/;
const identifier = { ...string, pattern: namePattern.source };
const integer = { type: 'integer', minimum: 1, maximum: Number.MAX_SAFE_INTEGER };
const flag = { type: 'boolean' };
const instance = { name: identifier };
const snapshot = { ...instance, label: identifier };
const window = { ...instance, windowId: string };
const settings = {
  idleTimeout: { ...string, pattern: '^(0|[0-9]+[smh])$', description: 'Idle duration, e.g. 10m or 0 to disable' },
  mcpPort: { ...integer, maximum: 65535 },
  webPort: { ...integer, minimum: 0, maximum: 65535, description: 'Stream XFCE with Sunshine and Moonlight Web on loopback (implies --desktop, 0 disables)' },
  forward: { type: 'array', minItems: 1, items: { ...string, pattern: '^[0-9]+:[0-9]+$' }, description: 'Repeat HOST:GUEST for each port' },
  clearForwards: { ...flag, description: 'Remove extra port forwards' },
  runtime: { type: 'string', enum: ['node', 'clever-wasm'], description: 'Wasm runtime, clever-wasm (default for new instances) or node' },
  cpus: integer,
  memoryMib: integer,
  headless: flag,
  gui: flag,
  desktop: flag,
  rootless: flag,
};
const images = {
  image: { ...string, description: 'Pull a guest from a container registry' },
  wasmImage: { ...string, description: 'Select a local Wasm guest' },
};
const guestFields = { minimal: { ...flag, description: 'Use the headless BusyBox guest' }, ...settings };
const json = { ...flag, local: true };
const argv = { type: 'array', items: { type: 'string', pattern: '^[^\\x00]*$' }, minItems: 1 };
const operation = (description, positional = {}, options = {}, extra = {}) =>
  ({ description, positional, options, ...extra });

export const operations = {
  create: operation('Check host_resources first, then register an instance', instance, { ...images, ...guestFields }),
  host_resources: operation('Check host CPU, memory, state disk and running guest allocations before provisioning', {}, {}, { structured: true }),
  list: operation('List instances, guest MCP endpoints and browser URLs', {}, { json }, { structured: true }),
  inspect: operation('Show settings, state path and live status', instance, {}, { structured: true }),
  update: operation('Update a stopped instance', instance, { ...images, ...settings }),
  start: operation('Boot or resume an instance', instance, { onDemand: { ...flag, description: 'Wait for a connection' } }),
  hibernate: operation('Save the running guest and wake on request', instance),
  stop: operation('Shut down or disarm a sleeping instance', instance),
  delete: operation('Stop and archive an instance directory', instance),
  snapshot: operation('Save a stopped instance’s image, disk and settings', snapshot),
  snapshots: operation('List saved snapshots', instance, { json }, { structured: true }),
  restore: operation('Restore a snapshot, optionally under a new name', snapshot, { as: identifier, ...settings }),
  exec: operation('Run a guest command', instance,
    { tty: { ...flag, short: '-t', local: true, description: 'Use a terminal (defaults to a shell)' }, user: string, cwd: string }, { argv }),
  open: operation('Launch a Wayland app', instance, { headless: flag }, { argv }),
  windows: operation('List guest windows', instance, { json }, { structured: true }),
  attach: operation('Show a guest window on the Mac', window, {}, { alias: 'connect' }),
  detach: operation('Hide a guest window and keep its app running', window),
  mcp: operation('Serve host and running guest tools over stdio or Streamable HTTP', {}, {
    transport: { ...string, description: 'stdio (default) or http (requires VIRLAND_MCP_TOKEN)' },
    toolMode: { ...string, description: 'code (default, run_js) or direct (downstream tools; requires an updated guest)' },
    bindAddress: { ...string, short: '--bind', description: 'HTTP listener IPv4 or IPv6 address (default 127.0.0.1)' },
    port: { ...integer, maximum: 65535, description: 'HTTP listener port (default 8788)' },
    tlsCert: { ...string, description: 'PEM certificate chain for HTTPS' },
    tlsKey: { ...string, description: 'PEM private key for HTTPS' },
    hostOnly: { ...flag, description: 'Serve only the host tools over stdio without Agentgateway' },
  }, { local: true }),
  http: operation('Serve the local HTTP API (requires VIRLAND_HTTP_TOKEN)', {},
    { port: { ...integer, maximum: 65535, description: 'Loopback port (default 8787)' } }, { local: true }),
};

const kebab = key => key.replace(/[A-Z]/g, letter => '-' + letter.toLowerCase());
const optionName = key => '--' + kebab(key);
const label = key => kebab(key).replaceAll('-', '_').toUpperCase();

export function usage(command) {
  const lines = ['Usage: virland COMMAND'];
  for (const [key, op] of Object.entries(operations)) {
    if (command && command !== key && command !== op.alias) continue;
    const args = [key, ...Object.keys(op.positional).map(label)];
    if (Object.keys(op.options).length) args.push('[OPTIONS]');
    if (op.argv) args.push('[--] COMMAND [ARG...]');
    lines.push('  ' + args.join(' ').padEnd(44) + op.description);
    if (op.alias) lines.push('  ' + op.alias.padEnd(44) + 'Alias for ' + key);
    if (command) for (const [name, field] of Object.entries(op.options)) {
      const option = (field.short ? field.short + ', ' : '') + optionName(name);
      lines.push('    ' + (option + (field.type === 'boolean' ? '' : ' VALUE')).padEnd(23) + ' ' + (field.description ?? ''));
    }
  }
  if (!command) lines.push('Run virland COMMAND --help for options.');
  return lines.join('\n');
}

export function parseCommand([command, ...args]) {
  if (command === 'help') return { help: usage(args[0]) };
  if (!command || command === '--help') return { help: usage() };
  if (!Object.hasOwn(operations, command)) {
    const alias = Object.keys(operations).find(key => operations[key].alias === command);
    if (!alias) throw new Error('Unknown command: ' + command);
    command = alias;
  }
  const op = operations[command];
  if (args[0] === '--help') return { help: usage(command) };
  const input = {};
  // The VM launcher applies repeated switches in order (e.g. clear then forward).
  const guestArgs = [];
  for (const key of Object.keys(op.positional)) {
    if (!args[0]) throw new Error('Missing ' + label(key));
    input[key] = args.shift();
  }
  while (args.length) {
    if (op.argv && !args[0].startsWith('-')) break;
    const option = args.shift();
    if (op.argv && option === '--') break;
    if (option === '--help') return { help: usage(command) };
    const entry = Object.entries(op.options).find(([key, field]) => optionName(key) === option || field.short === option);
    if (!entry) throw new Error('Unknown option: ' + option);
    const [key, field] = entry;
    if (Object.hasOwn(images, key) && input[key]) throw new Error('Choose only one of --image and --wasm-image');
    if (Object.hasOwn(guestFields, key)) {
      guestArgs.push(option);
      if (field.type !== 'boolean') guestArgs.push(args[0]);
    }
    if (field.type === 'boolean') input[key] = true;
    else {
      const value = args.shift();
      if (!value || value.startsWith('--')) throw new Error('Missing argument for ' + option);
      if (field.type === 'array') (input[key] ??= []).push(value);
      else if (field.type === 'integer') {
        if (!/^\d+$/.test(value) || Number(value) < field.minimum || Number(value) > field.maximum) {
          throw new Error('Invalid value for ' + option);
        }
        input[key] = Number(value);
      } else input[key] = value;
    }
  }
  if (command === 'mcp') {
    const transport = input.transport ?? 'stdio';
    if (!['stdio', 'http'].includes(transport)) throw new Error('Use --transport stdio or --transport http');
    if (!['code', 'direct'].includes(input.toolMode ?? 'code')) throw new Error('Use --tool-mode code or --tool-mode direct');
    if (input.hostOnly && input.toolMode) throw new Error('--tool-mode cannot be used with --host-only');
    if (transport !== 'http') {
      const option = ['port', 'bindAddress', 'tlsCert', 'tlsKey'].find(key => key in input);
      if (option) throw new Error(optionName(option) + ' requires --transport http');
    }
    if (input.bindAddress && (!isIP(input.bindAddress) || input.bindAddress.includes('%'))) {
      throw new Error('Use an IPv4 or IPv6 address for --bind');
    }
    if (Boolean(input.tlsCert) !== Boolean(input.tlsKey)) throw new Error('Pass --tls-cert and --tls-key together');
    if (input.hostOnly && transport !== 'stdio') throw new Error('--host-only requires stdio');
  }
  if (op.argv) {
    if (!input.tty && !args[0]) throw new Error('Pass a guest command');
    input.argv = args;
  }
  return { command, input, guestArgs };
}

function flags(fields, input) {
  return Object.keys(fields).flatMap(key => {
    const value = input[key];
    if (value === undefined || value === false) return [];
    if (value === true) return [optionName(key)];
    return [value].flat().flatMap(item => [optionName(key), String(item)]);
  });
}

export function commandArgs(command, input) {
  const op = operations[command];
  return [command, ...Object.keys(op.positional).map(key => input[key]), ...flags(op.options, input),
    ...(op.options.json ? ['--json'] : []), ...(op.argv ? ['--', ...input.argv] : [])];
}

export const tools = Object.entries(operations).filter(([, op]) => !op.local).map(([name, op]) => {
  const properties = { ...op.positional };
  for (const [key, field] of Object.entries(op.options)) if (!field.local) properties[key] = field;
  if (op.argv) properties.argv = op.argv;
  return {
    name, description: op.argv ? op.description + ' (non-interactive)' : op.description,
    inputSchema: {
      type: 'object', properties, additionalProperties: false,
      required: [...Object.keys(op.positional), ...(op.argv ? ['argv'] : [])],
    },
  };
});
