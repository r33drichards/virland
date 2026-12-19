#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
name="virland-$(node -p 'process.platform + "-" + process.arch')"
stage=$(mktemp -d "$PWD/build/unpacked.XXXXXXXX")
trap 'rm -rf "$stage"' EXIT
tar -xzf "build/release/$name.tar.gz" -C "$stage"
bundle="$stage/$name/lib/virland/node_modules/.virland-moonlight"
cmp guest/unkernel/moonlight/sources.json "$bundle/licenses/sources.json"
for file in guest/sunshine guest/web-server guest/lib/ld-linux-aarch64.so.1; do
    test -x "$bundle/$file"
done
for file in static/stream.html static/stream.js static/config.js licenses/sunshine-LICENSE licenses/moonlight-LICENSE; do
    test -s "$bundle/$file"
done
export VIRLAND_CLI="$stage/$name/bin/virland"
export VIRLAND_STATE_DIR="$stage/state"
unset VIRLAND_AGENTGATEWAY VIRLAND_CLEVER_WASM VIRLAND_TEST_RUNTIME VIRLAND_LINUX_KWEMU_JIT
test -x "$stage/$name/lib/virland-clever-wasm"
test -s "$stage/$name/lib/LICENSE-clever-wasm"
for executable in agentgateway virland-clever-wasm; do
    if [[ "$name" == virland-linux-* ]]; then
        deps=$(ldd "$stage/$name/lib/$executable")
    else
        deps=$(otool -L "$stage/$name/lib/$executable")
    fi
    if [[ "$deps" == *'/nix/store/'* || "$deps" == *'not found'* ]]; then
        echo "Non-portable dependencies for $executable: $deps" >&2
        exit 1
    fi
done
"$VIRLAND_CLI" list --json
"$stage/$name/lib/node" --input-type=module <<'JS'
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { createRequire } from 'node:module';
import { createServer } from 'node:net';
import { pathToFileURL } from 'node:url';

const cli = process.env.VIRLAND_CLI;
const lib = new URL('../lib/virland/', pathToFileURL(cli));
await import(new URL('desktop.mjs', lib));
await import(new URL('web-server.mjs', lib));
await import(new URL('moonlight.mjs', lib));
const require = createRequire(new URL('package.json', lib));
const { Client } = require('@modelcontextprotocol/sdk/client/index.js');
const { StdioClientTransport } = require('@modelcontextprotocol/sdk/client/stdio.js');
const client = new Client({ name: 'release-test', version: '1' });
const probe = createServer();
probe.listen(0, '127.0.0.1');
await once(probe, 'listening');
const { port } = probe.address();
await new Promise(resolve => probe.close(resolve));
const env = { ...process.env, VIRLAND_HTTP_TOKEN: 'release-test' };
const server = spawn(cli + '-http', ['--port', String(port)], { env });
try {
  const [message] = await once(server.stderr, 'data', { signal: AbortSignal.timeout(15000) });
  assert.match(message.toString(), /Virland listening/);
  const response = await fetch('http://127.0.0.1:' + port + '/v1/create', {
    method: 'POST',
    headers: { authorization: 'Bearer release-test', 'content-type': 'application/json' },
    body: JSON.stringify({ name: 'smoke', minimal: true }),
  });
  assert.equal(response.status, 200, await response.text());
  await client.connect(new StdioClientTransport({ command: cli + '-mcp', env: { VIRLAND_STATE_DIR: env.VIRLAND_STATE_DIR } }));
  const result = await client.callTool({ name: 'inspect', arguments: { name: 'smoke' } });
  assert.equal(result.structuredContent.result.name, 'smoke');
  assert.equal(result.structuredContent.result.runtime, 'clever-wasm');
} finally {
  server.kill();
  await client.close();
}
JS
"$VIRLAND_CLI" inspect smoke
"$stage/$name/lib/node" --test scripts/test-gateway.mjs
"$stage/$name/lib/node" --test scripts/test-hibernate.mjs
VIRLAND_TEST_RUNTIME=node "$stage/$name/lib/node" --test scripts/test-hibernate.mjs
VIRLAND_TEST_RUNTIME=clever-wasm "$stage/$name/lib/node" --test scripts/test-clever-wasm.mjs
