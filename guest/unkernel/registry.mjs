import { execFile } from 'node:child_process';
import { randomUUID } from 'node:crypto';
import { existsSync } from 'node:fs';
import { mkdir, rename, rm } from 'node:fs/promises';
import { join } from 'node:path';
import { promisify } from 'node:util';
import { checkGuestImage } from './image.mjs';

const execute = promisify(execFile);

export async function pullGuestImage(stateRoot, reference) {
  let image;
  try {
    const { stdout } = await execute('crane', ['digest', '--platform', 'wasi/wasm', '--full-ref', '--', reference]);
    image = stdout.trim();
  } catch (error) {
    if (error.code === 'ENOENT') throw new Error('Install crane to use --image');
    throw error;
  }
  const digest = /@sha256:([0-9a-f]{64})$/.exec(image)?.[1];
  if (!digest) throw new Error(`Expected a SHA-256 image digest for ${reference}`);

  const directory = join(stateRoot, 'images');
  const wasmImage = join(directory, `sha256-${digest}.wasm`);
  if (existsSync(wasmImage)) {
    await checkGuestImage(wasmImage);
    return { image, wasmImage };
  }

  await mkdir(directory, { recursive: true });
  const temporary = join(directory, `.pull-${randomUUID()}`);
  try {
    // Stream only the guest to disk. Never unpack registry paths into the host.
    console.error(`Pulling ${image}`);
    await execute('bash', ['-o', 'pipefail', '-c',
      'crane export --platform wasi/wasm -- "$1" - | tar -xOf - computer-use.wasm > "$2"',
      'virland', image, temporary]);
    await checkGuestImage(temporary);
    await rename(temporary, wasmImage);
    return { image, wasmImage };
  } finally {
    await rm(temporary, { force: true });
  }
}
