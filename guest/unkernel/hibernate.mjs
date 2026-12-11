import { createHash } from 'node:crypto';
import { existsSync } from 'node:fs';
import { mkdir, open, readFile, rename, rm, writeFile } from 'node:fs/promises';
import { decodeSnapshot, encodeSnapshot } from 'unkernel/node';
import { sleepDirectory } from './options.mjs';

// Relative to the locked instance directory. The .img and its .kwsnap
// generation sidecar stay in place throughout a save/restore cycle.
const staging = sleepDirectory + '.new';
const digest = bytes => createHash('sha256').update(bytes).digest('hex');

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
    const manifest = { version: 1, ...state, sha256: digest(bytes) };
    const options = { signal, mode: 0o600, flush: true };
    await writeFile(staging + '/memory', bytes, options);
    await writeFile(staging + '/manifest.json', JSON.stringify(manifest), options);
    await syncDirectory(staging);
    signal.throwIfAborted();
    await rename(staging, sleepDirectory);
    published = true;
    await syncDirectory('.');
    signal.throwIfAborted();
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
      state.desktop !== options.desktop || state.minimal !== options.minimal) {
    throw new Error('Hibernation settings do not match the instance');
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
