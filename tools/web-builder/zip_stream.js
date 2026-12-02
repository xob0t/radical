// Generic streaming standard 32-bit ZIP_STORED writer for Chrome's FileSystemWritableFileStream.
// Writes CRC-32 directly in each Local File Header (no data descriptors, no Zip64) so PS Vita
// VitaShell / minizip reads the resulting VPK identically to Python's zipfile.ZipFile(ZIP_STORED).
'use strict';

const CHUNK_SIZE = 4 * 1024 * 1024; // 4 MiB streaming chunks
const DOS_TIME = 0;                 // 00:00:00
const DOS_DATE = ((2020 - 1980) << 9) | (1 << 5) | 1; // 2020-01-01
const MAX_ZIP32 = 0xfffffffe;
const MAX_ENTRIES = 0xffff;
const MAX_NAME_BYTES = 0xffff;
const encoder = new TextEncoder();

// Standard IEEE 802.3 CRC-32 lookup table
const CRC_TABLE = new Uint32Array(256);
for (let i = 0; i < 256; i++) {
  let c = i;
  for (let k = 0; k < 8; k++) c = (c & 1) ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);
  CRC_TABLE[i] = c >>> 0;
}

export function crc32Update(crc, bytes) {
  let c = crc ^ 0xffffffff;
  for (let i = 0; i < bytes.length; i++) {
    c = CRC_TABLE[(c ^ bytes[i]) & 0xff] ^ (c >>> 8);
  }
  return (c ^ 0xffffffff) >>> 0;
}

export function crc32Bytes(bytes) {
  return crc32Update(0, bytes);
}

async function crc32Blob(blob, onChunk) {
  let crc = 0;
  for (let off = 0; off < blob.size; off += CHUNK_SIZE) {
    const slice = blob.slice(off, Math.min(blob.size, off + CHUNK_SIZE));
    const buf = new Uint8Array(await slice.arrayBuffer());
    crc = crc32Update(crc, buf);
    if (onChunk) onChunk(buf.byteLength);
  }
  return crc >>> 0;
}

function isAscii(name) {
  for (let i = 0; i < name.length; i++) {
    if (name.charCodeAt(i) > 0x7f) return false;
  }
  return true;
}

export function validateEntryName(name) {
  if (typeof name !== 'string' || name.length === 0) {
    throw new Error('ZIP entry name must be a non-empty string.');
  }
  if (name.includes('\0') || name.includes('\\') || name.includes(':')) {
    throw new Error(`Unsupported ZIP entry name: ${JSON.stringify(name)}`);
  }
  if (name.startsWith('/') || name.endsWith('/')) {
    throw new Error(`ZIP entry name must be a relative file path: ${JSON.stringify(name)}`);
  }
  const parts = name.split('/');
  for (const part of parts) {
    if (part === '' || part === '.' || part === '..') {
      throw new Error(`Unsafe ZIP entry path segment in ${JSON.stringify(name)}`);
    }
  }
  const nameBytes = encoder.encode(name);
  if (nameBytes.byteLength > MAX_NAME_BYTES) {
    throw new Error(`ZIP entry name exceeds ${MAX_NAME_BYTES} UTF-8 bytes (${nameBytes.byteLength}).`);
  }
  return nameBytes;
}

function makeLocalHeader(nameBytes, crc, size, flags) {
  const buf = new ArrayBuffer(30 + nameBytes.length);
  const view = new DataView(buf);
  view.setUint32(0, 0x04034b50, true);
  view.setUint16(4, 20, true);         // version needed: 2.0
  view.setUint16(6, flags, true);
  view.setUint16(8, 0, true);          // method: STORED
  view.setUint16(10, DOS_TIME, true);
  view.setUint16(12, DOS_DATE, true);
  view.setUint32(14, crc >>> 0, true);
  view.setUint32(18, size >>> 0, true);
  view.setUint32(22, size >>> 0, true);
  view.setUint16(26, nameBytes.length, true);
  view.setUint16(28, 0, true);
  new Uint8Array(buf, 30).set(nameBytes);
  return new Uint8Array(buf);
}

