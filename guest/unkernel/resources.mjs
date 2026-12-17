import { readFile, statfs } from 'node:fs/promises';
import { availableParallelism, cpus, freemem, totalmem } from 'node:os';
import { join } from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';

const mib = bytes => Math.floor(bytes / 1048576);
const read = path => readFile(path, 'utf8').catch(() => '');
const field = (text, key) => Number(text.match(new RegExp('^' + key + '\\s+(\\d+)', 'm'))?.[1]);

// Include visible parent limits when the process is in a nested cgroup v2.
async function groups() {
  if (process.platform !== 'linux') return [];
  const path = (await read('/proc/self/cgroup')).match(/^0::(.*)$/m)?.[1];
  if (!path) return [];
  const paths = ['/sys/fs/cgroup'];
  for (const part of path.split('/').filter(Boolean)) {
    if (part === '..') return paths;
    paths.unshift(join(paths[0], part));
  }
  return paths;
}

export function limits(parallelism, total, available, groups) {
  let cores = parallelism;
  let capacity = total;
  let headroom = available;
  for (const { cpu, max, current } of groups) {
    const [quota, period] = cpu.trim().split(/\s+/).map(Number);
    if (quota > 0 && period > 0) cores = Math.min(cores, quota / period);
    if (max.trim() && Number.isFinite(Number(max))) {
      capacity = Math.min(capacity, Number(max));
      if (current.trim() && Number.isFinite(Number(current))) headroom = Math.min(headroom, max - current);
    }
  }
  return { cores, capacity, available: Math.max(0, Math.min(headroom, capacity)) };
}

async function sample(paths) {
  for (const path of paths) {
    const usage = field(await read(join(path, 'cpu.stat')), 'usage_usec');
    if (Number.isFinite(usage)) return { usage, time: performance.now(), scope: 'cgroup', path };
  }
  const usage = cpus().reduce((sum, { times }) => sum + times.user + times.nice + times.sys + times.irq, 0);
  return { usage: usage * 1000, time: performance.now(), scope: 'system' };
}

export async function hostResources(root, instances) {
  const paths = await groups();
  const first = await sample(paths);
  const [disk, info, constraints] = await Promise.all([
    statfs(root, { bigint: true }),
    process.platform === 'linux' ? read('/proc/meminfo') : '',
    Promise.all(paths.map(async path => ({
      cpu: await read(join(path, 'cpu.max')),
      max: await read(join(path, 'memory.max')),
      current: await read(join(path, 'memory.current')),
    }))),
    delay(250),
  ]);
  const last = await sample(paths);
  const elapsed = last.time - first.time;
  const used = (last.usage - first.usage) / (elapsed * 1000);
  const availableBytes = field(info, 'MemAvailable:') * 1024;
  const { cores, capacity, available } = limits(availableParallelism(), totalmem(),
    Number.isFinite(availableBytes) ? availableBytes : freemem(), constraints);
  const running = instances.filter(i => i.state === 'running');
  const size = blocks => Number(blocks * disk.bsize / 1048576n);
  return {
    sampledAt: new Date().toISOString(),
    cpu: {
      capacityCores: cores, usageScope: last.scope, sampleMs: Math.round(elapsed),
      usedCores: first.path === last.path && used >= 0 ? Number(used.toFixed(2)) : null,
    },
    memory: { capacityMiB: mib(capacity), availableMiB: mib(available), usedMiB: mib(capacity - available) },
    stateDisk: { totalMiB: size(disk.blocks), usedMiB: size(disk.blocks - disk.bfree), availableMiB: size(disk.bavail) },
    runningGuests: {
      count: running.length,
      configuredVcpus: running.reduce((n, i) => n + i.cpus, 0),
      configuredMemoryMiB: running.reduce((n, i) => n + i.memoryMiB, 0),
    },
  };
}
