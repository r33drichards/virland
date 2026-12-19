// Measure an on-demand command after the listener is ready. Each cold
// sample gets a new registry, data disk and code cache.
import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import { cpus, release, tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { parseArgs, promisify } from 'node:util';

const { values } = parseArgs({ options: {
  runs: { type: 'string', default: '5' },
  cpus: { type: 'string' },
  'memory-mib': { type: 'string' },
  'wasm-image': { type: 'string' },
  serial: { type: 'boolean' },
  kwemu: { type: 'boolean' },
  help: { type: 'boolean', short: 'h' },
} });
if (values.help) {
  console.log(`node scripts/benchmark-runtime.mjs [--runs N] [--serial|--kwemu] [--wasm-image FILE]
                                   [--cpus N] [--memory-mib N]
Compare Node and clever-wasm over five runs each. On ARM64, --serial adds
single-threaded compilation. On Linux, --kwemu compares clever-wasm
with guest JIT off and on. Defaults are 1 CPU and 256 MiB for BusyBox,
or 2 CPUs and 2048 MiB with --wasm-image. JSON goes to stdout.`);
  process.exit(0);
}
if (values.kwemu && (values.serial || process.platform !== 'linux')) {
  throw new Error('Run --kwemu on Linux without --serial');
}
const runs = Number(values.runs);
if (!Number.isSafeInteger(runs) || runs < 1) throw new Error('Pass a positive --runs count');
const image = values['wasm-image'];
const cpuCount = values.cpus ?? (image ? '2' : '1');
const ram = values['memory-mib'] ?? (image ? '2048' : '256');
const cli = process.env.VIRLAND_CLI || fileURLToPath(new URL('./virland', import.meta.url));
const run = promisify(execFile);

async function sample(mode) {
  const root = await mkdtemp(join(tmpdir(), 'virland-bench-'));
  const env = { ...process.env, VIRLAND_STATE_DIR: root };
  delete env.CW_JIT_LAZY;
  delete env.CW_JIT_THREADS;
  delete env.CW_JIT_FORCE_THREADS;
  if (mode === 'serial') env.CW_JIT_THREADS = '1';
  if (values.kwemu) {
    delete env.CW_KWEMU_JIT_CAPS;
    delete env.CW_KWEMU_OPT;
    env.VIRLAND_LINUX_KWEMU_JIT = mode === 'kwemu' ? '1' : '0';
  }
  const runtime = mode === 'node' ? 'node' : 'clever-wasm';
  const call = async (verb, ...args) =>
    (await run(cli, [verb, 'bench', ...args], { env, timeout: 180_000 })).stdout.trim();
  const log = () => readFile(join(root, 'instances/bench/guest.log'), 'utf8');
  const id = () => call('exec', '--', 'cat', '/proc/sys/kernel/random/boot_id');
  async function wake() {
    const start = performance.now();
    const arch = await call('exec', '--', 'uname', '-m');
    const elapsed = performance.now() - start;
    assert.equal(arch, 'aarch64');
    // The NixOS console accepts commands before its name service restarts.
    // Keep that background work out of the guest CPU samples and checkpoint.
    if (values.kwemu && image) {
      await call('exec', '--', 'sh', '-ec',
        'if [ -d /run/systemd/system ]; then systemctl is-system-running --wait || systemctl is-active --quiet multi-user.target; fi');
    }
    return Math.round(elapsed);
  }
  async function timed(expected, ...args) {
    const start = performance.now();
    const output = await call('exec', '--', ...args);
    const elapsed = performance.now() - start;
    assert.equal(output, String(expected));
    return Math.round(elapsed);
  }
  let created = false;
  try {
    await call('create', '--headless', '--runtime', runtime, '--cpus', cpuCount,
      '--memory-mib', ram, ...(image ? ['--wasm-image', image] : ['--minimal']));
    created = true;
    await call('start', '--on-demand');
    const cold = await wake();
    const initialBoot = await id();
    assert.match(initialBoot, /^[0-9a-f-]{36}$/);
    await call('stop');
    await call('start', '--on-demand');
    const warm = await wake();
    const boot = await id();
    assert.match(boot, /^[0-9a-f-]{36}$/);
    assert.notEqual(boot, initialBoot);
    const workload = {};
    if (values.kwemu) {
      const engine = mode === 'kwemu' ? 'JIT' : 'interpreter';
      assert.ok((await log()).includes(`clever-wasm: kwemu ${engine}\n`), `Expected kwemu ${engine}`);
      workload.awk = await timed(21_250, 'awk',
        'BEGIN { for (i=1; i<=50000; i++) n=(n+i)%1000003; print n }');
      workload.gzip = await timed(4 * 1024 * 1024, 'sh', '-ec',
        'set -o pipefail; dd if=/dev/zero bs=65536 count=64 2>/dev/null | gzip -c | gunzip -c | wc -c');
    }
    const before = performance.now();
    await call('hibernate');
    const save = Math.round(performance.now() - before);
    const resume = await wake();
    assert.equal(await id(), boot);
    const result = { mode, cold, warm, ...workload, save, resume };
    if (runtime === 'clever-wasm') {
      const output = await log();
      if (mode === 'kwemu') {
        assert.match(output, /clever-wasm: kwemu [1-9]\d* compiled, \d+ failed/);
      }
      const stats = [...output.matchAll(/clever-wasm: (cold|warm) cache, ([\d.]+) ms open, ([\d.]+) ms compile, (\d+)\/(\d+) native/g)];
      assert.deepEqual(stats.map(m => m[1]), ['cold', 'warm', 'warm']);
      assert.deepEqual(stats.slice(1).map(m => Number(m[3])), [0, 0]);
      result.compile = Number(stats[0][3]);
      result.coldOpen = Number(stats[0][2]);
      result.warmOpen = Number(stats[1][2]);
      result.nativeFunctions = Number(stats[0][4]);
      result.definedFunctions = Number(stats[0][5]);
    }
    return result;
  } catch (error) {
    console.error((await log().catch(() => '')).slice(-1800));
    throw error;
  } finally {
    if (created) await call('stop');
    await rm(root, { recursive: true, force: true });
  }
}

const modes = values.kwemu ? ['interpreter', 'kwemu'] : ['node', 'clever-wasm'];
if (values.serial) {
  if (process.arch === 'arm64') modes.push('serial');
  else console.error('Skipping --serial because the x86-64 JIT ignores CW_JIT_THREADS.');
}
const samples = [];
for (let i = 0; i < runs; i++) {
  for (const mode of i % 2 ? modes.toReversed() : modes) {
    const result = await sample(mode);
    samples.push(result);
    console.error(`Run ${i + 1}/${runs}`, result);
  }
}
function median(xs) {
  xs.sort((a, b) => a - b);
  return (xs[Math.floor(xs.length / 2)] + xs[Math.floor((xs.length - 1) / 2)]) / 2;
}
const medians = modes.map(mode => {
  const data = samples.filter(s => s.mode === mode);
  const row = { mode };
  for (const key of Object.keys(data[0])) if (key !== 'mode') row[key] = median(data.map(s => s[key]));
  return row;
});
console.log(JSON.stringify({
  host: { platform: process.platform, release: release(), arch: process.arch,
    cpu: cpus()[0].model, logicalCPUs: cpus().length, node: process.version },
  guest: { cpus: Number(cpuCount), memoryMiB: Number(ram), image: image ?? 'minimal' },
  timeUnit: 'ms', medians, samples,
}, null, 2));
