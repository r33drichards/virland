import { execFile } from 'node:child_process';
import { timingSafeEqual } from 'node:crypto';
import { once } from 'node:events';
import { createServer } from 'node:http';
import { fileURLToPath } from 'node:url';
import Ajv from 'ajv';
import { commandArgs, operations, tools } from './idl.mjs';

const cli = fileURLToPath(new URL('./cli.mjs', import.meta.url));
const ajv = new Ajv({ ownProperties: true });
const validators = new Map(tools.map(tool => [tool.name, ajv.compile(tool.inputSchema)]));

// Keep the CLI's chdir, exit status, signal handlers and guest streams private
// to each request. Never pass the HTTP credential to a supervisor.
async function invoke(name, input, signal) {
  const validate = validators.get(name);
  if (!validate) return [404, { error: 'Unknown operation' }];
  if (!validate(input)) return [400, { error: ajv.errorsText(validate.errors) }];
  const env = { ...process.env };
  delete env.VIRLAND_HTTP_TOKEN;
  return new Promise(resolve => {
    const child = execFile(process.execPath, [cli, ...commandArgs(name, input)],
      { env, signal, maxBuffer: 8 * 1024 * 1024 }, (error, stdout, stderr) => {
        if (error) {
          resolve([422, { error: stderr.trim() || 'Operation failed', code: error.code, stdout, stderr }]);
        } else if (operations[name].structured) {
          try {
            resolve([200, { result: JSON.parse(stdout) }]);
          } catch {
            resolve([500, { error: 'Invalid command response' }]);
          }
        } else resolve([200, { stdout, stderr, code: 0 }]);
      });
    child.stdin?.end();
  });
}

async function serveMcp() {
  const { Server } = await import('@modelcontextprotocol/sdk/server/index.js');
  const { StdioServerTransport } = await import('@modelcontextprotocol/sdk/server/stdio.js');
  const { ListToolsRequestSchema, CallToolRequestSchema } = await import('@modelcontextprotocol/sdk/types.js');
  const server = new Server({ name: 'virland', version: '0.2.0' }, { capabilities: { tools: {} } });
  server.setRequestHandler(ListToolsRequestSchema, () => ({ tools }));
  server.setRequestHandler(CallToolRequestSchema, async ({ params }, { signal }) => {
    const [status, result] = await invoke(params.name, params.arguments ?? {}, signal);
    return {
      isError: status !== 200,
      structuredContent: result,
      content: [{ type: 'text', text: JSON.stringify(result) }],
    };
  });
  await server.connect(new StdioServerTransport());
}

export async function serveHttp(port, token) {
  if (!token?.trim()) throw new Error('Set VIRLAND_HTTP_TOKEN before starting HTTP');
  const expected = Buffer.from('Bearer ' + token);
  const server = createServer(async (req, res) => {
    function send(status, body) {
      res.writeHead(status, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
      res.end(JSON.stringify(body));
    }
    const auth = Buffer.from(req.headers.authorization ?? '');
    if (auth.length !== expected.length || !timingSafeEqual(auth, expected)) {
      res.setHeader('WWW-Authenticate', 'Bearer');
      return send(401, { error: 'Bearer token required' });
    }
    if (req.method === 'GET' && req.url === '/v1') return send(200, { tools });
    const match = /^\/v1\/([a-z_]+)$/.exec(req.url);
    if (!match || !validators.has(match[1])) return send(404, { error: 'Unknown operation' });
    if (req.method !== 'POST') {
      res.setHeader('Allow', 'POST');
      return send(405, { error: 'Use POST' });
    }
    if (req.headers['content-type']?.split(';')[0].trim().toLowerCase() !== 'application/json') {
      return send(415, { error: 'Use application/json' });
    }
    const controller = new AbortController();
    res.once('close', () => controller.abort());
    let input;
    try {
      let bytes = 0;
      const chunks = [];
      for await (const chunk of req) {
        bytes += chunk.length;
        if (bytes > 65536) return send(413, { error: 'Body exceeds 64 KiB' });
        chunks.push(chunk);
      }
      input = JSON.parse(Buffer.concat(chunks).toString());
    } catch {
      return send(400, { error: 'Invalid JSON' });
    }
    try {
      send(...await invoke(match[1], input, controller.signal));
    } catch {
      send(500, { error: 'Failed to run command' });
    }
  });
  server.listen(port, '127.0.0.1');
  await once(server, 'listening');
  return server;
}

export async function serve(command, { port = 8787 }) {
  if (command === 'mcp') return serveMcp();
  await serveHttp(port, process.env.VIRLAND_HTTP_TOKEN);
  console.error(`Virland listening at http://127.0.0.1:${port}/v1`);
}
