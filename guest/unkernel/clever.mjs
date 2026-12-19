import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { constants, existsSync } from 'node:fs';
import { access, open, stat } from 'node:fs/promises';
import { isAbsolute, resolve } from 'node:path';
import { buffer } from 'node:stream/consumers';
import { fileURLToPath } from 'node:url';
import { nativeImage } from './image.mjs';
import { sleepDirectory } from './options.mjs';

const packaged = fileURLToPath(new URL('../virland-clever-wasm', import.meta.url));
const checkout = fileURLToPath(new URL('../../build/clever-wasm/bin/virland-clever-wasm', import.meta.url));

export async function checkCleverHost() {
  const host = process.env.VIRLAND_CLEVER_WASM || (existsSync(packaged) ? packaged : checkout);
  if (!isAbsolute(host)) throw new Error('VIRLAND_CLEVER_WASM must be an absolute path');
  try {
    await access(host, constants.X_OK);
    if (!(await stat(host)).isFile()) throw new Error('Expected an executable file');
  } catch {
    throw new Error('Missing clever-wasm host. Run nix build .#clever-wasm -o build/clever-wasm or set VIRLAND_CLEVER_WASM');
  }
  return host;
}

// Node has no SEEK_DATA. Ask the helper about the same open file, then use
// positional reads in the worker because the two descriptors share an offset.
export async function snapshotBlocks(file, size, stride) {
  const child = spawn(await checkCleverHost(), ['--snapshot-blocks', String(stride)], {
    stdio: [file.fd, 'pipe', 'ignore'],
  });
  const [blocks, [code]] = await Promise.all([buffer(child.stdout), once(child, 'close')]);
  if (code === 0 && blocks.length === Math.ceil(size / stride) && blocks[0] && blocks.at(-1)) return blocks;
}

// The native host owns the VM. Keep the SDK's vsock implementation in this
// worker so exec, PTYs, TCP, Wayland and the desktop bridge share one link.
export async function createCleverKernel({ image, options, append, dataDisk, restore, signal }) {
  const sdk = await import('unkernel/node');
  const host = await checkCleverHost();
  const file = await open(image, 'r');
  try {
    const { kernelSize, offset, datadisk } = await nativeImage(file, options.minimal);
    const disk = await dataDisk(datadisk);
    signal.throwIfAborted();
    const child = spawn(host, [
      String(kernelSize), String(offset), String(options.cpus), String(options.memoryMiB), append,
      disk + ':rw', resolve('../../clever-wasm'), sleepDirectory + '.new/memory', restore ?? '',
    ], {
      // Retain the supervisor's lock until the native disk owner exits.
      stdio: ['pipe', 'pipe', 'pipe', 'pipe', 4, file.fd],
    });
    await once(child, 'spawn');
    return await attach(child, sdk, signal);
  } finally {
    await file.close();
  }
}

async function attach(child, { VsockHost, connectGuest, execSubprocess, spawnPty, spawnSubprocess }, signal) {
  const link = child.stdio[3];
  const ready = Promise.withResolvers();
  let diagnostic = '';
  let saving, failure;
  const fail = error => {
    if (failure) return;
    failure = error;
    child.kill('SIGKILL');
  };
  child.on('error', fail);
  child.stdin.on('error', fail);
  child.stderr.on('data', bytes => {
    process.stderr.write(bytes);
    diagnostic = (diagnostic + bytes).slice(-1024);
  });
  link.on('error', fail);
  const vsock = new VsockHost({
    send(packet) {
      const frame = Buffer.allocUnsafe(4 + packet.length);
      frame.writeUInt32LE(packet.length);
      frame.set(packet, 4);
      link.write(frame);
    },
  });
  const exited = new Promise(resolve => child.once('close', (code, sig) => {
    const detail = diagnostic.trimEnd().split('\n').at(-1);
    const reason = failure?.message ?? (detail.startsWith('clever-unkernel: ')
      ? detail.replace('clever-unkernel:', 'clever-wasm:')
      : `clever-wasm exited with ${sig || 'code ' + code}`);
    vsock.shutdown(reason);
    ready.reject(new Error(reason));
    saving?.reject(new Error(reason));
    resolve({ code: failure ? 1 : code ?? 1, reason });
  }));

  // See host/clever-wasm/runner.c. A socket read can split a length, split a
  // packet or contain several packets. Never trust a length before reading.
  let length;
  link.on('readable', () => {
    try {
      for (;;) {
        if (length === undefined) {
          const header = link.read(4);
          if (!header) return;
          length = header.readUInt32LE();
          if (length > 65536 + 44) throw new Error('Oversized clever-wasm packet');
        }
        const data = length ? link.read(length) : Buffer.alloc(0);
        if (!data) return;
        length = undefined;
        if (!data.length) ready.resolve();
        else if (data.length === 8) vsock.deviceReady(data.readUInt32LE(), data.readUInt32LE(4));
        else if (data.length === 1 && saving) {
          if (data[0]) saving.resolve();
          else saving.reject(new Error('clever-wasm could not save the machine'));
        } else if (data.length >= 44) vsock.receive(data);
        else throw new Error('Invalid clever-wasm control frame');
      }
    } catch (error) { fail(error); }
  });

  const boot = AbortSignal.any([signal, AbortSignal.timeout(90_000)]);
  const abort = () => fail(boot.reason);
  boot.addEventListener('abort', abort, { once: true });
  try {
    if (boot.aborted) abort();
    await ready.promise;
  } finally {
    boot.removeEventListener('abort', abort);
  }

  return {
    vsock, exited,
    onOutput: callback => child.stdout.on('data', callback),
    start: () => child.stdin.write(Buffer.of(1)),
    exec: (...args) => execSubprocess(vsock, ...args),
    connect: (...args) => connectGuest(vsock, ...args),
    spawn(file, args, opts) {
      return (opts.pty === false ? spawnSubprocess : spawnPty)(vsock, file, args, opts);
    },
    async saveMemory(commit) {
      if (child.exitCode !== null || child.signalCode) throw new Error('clever-wasm has exited');
      if (saving) throw new Error('A save is already in progress');
      saving = Promise.withResolvers();
      try {
        link.write(Buffer.alloc(4));
        await saving.promise;
        let committed = false;
        try {
          await commit();
          committed = true;
        } finally {
          child.stdin.write(Buffer.of(Number(committed)));
        }
        await exited;
      } finally {
        saving = undefined;
      }
    },
    stop() {
      child.kill('SIGKILL');
      return exited;
    },
  };
}
