import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdir, mkdtemp, open, readFile, rename, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';
import { commandArgs, parseCommand, tools } from '../guest/unkernel/idl.mjs';
import { nativeImage } from '../guest/unkernel/image.mjs';
import { dataDiskFile, parseOptions } from '../guest/unkernel/options.mjs';

const run = promisify(execFile);
const cli = process.env.VIRLAND_CLI || fileURLToPath(new URL('./virland', import.meta.url));

test('the native image reader separates the kernel, data template and read-only disk', async t => {
  const root = await mkdtemp(join(tmpdir(), 'virland-image-'));
  t.after(() => rm(root, { recursive: true, force: true }));
  const file = await open(join(root, 'guest.wasm'), 'w+');
  try {
    const header = Buffer.from('0061736d01000000', 'hex');
    const template = Buffer.of(1, 2, 3);
    const name = Buffer.from('unkernel.datadisk');
    const kernel = Buffer.concat([header, Buffer.of(0, 1 + name.length + template.length, name.length), name, template]);
    await file.writeFile(header);
    await assert.rejects(nativeImage(file, true), /missing the Unkernel data disk/);
    await file.writeFile(kernel.subarray(header.length));
    assert.deepEqual(await nativeImage(file, true), { kernelSize: kernel.length, offset: 0, datadisk: template });
    await assert.rejects(nativeImage(file, false), /missing its Virland root filesystem/);

    // 2048 bytes of EROFS and an 18-byte custom section name in a Wasm
    // section with the same fixed-width size field as the Virland packer.
    const section = Buffer.concat([Buffer.of(0, 0x92, 0x90, 0x80, 0x80, 0, 17), Buffer.from('virland.rootfs.v1')]);
    const disk = Buffer.alloc(2048);
    disk.writeUInt32LE(0xe0f5e1e2, 1024);
    await file.writeFile(Buffer.concat([section, disk]));
    assert.deepEqual(await nativeImage(file, false), {
      kernelSize: kernel.length, offset: kernel.length + section.length, bytes: disk.length, datadisk: template,
    });
    await file.truncate(kernel.length + section.length + disk.length - 1);
    await assert.rejects(nativeImage(file, false), /Truncated WebAssembly section/);
  } finally {
    await file.close();
  }
});

test('new guests default to clever-wasm and both runtimes round trip through the IDL', () => {
  assert.equal(parseOptions([]).runtime, 'clever-wasm');
  for (const command of ['create', 'update', 'restore']) {
    const schema = tools.find(t => t.name === command).inputSchema;
    assert.deepEqual(schema.properties.runtime.enum, ['node', 'clever-wasm']);
    for (const runtime of schema.properties.runtime.enum) {
      const args = commandArgs(command, { name: 'test', label: 'saved', runtime });
      assert.equal(parseOptions(parseCommand(args).guestArgs).runtime, runtime);
    }
  }
  for (const runtime of ['unknown', undefined]) {
    assert.throws(() => parseOptions(['--runtime', runtime]), /--runtime/);
  }
  const native = ['--runtime', 'clever-wasm'];
  assert.throws(() => parseOptions([...native, '--cpus', '17']), /CPUs/);
  for (const mib of ['31', '4096']) assert.throws(() => parseOptions([...native, '--memory-mib', mib]), /MiB/);
  assert.equal(parseOptions(['--runtime', 'node', '--memory-mib', '4096']).memoryMiB, 4096);
});

async function setup(t, vars = {}, cpus = 1) {
  const root = await mkdtemp(join(tmpdir(), 'virland-cw-'));
  const env = { ...process.env, VIRLAND_STATE_DIR: root, ...vars };
  const instances = [];
  t.after(async () => {
    for (const command of instances) await command('stop');
    await rm(root, { recursive: true, force: true });
  });
  async function create(name) {
    const command = async (verb, ...args) =>
      (await run(cli, [verb, name, ...args], { env, timeout: 90_000 })).stdout.trim();
    await command('create', '--minimal', '--cpus', String(cpus), '--memory-mib', '256');
    instances.push(command);
    const inspect = async () => JSON.parse(await command('inspect'));
    return { command, inspect, directory: (await inspect()).directory };
  }
  return { ...await create('cw'), create, env };
}