function makeCentralHeader(entry) {
  const buf = new ArrayBuffer(46 + entry.nameBytes.length);
  const view = new DataView(buf);
  view.setUint32(0, 0x02014b50, true);
  view.setUint16(4, 20, true);         // version made by: 2.0
  view.setUint16(6, 20, true);         // version needed: 2.0
  view.setUint16(8, entry.flags, true);
  view.setUint16(10, 0, true);         // method: STORED
  view.setUint16(12, DOS_TIME, true);
  view.setUint16(14, DOS_DATE, true);
  view.setUint32(16, entry.crc >>> 0, true);
  view.setUint32(20, entry.size >>> 0, true);
  view.setUint32(24, entry.size >>> 0, true);
  view.setUint16(28, entry.nameBytes.length, true);
  view.setUint16(30, 0, true);
  view.setUint16(32, 0, true);
  view.setUint16(34, 0, true);
  view.setUint16(36, 0, true);
  view.setUint32(38, 0, true);
  view.setUint32(42, entry.offset >>> 0, true);
  new Uint8Array(buf, 46).set(entry.nameBytes);
  return new Uint8Array(buf);
}

function makeEndOfCentralDirectory(count, cdSize, cdOffset) {
  const buf = new ArrayBuffer(22);
  const view = new DataView(buf);
  view.setUint32(0, 0x06054b50, true);
  view.setUint16(4, 0, true);
  view.setUint16(6, 0, true);
  view.setUint16(8, count, true);
  view.setUint16(10, count, true);
  view.setUint32(12, cdSize >>> 0, true);
  view.setUint32(16, cdOffset >>> 0, true);
  view.setUint16(20, 0, true);
  return new Uint8Array(buf);
}

export class ZipStreamWriter {
  constructor(writable) {
    this.writable = writable;
    this.offset = 0;
    this.entries = [];
    this.finished = false;
  }

  _checkEntryCount() {
    if (this.finished) throw new Error('ZIP archive is already finalized.');
    if (this.entries.length >= MAX_ENTRIES) {
      throw new Error(`ZIP archive exceeds ${MAX_ENTRIES} entries.`);
    }
  }

  _checkByteLimit(addBytes) {
    if (this.offset + addBytes > MAX_ZIP32) {
      throw new Error('ZIP archive exceeds the 4 GiB standard ZIP limit.');
    }
  }

  async addBytes(name, data) {
    this._checkEntryCount();
    const nameBytes = validateEntryName(name);
    const bytes = data instanceof Uint8Array ? data : new Uint8Array(data);
    this._checkByteLimit(30 + nameBytes.byteLength + bytes.byteLength);
    const flags = isAscii(name) ? 0 : 0x0800;
    const crc = crc32Bytes(bytes);
    const header = makeLocalHeader(nameBytes, crc, bytes.byteLength, flags);
    const entryOffset = this.offset;
    await this.writable.write(header);
    if (bytes.byteLength > 0) await this.writable.write(bytes);
    this.offset += header.byteLength + bytes.byteLength;
    this.entries.push({
      nameBytes,
      flags,
      crc,
      size: bytes.byteLength,
      offset: entryOffset,
    });
  }

  async addBlob(name, blob, onProgress) {
    this._checkEntryCount();
    const nameBytes = validateEntryName(name);
    // Check byte limit before reading or hashing large Blobs.
    this._checkByteLimit(30 + nameBytes.byteLength + blob.size);
    const flags = isAscii(name) ? 0 : 0x0800;
    const crc = await crc32Blob(blob, (n) => onProgress && onProgress('hash', n));
    const header = makeLocalHeader(nameBytes, crc, blob.size, flags);
    const entryOffset = this.offset;
    await this.writable.write(header);
    for (let off = 0; off < blob.size; off += CHUNK_SIZE) {
      const slice = blob.slice(off, Math.min(blob.size, off + CHUNK_SIZE));
      const chunk = new Uint8Array(await slice.arrayBuffer());
      await this.writable.write(chunk);
      if (onProgress) onProgress('write', chunk.byteLength);
    }
    this.offset += header.byteLength + blob.size;
    this.entries.push({
      nameBytes,
      flags,
      crc,
      size: blob.size,
      offset: entryOffset,
    });
  }

  async finish() {
    if (this.finished) throw new Error('ZIP archive is already finalized.');
    this.finished = true;
    const cdOffset = this.offset;
    let cdSize = 0;
    for (const entry of this.entries) {
      cdSize += 46 + entry.nameBytes.length;
    }
    this._checkByteLimit(cdSize + 22);
    for (const entry of this.entries) {
      const ch = makeCentralHeader(entry);
      await this.writable.write(ch);
      this.offset += ch.byteLength;
    }
    const eocd = makeEndOfCentralDirectory(this.entries.length, cdSize, cdOffset);
    await this.writable.write(eocd);
    this.offset += eocd.byteLength;
    await this.writable.close();
    return this.offset;
  }
}
