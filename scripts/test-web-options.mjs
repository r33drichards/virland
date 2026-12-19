import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdir, mkdtemp, readFile, rmdir, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';
import { defaults, hostPorts, mappings, parseOptions } from '../guest/unkernel/options.mjs';

test('the browser has a separate host listener for full XFCE guests', () => {
  assert.equal(parseOptions([]).webPort, 0);
  const args = ['--web-port', '18222'];
  const options = parseOptions([...args, '--headless', '--forward', '18223:4000']);
  assert.deepEqual(mappings(options), [[defaults.mcpPort, 8080], [18223, 4000]]);
  assert.deepEqual(hostPorts(options), [defaults.mcpPort, 18223, 18222]);
  assert.throws(() => parseOptions([...args, '--minimal']), /minimal/);
  assert.equal(options.desktop, true);
  assert.equal(parseOptions([...args, '--desktop']).desktop, true);
  assert.throws(() => parseOptions([...args, '--rootless']), /rootless/);
  assert.throws(() => parseOptions([...args, '--mcp-port', '18222']), /unique/);
  assert.throws(() => parseOptions([...args, '--forward', '18222:4000']), /unique/);
  for (const port of [18883, 47984, 47989, 47990, 48010]) {
    assert.throws(() => parseOptions([...args, '--forward', '18223:' + port]), /private/);
    assert.doesNotThrow(() => parseOptions(['--forward', '18223:' + port]));
  }
  assert.throws(() => parseOptions(['--web-port', '65536']), /65535/);
  assert.throws(() => parseOptions(['--web-port']), /positive integer/);
});

test('CLI reserves, reports and releases the browser port without booting a VM', async t => {
  const root = await mkdtemp(join(tmpdir(), 'virland-web-'));
  t.after(() => rm(root, { recursive: true, force: true }));
  const cli = process.env.VIRLAND_CLI || fileURLToPath(new URL('./virland', import.meta.url));
  const run = promisify(execFile);
  const command = async (...args) => (await run(cli, args, {
    env: { ...process.env, VIRLAND_STATE_DIR: root },
  })).stdout;
  const port = String(defaults.mcpPort);
  const url = `http://127.0.0.1:${port}/desktop`;
  await command('create', 'dev', '--web-port', port);
  const dev = JSON.parse(await command('inspect', 'dev'));
  assert.notEqual(dev.mcpPort, defaults.mcpPort);
  assert.equal(dev.web, url);
  assert.equal(dev.desktop, true);
  assert.ok((await command('list')).includes(url));
  // An old rootless config can have a live checkpoint. It must resume
  // without streaming while continuing to reserve its port.
  const file = join(dev.directory, 'config.json');
  const stored = JSON.parse(await readFile(file, 'utf8'));
  await writeFile(file, JSON.stringify({ ...stored, desktop: false }));
  assert.equal(JSON.parse(await command('inspect', 'dev')).desktop, true);
  const checkpoint = join(dev.directory, 'hibernate');
  await mkdir(checkpoint);
  const sleeping = JSON.parse(await command('inspect', 'dev'));
  assert.equal(sleeping.desktop, false);
  assert.equal(sleeping.web, null);
  await assert.rejects(command('create', 'other', '--mcp-port', port), /assigned to another/);
  await assert.rejects(command('create', 'other', '--forward', port + ':80'), /assigned to another/);
  await assert.rejects(command('create', 'other', '--web-port', String(dev.mcpPort)), /assigned to another/);
  await rmdir(checkpoint);
  await command('update', 'dev', '--web-port', '0', '--rootless');
  assert.equal(JSON.parse(await command('inspect', 'dev')).web, null);
  await command('create', 'other', '--mcp-port', port);
});
