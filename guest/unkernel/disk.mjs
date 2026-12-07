import { createHash } from 'node:crypto';
import { open, readFile, rename, rm, writeFile } from 'node:fs/promises';
import { join } from 'node:path';
import { dataDiskFile } from './options.mjs';

const formatFile = 'data-disk.json';
const legacyDiskFormat = 1;
// The virland.rootfs.v1 Wasm section uses this layout. A guest image that
// changes the persistent layout must use a new section and disk format.
const diskFormat = 1;

function checkDiskFormat(version) {
  if (version !== diskFormat) {
    throw new Error(`Data disk format ${version} is incompatible with Wasm disk format ${diskFormat}`);
  }
}

export function checkDiskMetadata(metadata, { legacy = false } = {}) {
  if (metadata === undefined && legacy) {
    checkDiskFormat(legacyDiskFormat);
    return;
  }
  if (!Number.isSafeInteger(metadata?.size) || metadata.size <= 0 ||
      typeof metadata.sha256 !== 'string' || !/^[a-f0-9]{64}$/.test(metadata.sha256)) {
    throw new Error('Snapshot is missing valid data disk size and SHA-256');
  }
  checkDiskFormat(metadata.formatVersion);
}

async function checkExt4(file, size) {
  const superblock = Buffer.alloc(0x154);
  const { bytesRead } = await file.read(superblock, 0, superblock.length, 1024);
  const label = superblock.toString('ascii', 0x78, 0x88).split('\0', 1)[0];
  const blockShift = superblock.readUInt32LE(0x18);
  if (bytesRead !== superblock.length || superblock.readUInt16LE(0x38) !== 0xef53 ||
      label !== 'kwdata' || blockShift > 6) {
    throw new Error('Expected an ext4 data disk labeled kwdata');
  }
  const large = (superblock.readUInt32LE(0x60) & 0x80) !== 0;
  const blocks = BigInt(superblock.readUInt32LE(0x04)) +
    (large ? BigInt(superblock.readUInt32LE(0x150)) << 32n : 0n);
  if (blocks === 0n || blocks * (1024n << BigInt(blockShift)) > BigInt(size)) {
    throw new Error('The data disk is shorter than its ext4 filesystem');
  }
}

export async function dataDiskInfo(path, { digest = false, expected } = {}) {
  const file = await open(path, 'r');
  try {
    const { size } = await file.stat();
    if (expected && size !== expected.size) {
      throw new Error(`Data disk size mismatch. Expected ${expected.size} bytes, found ${size}`);
    }
    await checkExt4(file, size);
    if (!digest && !expected) return { size };

    const hash = createHash('sha256');
    for await (const chunk of file.createReadStream({ start: 0, autoClose: false, highWaterMark: 1024 * 1024 })) {
      hash.update(chunk);
    }
    const sha256 = hash.digest('hex');
    if (expected && sha256 !== expected.sha256) throw new Error('Data disk SHA-256 mismatch');
    return { size, sha256 };
  } finally {
    await file.close();
  }
}

export async function checkInstanceDisk(directory) {
  const entry = await readFile(join(directory, formatFile), 'utf8').catch(error => {
    if (error.code !== 'ENOENT') throw error;
    return null;
  });
  const formatVersion = entry === null ? legacyDiskFormat : JSON.parse(entry)?.formatVersion;
  checkDiskFormat(formatVersion);
  await dataDiskInfo(join(directory, dataDiskFile));
  return { formatVersion, stamped: entry !== null };
}

export async function stampDataDisk(directory) {
  const sidecar = join(directory, formatFile);
  const temporary = sidecar + '.new';
  try {
    await writeFile(temporary, JSON.stringify({ formatVersion: diskFormat }) + '\n');
    await rename(temporary, sidecar);
  } finally {
    await rm(temporary, { force: true });
  }
}
