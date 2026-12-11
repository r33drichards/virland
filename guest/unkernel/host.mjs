import { execFile, spawn, spawnSync } from 'node:child_process';
import { once } from 'node:events';
import { chmod, open, rename } from 'node:fs/promises';
import { dirname, join } from 'node:path';
import { promisify } from 'node:util';
import { linuxHost } from './options.mjs';

const execute = promisify(execFile);
export const dataLockFile = 'data.lock';

export async function withFlock(path, waitSeconds, busyMessage, action) {
  const lock = await open(path, 'a', 0o600);
  try {
    // flock locks the open file description shared by fd 3 and our fd.
    const result = spawnSync('flock', [
      '--exclusive', '--timeout', String(waitSeconds), '--conflict-exit-code', '75', '3',
    ], { stdio: ['ignore', 'ignore', 'pipe', lock.fd] });
    if (result.error) throw result.error;
    if (result.status === 75) throw new Error(busyMessage);
    if (result.status !== 0) throw new Error(result.stderr?.toString().trim() || `Could not lock ${path}`);
    return await action(lock.fd);
  } finally {
    await lock.close();
  }
}

export function diskTools(binary) {
  if (!linuxHost) {
    return {
      clone: (source, destination) => execute(binary, ['--clone-image', source, destination]),
      cloneGuest: (source, destination) => execute(binary, ['--clone-guest-disk', source, destination]),
      swapGuest: (current, replacement) => execute(binary, ['--swap-guest', current, replacement]),
      waitForGuest: directory => execute(binary, ['--wait-for-guest-disk', directory]),
      archiveGuest: (directory, archive) => execute(binary, ['--archive-guest', directory, archive]),
    };
  }

  const stopped = (directory, action) =>
    withFlock(join(directory, dataLockFile), 8, 'This guest data disk is already in use.', action);
  const clone = async (source, destination) => {
    await execute('cp', ['--reflink=auto', '--sparse=always', '--', source, destination]);
    await chmod(destination, 0o600);
  };
  return {
    clone,
    cloneGuest: (source, destination) => stopped(dirname(source), () => clone(source, destination)),
    swapGuest: (current, replacement) => stopped(current, () =>
      execute('mv', ['--exchange', '--no-copy', '-T', '--', current, replacement])),
    waitForGuest: directory => stopped(directory, () => {}),
    archiveGuest: (directory, archive) => stopped(directory, () => rename(directory, archive)),
  };
}

export async function spawnDetached(command, args, log, inherited = []) {
  const file = await open(log, 'a');
  try {
    const child = spawn(command, args, {
      detached: true,
      stdio: ['ignore', 'ignore', file.fd, ...inherited],
    });
    await once(child, 'spawn');
    child.unref();
  } finally {
    await file.close();
  }
}
