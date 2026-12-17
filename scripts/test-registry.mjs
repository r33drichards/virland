// Requires crane and tar. Uses a temporary loopback registry, no Docker daemon.
import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, readFile, readdir, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

const run = promisify(execFile);
const cli = fileURLToPath(new URL('./virland', import.meta.url));
const pack = fileURLToPath(new URL('../guest/unkernel/image.mjs', import.meta.url));

test('pull, pin, cache and replace registry guests', { timeout: 30000 }, async t => {
  const root = await mkdtemp(join(tmpdir(), 'virland-registry-'));
  t.after(() => rm(root, { recursive: true, force: true }));
  const registry = spawn('crane', ['registry', 'serve', '--address', '127.0.0.1:0']);
  t.after(() => { registry.kill(); });
  const [message] = await Promise.race([
    once(registry.stderr, 'data'),
    once(registry, 'exit').then(() => { throw new Error('Registry stopped'); }),
  ]);
  registry.stderr.resume();
  const port = /serving on port (\d+)/.exec(message)?.[1];
  assert.ok(port, String(message));
  const tag = `localhost:${port}/virland/guest:test`;
  const env = { ...process.env, VIRLAND_STATE_DIR: root };
  const command = (verb, ...args) => run(cli, [verb, 'test', ...args], { env });
  const inspect = async () => JSON.parse((await command('inspect')).stdout);
  const filename = 'computer-use.wasm';
  async function publish() {
    await run('tar', ['-cf', 'guest.tar', filename], { cwd: root });
    await run('crane', ['append', '-f', 'guest.tar', '-t', tag], { cwd: root });
  }

  await assert.rejects(command('create', '--image', tag, '--minimal'), /minimal guest/);
  await assert.rejects(command('create', '--image', tag, '--wasm-image', filename), /Choose only one/);
  // Produce a tiny image with the real packer and the EROFS signature.
  await writeFile(join(root, 'kernel'), Buffer.from('0061736d01000000', 'hex'));
  const offset = Number((await run(process.execPath, [pack, 'offset', 'kernel'], { cwd: root })).stdout);
  const bytes = Buffer.alloc(offset + 2048);
  bytes.writeUInt32LE(0xe0f5e1e2, offset + 1024);
  await writeFile(join(root, filename), bytes);
  await run(process.execPath, [pack, 'finish', 'kernel', filename], { cwd: root });
  await publish();
  await command('create', '--image', tag);
  const first = await inspect();
  assert.match(first.image, /@sha256:[0-9a-f]{64}$/);
  assert.deepEqual(await readFile(first.wasmImage), await readFile(join(root, filename)));
  const cached = await command('update', '--image', first.image);
  assert.doesNotMatch(cached.stderr, /Pulling/);

  const changed = await readFile(first.wasmImage);
  changed[changed.length - 1] = 1;
  await writeFile(join(root, filename), changed);
  await publish();
  await command('update', '--image', tag);
  const second = await inspect();
  assert.notEqual(second.image, first.image);
  assert.deepEqual(await readFile(second.wasmImage), changed);
  assert.notDeepEqual(await readFile(first.wasmImage), changed);

  await writeFile(join(root, filename), 'invalid guest');
  await publish();
  await assert.rejects(command('update', '--image', tag), /Expected a Virland Wasm/);
  assert.equal((await inspect()).image, second.image);
  assert.equal((await readdir(join(root, 'images'))).length, 2);
  await command('update', '--wasm-image', first.wasmImage);
  assert.equal((await inspect()).image, undefined);
});
