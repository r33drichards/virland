import { createHash } from 'node:crypto';
import { existsSync } from 'node:fs';
import { mkdir, open, readFile, rename, rm, writeFile } from 'node:fs/promises';
import { decodeSnapshot, encodeSnapshot } from 'unkernel/node';
import { sleepDirectory } from './options.mjs';

// Relative to the locked instance directory. The .img and its .kwsnap
// generation sidecar stay in place throughout a save/restore cycle.
const staging = sleepDirectory + '.new';
const digest = bytes => createHash('sha256').update(bytes).digest('hex');

// Native snapshots are sparse and span all guest RAM. Hash their logical
// size, then each nonzero 256 KiB block with its offset. A hole and an
// explicit run of zeros are equivalent, regardless of disk allocation.
async function sparseDigest(path) {
  const file = await open(path, 'r');
  try {
    const { size } = await file.stat();
    const hash = createHash('sha256').update(String(size) + '\n');
    const { snapshotBlocks } = await import('./clever.mjs');
    const buffer = Buffer.allocUnsafe(1024 * 1024);
    const blocks = await snapshotBlocks(file, size, buffer.length);
    const zero = Buffer.alloc(256 * 1024);
    for (let offset = 0; offset < size; offset += buffer.length) {
      if (blocks?.[offset / buffer.length] === 0) continue;
      const length = Math.min(buffer.length, size - offset);
      for (let used = 0; used < length;) {
        const { bytesRead } = await file.read(buffer, used, length - used, offset + used);
        if (!bytesRead) throw new Error('Truncated hibernation');
        used += bytesRead;
      }
      for (let i = 0; i < length; i += zero.length) {
        const block = buffer.subarray(i, Math.min(i + zero.length, length));
        if (!block.equals(zero.subarray(0, block.length))) hash.update(String(offset + i) + '\n').update(block);
      }
    }
    return hash.digest('hex');
  } finally {
    await file.close();
  }
}

async function syncDirectory(path) {
  const dir = await open(path, 'r');
  try { await dir.sync(); } finally { await dir.close(); }
}

export async function hibernate(vm, captureState) {
  if (existsSync(sleepDirectory)) throw new Error('A hibernation already exists');
  // Check eligibility before doing an expensive snapshot. A display may
  // connect while tasks park, so check again and record the frozen state
  // inside commit, where a rejection still releases the running guest.
  captureState();
  await rm(staging, { recursive: true, force: true });
  await mkdir(staging, { mode: 0o700 });
  let published = false;
  let writing;
  try {
    if (vm.saveMemory) {
      // The native runner keeps the vCPUs parked until this callback settles.
      await vm.saveMemory(async () => {
        const state = captureState();
        await publish(state, await sparseDigest(staging + '/memory'));
      });
      return;
    }
    // The SDK releases the parked tasks if commit rejects or times out.
    // Never publish partial bytes or a snapshot the guest ran past.
    await vm.snapshot({
      commitTimeoutMs: 120_000,
      commit(snapshot, signal) {
        writing = store(snapshot, signal);
        return writing;
      },
    });
  } catch (error) {
    // The SDK can abort a commit before the last async write has returned.
    await writing?.catch(() => {});
    if (published) await rm(sleepDirectory, { recursive: true, force: true });
    await rm(staging, { recursive: true, force: true });
    throw error;
  }

  async function store(snapshot, signal) {
    const state = captureState();
    const bytes = encodeSnapshot(snapshot);
    await writeFile(staging + '/memory', bytes, { signal, mode: 0o600, flush: true });
    await publish(state, digest(bytes), signal);
  }

  async function publish(state, sha256, signal) {
    const manifest = { version: 1, ...state, sha256 };
    await writeFile(staging + '/manifest.json', JSON.stringify(manifest), { signal, mode: 0o600, flush: true });
    await syncDirectory(staging);
    signal?.throwIfAborted();
    await rename(staging, sleepDirectory);
    published = true;
    await syncDirectory('.');
    signal?.throwIfAborted();
  }
}

// A busy VM can exceed readFile's 2 GiB limit even after dropping caches.
async function readMemory() {
  const file = await open(sleepDirectory + '/memory', 'r');
  try {
    const { size } = await file.stat();
    const bytes = new Uint8Array(size);
    for (let offset = 0; offset < size;) {
      const length = Math.min(size - offset, 4 * 1024 * 1024);
      const { bytesRead } = await file.read(bytes, offset, length);
      if (!bytesRead) throw new Error('Truncated hibernation');
      offset += bytesRead;
    }
    return bytes;
  } finally {
    await file.close();
  }
}

export async function readHibernation(options) {
  if (!existsSync(sleepDirectory)) return;
  const state = JSON.parse(await readFile(sleepDirectory + '/manifest.json', 'utf8'));
  if (state.version !== 1 || state.memoryMiB !== options.memoryMiB || state.cpus !== options.cpus ||
      (state.runtime ?? 'node') !== options.runtime || state.desktop !== options.desktop || state.minimal !== options.minimal) {
    throw new Error('Hibernation settings do not match the instance');
  }
  if (options.runtime === 'clever-wasm') {
    const restore = sleepDirectory + '/memory';
    if (await sparseDigest(restore) !== state.sha256) throw new Error('Hibernation checksum mismatch');
    return { state, restore };
  }
  const bytes = await readMemory();
  if (digest(bytes) !== state.sha256) throw new Error('Hibernation checksum mismatch');
  return { state, restore: decodeSnapshot(bytes) };
}

export async function consumeHibernation() {
  // Only consume after createKernel has verified the kernel, disks and
  // devices. This checkpoint must never be replayed after the first write.
  await rename(sleepDirectory, staging);
  await syncDirectory('.');
  await rm(staging, { recursive: true, force: true });
}