test('existing V8 configs and disk snapshots without a runtime keep Node', async t => {
  const { command, directory, env, inspect } = await setup(t);
  assert.equal((await inspect()).runtime, 'clever-wasm');
  const path = join(directory, 'config.json');
  const old = JSON.parse(await readFile(path, 'utf8'));
  delete old.runtime;
  await writeFile(path, JSON.stringify(old));
  assert.equal((await inspect()).runtime, 'node');
  await command('update', '--memory-mib', '4096');
  assert.equal((await inspect()).runtime, 'node');
  await command('update', '--memory-mib', '512', '--runtime', 'clever-wasm');
  assert.equal((await inspect()).runtime, 'clever-wasm');

  // Restore a pre-runtime-selection snapshot into a separate stopped guest.
  const saved = join(env.VIRLAND_STATE_DIR, 'snapshots', 'cw', 'before');
  await mkdir(saved, { recursive: true });
  old.wasmImage = join(saved, 'guest.wasm');
  await writeFile(old.wasmImage, Buffer.from('0061736d01000000', 'hex'));
  await writeFile(join(saved, dataDiskFile), 'disk');
  await writeFile(join(saved, 'snapshot.json'), JSON.stringify({ version: 2, config: old }));
  await command('restore', 'before', '--as', 'previous');
  const restored = await run(cli, ['inspect', 'previous'], { env });
  assert.equal(JSON.parse(restored.stdout).runtime, 'node');
});

test('a missing native helper never silently boots Node, even on demand', async t => {
  const { command, inspect } = await setup(t, { VIRLAND_CLEVER_WASM: '/missing/virland-clever-wasm' });
  await assert.rejects(command('start', '--on-demand'), /Missing clever-wasm host/);
  assert.equal((await inspect()).state, 'stopped');
  await command('update', '--runtime', 'node');
  assert.equal((await inspect()).runtime, 'node');
});

const nativeTest = {
  skip: process.env.VIRLAND_TEST_RUNTIME !== 'clever-wasm' && 'set VIRLAND_TEST_RUNTIME=clever-wasm',
  timeout: 120_000,
};

const linuxTest = {
  ...nativeTest,
  skip: nativeTest.skip || process.platform !== 'linux',
};

async function checkGuestJit(t, cpus) {
  const { command, directory, env } = await setup(t, {
    ...(cpus > 1 ? { CW_UNK_COPY_CODE: '1' } : {}),
  }, cpus);
  delete env.VIRLAND_LINUX_KWEMU_JIT;
  delete env.CW_KWEMU_JIT_CAPS;
  const log = () => readFile(join(directory, 'guest.log'), 'utf8');
  await command('start');
  if ((await log()).includes('kwemu interpreter (JIT unavailable)')) {
    return t.skip('Linux host lacks JIT support');
  }
  const boot = () => command('exec', '--', 'cat', '/proc/sys/kernel/random/boot_id');
  const id = await boot();
  for (const enabled of [undefined, '0', '1']) {
    if (enabled !== env.VIRLAND_LINUX_KWEMU_JIT) {
      // Restart just the on-demand listener so it sees the changed flag.
      await command('stop');
      env.VIRLAND_LINUX_KWEMU_JIT = enabled;
      await command('start');
    }
    assert.equal(await boot(), id);
    assert.equal(await command('exec', '--', 'awk',
      'BEGIN { for (i=1; i<=10000; i++) n=(n+i)%1000003; print n }'), '4850');
    await command('hibernate');
  }
  const output = await log();
  assert.deepEqual([...output.matchAll(/clever-wasm: (cold|warm) cache/g)].map(m => m[1]),
    ['cold', 'cold', 'warm']);
  assert.equal(output.match(/clever-wasm: kwemu JIT/g)?.length, 2);
  assert.equal(output.match(/clever-wasm: kwemu interpreter\n/g)?.length, 1);
  assert.equal(output.match(/clever-wasm: kwemu [1-9]\d* compiled, 0 failed/g)?.length, 2);
}

test('Linux kwemu rebuilds guest code on resume and separates the two kernel caches',
  linuxTest, t => checkGuestJit(t, 1));
test('Linux kwemu also handles the SMP kernel and a private copy of its code',
  linuxTest, t => checkGuestJit(t, 2));

test('Linux kwemu keeps working when the JIT is disabled or unavailable', linuxTest, async t => {
  for (const enabled of ['0', '1']) {
    const { command, directory } = await setup(t, {
      VIRLAND_LINUX_KWEMU_JIT: enabled, CW_UNK_COPY_CODE: '1',
      ...(enabled === '1' ? { CW_KWEMU_JIT_CAPS: '0' } : {}),
    });
    await command('start');
    assert.equal(await command('exec', '--', 'uname', '-m'), 'aarch64');
    const log = await readFile(join(directory, 'guest.log'), 'utf8');
    const reason = enabled === '1' ? ' (JIT unavailable)' : '';
    assert.ok(log.includes(`clever-wasm: kwemu interpreter${reason}\n`));
    await command('stop');
  }
});

