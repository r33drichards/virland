import { open, readFile, stat } from 'node:fs/promises';
import { createServer } from 'node:http';
import { createHash, randomUUID } from 'node:crypto';
import { once } from 'node:events';
import { resolve } from 'node:path';
import { Readable } from 'node:stream';
import { pipeline } from 'node:stream/promises';
import { fileURLToPath } from 'node:url';

const wasmHeader = Buffer.from([0, 97, 115, 109, 1, 0, 0, 0]);
const dataName = Buffer.from('unkernel.datadisk');
const dataHeader = Buffer.concat([encodeSize(dataName.length), dataName]);
const rootName = Buffer.from('virland.rootfs.v1');
const rootHeader = Buffer.concat([encodeSize(rootName.length), rootName]);
const sectionSizeBytes = 5;
const attachmentHeaderLength = 1 + sectionSizeBytes + rootHeader.length;
const erofsMagic = Buffer.from([0xe2, 0xe1, 0xf5, 0xe0]);

function encodeSize(size, minimumBytes = 1) {
  const bytes = [];
  while (size > 127 || bytes.length < minimumBytes - 1) {
    bytes.push((size & 127) | 128);
    size = Math.floor(size / 128);
  }
  return Buffer.from([...bytes, size]);
}

function sectionSize(bytes) {
  let size = 0;
  for (let i = 1; i < bytes.length; i++) {
    const byte = bytes[i];
    if (i === 5 && byte > 15) break;
    size += (byte & 127) * 2 ** (7 * (i - 1));
    if (byte < 128) return { size, length: i + 1 };
  }
  throw new Error('Invalid WebAssembly section size');
}

async function read(file, length, position) {
  const buffer = Buffer.allocUnsafe(length);
  let used = 0;
  while (used < length) {
    const { bytesRead } = await file.read(buffer, used, length - used, position + used);
    if (!bytesRead) throw new Error('Unexpected end of guest image');
    used += bytesRead;
  }
  return buffer;
}

async function* sections(file) {
  const { size: fileSize } = await file.stat();
  if (fileSize < wasmHeader.length || !(await read(file, wasmHeader.length, 0)).equals(wasmHeader)) {
    throw new Error('Expected a Virland Wasm guest image');
  }
  for (let section = wasmHeader.length; section < fileSize;) {
    const header = await read(file, Math.min(6, fileSize - section), section);
    const { size, length } = sectionSize(header);
    const start = section + length;
    const next = start + size;
    if (next > fileSize) throw new Error('Truncated WebAssembly section');
    if (header[0] === 0) yield { section, start, size, next, fileSize };
    section = next;
  }
}

async function locateRoot(file) {
  for await (const { section, start, size, next, fileSize } of sections(file)) {
    if (size < rootHeader.length || !(await read(file, rootHeader.length, start)).equals(rootHeader)) continue;
    const offset = start + rootHeader.length;
    const bytes = next - offset;
    if (next !== fileSize || bytes < 2048 || bytes % 512 ||
        !(await read(file, erofsMagic.length, offset + 1024)).equals(erofsMagic)) {
      throw new Error('Invalid EROFS root filesystem in Wasm guest image');
    }
    return { kernelSize: section, offset, bytes };
  }
  throw new Error('Wasm guest image is missing its Virland root filesystem');
}

// Native hosts map the kernel prefix and read the EROFS suffix directly.
// Read just the sparse data disk template without compiling a second time in V8.
export async function nativeImage(file, minimal) {
  const layout = minimal ? { kernelSize: (await file.stat()).size, offset: 0 } : await locateRoot(file);
  for await (const { start, size } of sections(file)) {
    if (size > dataHeader.length && (await read(file, dataHeader.length, start)).equals(dataHeader)) {
      return { ...layout, datadisk: await read(file, size - dataHeader.length, start + dataHeader.length) };
    }
  }
  throw new Error('Wasm image is missing the Unkernel data disk');
}