test('simultaneous first boots compile once and have separate disks', nativeTest, async t => {
  const first = await setup(t);
  const guests = [first, await first.create('second')];
  await Promise.all(guests.map(g => g.command('start', '--on-demand')));
  const ids = await Promise.all(guests.map((g, i) =>
    g.command('exec', '--', 'sh', '-ec', `echo ${i} >/data/marker; cat /proc/sys/kernel/random/boot_id`)));
  assert.notEqual(ids[0], ids[1]);
  const logs = [];
  for (const [i, guest] of guests.entries()) {
    assert.equal(await guest.command('exec', '--', 'cat', '/data/marker'), String(i));
    logs.push(await readFile(join(guest.directory, 'guest.log'), 'utf8'));
  }
  assert.equal(logs.filter(log => log.includes('clever-wasm: cold cache')).length, 1);
  assert.equal(logs.filter(log => log.includes('clever-wasm: warm cache')).length, 1);
});

test('concurrent exec streams preserve binary data, stderr and exit status', nativeTest, async t => {
  const { command, env } = await setup(t);
  await command('start');
  await Promise.all([262157, 524369].map(async length => {
    // Cross multiple vsock frames and finish with a partial packet.
    const input = Buffer.alloc(length);
    for (let i = 0; i < length; i++) input[i] = i + length;
    const result = run(cli, ['exec', 'cw', '--', 'sh', '-c', `cat; echo ${length} >&2; exit 7`],
      { env, encoding: 'buffer', timeout: 30_000 });
    result.child.stdin.end(input);
    await assert.rejects(result, error => {
      assert.equal(error.code, 7);
      assert.equal(error.stderr.toString(), `${length}\n`);
      assert.ok(error.stdout.equals(input), 'guest stdout differs from stdin');
      return true;
    });
  }));
});

test('native checkpoint validates the runtime and disk, and a cold disk can change runtimes', nativeTest, async t => {
  const { command, inspect, directory } = await setup(t);
  const guest = script => command('exec', '--', 'sh', '-ec', script);
  await command('start', '--on-demand');
  const id = await guest('echo native > /data/value; cat /proc/sys/kernel/random/boot_id');
  assert.match(id, /^[0-9a-f-]{36}$/);
  await command('hibernate');
  const manifest = join(directory, 'hibernate/manifest.json');
  const original = await readFile(manifest, 'utf8');
  const state = JSON.parse(original);
  assert.equal(state.runtime, 'clever-wasm');
  await writeFile(manifest, JSON.stringify({ ...state, runtime: 'node' }));
  await assert.rejects(command('start'), /settings do not match/);
  await writeFile(manifest, original);

  // Change a byte in an entirely empty 1 MiB read, then restore it. The
  // second attempt must pass even if the filesystem allocated a new extent.
  const memory = await open(join(directory, 'hibernate/memory'), 'r+');
  try {
    const zero = Buffer.alloc(1024 * 1024);
    const block = Buffer.alloc(zero.length);
    const { size } = await memory.stat();
    let offset = zero.length;
    for (; offset + block.length < size; offset += block.length) {
      const { bytesRead } = await memory.read(block, 0, block.length, offset);
      if (bytesRead === block.length && block.equals(zero)) break;
    }
    assert.ok(offset + block.length < size, 'expected unused guest RAM');
    await memory.write(Buffer.of(1), 0, 1, offset);
    await assert.rejects(command('start'), /checksum mismatch/);
    assert.equal((await inspect()).state, 'sleeping');
    await memory.write(Buffer.of(0), 0, 1, offset);
  } finally {
    await memory.close();
  }

  const disk = join(directory, dataDiskFile);
  await rename(disk, disk + '.saved');
  await writeFile(disk, Buffer.alloc(4096));
  await assert.rejects(command('start'), /clever-wasm: cannot resume/);
  assert.equal((await inspect()).state, 'sleeping');
  assert.equal(await readFile(manifest, 'utf8'), original);
  await rename(disk + '.saved', disk);
  assert.equal(await guest('cat /proc/sys/kernel/random/boot_id'), id);
  await command('stop');

  await command('update', '--runtime', 'node');
  await command('start');
  assert.equal(await guest('cat /data/value; echo node > /data/value'), 'native');
  await command('stop');
  await command('update', '--runtime', 'clever-wasm');
  await command('start');
  assert.equal(await guest('cat /data/value'), 'node');
  const log = await readFile(join(directory, 'guest.log'), 'utf8');
  assert.match(log, /clever-wasm: cold cache/);
  assert.match(log, /clever-wasm: warm cache/);
});