export async function checkGuestImage(path) {
  const file = await open(path, 'r');
  try {
    await locateRoot(file);
  } finally {
    await file.close();
  }
}

async function finishGuestImage(kernel, output) {
  // The build writes EROFS at the reserved offset and fills in the Wasm prefix
  // once the filesystem size is known.
  const kernelBytes = await readFile(kernel);
  const file = await open(output, 'r+');
  try {
    const { size } = await file.stat();
    const sectionLength = size - kernelBytes.length - 1 - sectionSizeBytes;
    if (sectionLength > 0xffffffff) throw new Error('Root filesystem exceeds the WebAssembly section size limit');
    if (sectionLength <= rootHeader.length) throw new Error('Missing EROFS root filesystem');
    await file.writeFile(Buffer.concat([
      kernelBytes, Buffer.of(0), encodeSize(sectionLength, sectionSizeBytes), rootHeader,
    ]));
    await locateRoot(file);
  } finally {
    await file.close();
  }
}

export async function openGuestImage(path, previous) {
  const file = await open(path, 'r');
  try {
    const { kernelSize, offset, bytes } = await locateRoot(file);
    const kernel = await read(file, kernelSize, 0);
    const route = `/${randomUUID()}`;

    // The worker accepts HTTP range disk specs. Serve just the embedded
    // filesystem and keep the large custom section out of the Wasm compiler.
    async function* blocks(start, end) {
      for (let pos = start; pos <= end;) {
        const length = Math.min(256 * 1024, end - pos + 1);
        yield await read(file, length, offset + pos);
        pos += length;
      }
    }
    // The loopback route and port change across workers. Unkernel accepts
    // the filesystem content hash as its stable read-only disk identity.
    // Avoid scanning a multi-GiB image on every wake. Rehash changed files
    // and copies, including identical content stored at another inode.
    const { dev, ino, size, ctimeNs, mtimeNs } = await file.stat({ bigint: true });
    const stamp = [dev, ino, size, ctimeNs, mtimeNs].join(':');
    let sha256 = previous?.stamp === stamp ? previous.sha256 : undefined;
    if (!sha256) {
      const hash = createHash('sha256');
      for await (const block of blocks(0, bytes - 1)) hash.update(block);
      sha256 = hash.digest('hex');
    }
    const server = createServer((request, response) => {
      if (request.url !== route || request.method !== 'GET') {
        response.writeHead(404).end();
        return;
      }
      const range = /^bytes=(\d+)-(\d+)$/.exec(request.headers.range ?? '');
      const start = range ? Number(range[1]) : bytes;
      const end = range ? Math.min(Number(range[2]), bytes - 1) : -1;
      if (start >= bytes || start > end) {
        response.writeHead(416, { 'Content-Range': `bytes */${bytes}` }).end();
        return;
      }
      response.writeHead(206, {
        'Content-Length': end - start + 1,
        'Content-Range': `bytes ${start}-${end}/${bytes}`,
        'Accept-Ranges': 'bytes',
      });
      void pipeline(Readable.from(blocks(start, end)), response).catch(() => {});
    });
    server.listen(0, '127.0.0.1');
    await once(server, 'listening');
    return {
      kernel,
      root: { stamp, sha256 },
      distro: { kind: 'http', url: `http://127.0.0.1:${server.address().port}${route}`, readOnly: true, sha256 },
      async close() {
        const closed = new Promise(resolve => server.close(resolve));
        server.closeAllConnections();
        await closed;
        await file.close();
      },
    };
  } catch (error) {
    await file.close();
    throw error;
  }
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  const [command, kernel, output] = process.argv.slice(2);
  if (command === 'offset' && kernel && !output) {
    console.log((await stat(kernel)).size + attachmentHeaderLength);
  } else if (command === 'finish' && kernel && output) {
    await finishGuestImage(kernel, output);
  } else {
    throw new Error('Usage: image.mjs offset KERNEL | finish KERNEL IMAGE');
  }
}
