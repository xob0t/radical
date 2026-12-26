// Clean-room MIT POSIX ustar/PAX tar reader & SHA-256 verification helpers for Radical browser AOT.
// Zero external dependencies; works in both browser Web Workers and Node.js.
'use strict';

const TAR_BLOCK = 512;
const TEXT_DECODER = new TextDecoder('utf-8');
const SAFE_TAR_PATH_RE = /^[A-Za-z0-9_.+-]+(\/[A-Za-z0-9_.+-]+)*$/;

export class AotArchiveError extends Error {
  constructor(message) {
    super(message);
    this.name = 'AotArchiveError';
  }
}

function toUint8Array(data) {
  if (data instanceof Uint8Array) return data;
  if (data instanceof ArrayBuffer) return new Uint8Array(data);
  if (typeof SharedArrayBuffer !== 'undefined' && data instanceof SharedArrayBuffer) {
    return new Uint8Array(data);
  }
  if (ArrayBuffer.isView(data)) {
    return new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
  }
  throw new AotArchiveError('expected binary buffer (Uint8Array / ArrayBuffer)');
}

/**
 * Computes lowercase hex SHA-256 using Web Crypto (`crypto.subtle`).
 */
export async function sha256Hex(data) {
  const bytes = toUint8Array(data);
  // Copy into a plain ArrayBuffer view if backed by SharedArrayBuffer (SubtleCrypto rejects SAB views).
  const input =
    typeof SharedArrayBuffer !== 'undefined' && bytes.buffer instanceof SharedArrayBuffer
      ? new Uint8Array(bytes)
      : bytes;
  const digest = await globalThis.crypto.subtle.digest('SHA-256', input);
  const out = new Uint8Array(digest);
  let hex = '';
  for (let i = 0; i < out.length; i++) {
    hex += out[i].toString(16).padStart(2, '0');
  }
  return hex;
}

/**
 * Verifies exact byte length and SHA-256 digest (if provided) before trusting a downloaded artifact.
 */
export async function verifyArtifactBytes(bytes, spec, label = 'artifact') {
  const view = toUint8Array(bytes);
  if (spec && typeof spec.size === 'number' && view.byteLength !== spec.size) {
    throw new AotArchiveError(
      `${label}: size mismatch (got ${view.byteLength} bytes, expected ${spec.size})`,
    );
  }
  if (spec && typeof spec.sha256 === 'string') {
    const got = await sha256Hex(view);
    if (got !== spec.sha256.toLowerCase()) {
      throw new AotArchiveError(
        `${label}: SHA-256 mismatch (got ${got.slice(0, 16)}..., expected ${spec.sha256.slice(0, 16)}...)`,
      );
    }
  }
  return view;
}

/**
 * Decompresses gzip bytes using standard DecompressionStream('gzip') (or caller-provided gunzip).
 */
export async function gunzipBytes(gzBytes, gunzipFn = null) {
  const view = toUint8Array(gzBytes);
  if (typeof gunzipFn === 'function') {
    return toUint8Array(await gunzipFn(view));
  }
  if (typeof DecompressionStream !== 'function') {
    throw new AotArchiveError('DecompressionStream is unavailable; pass a gunzip callback');
  }
  const copy =
    typeof SharedArrayBuffer !== 'undefined' && view.buffer instanceof SharedArrayBuffer
      ? new Uint8Array(view)
      : view;
  const ds = new DecompressionStream('gzip');
  const writer = ds.writable.getWriter();
  const writePromise = writer.write(copy).then(() => writer.close());
  const reader = ds.readable.getReader();
  const chunks = [];
  let total = 0;
  try {
    while (true) {
      const { done, value } = await reader.read();
      if (done) break;
      chunks.push(value);
      total += value.byteLength;
    }
    await writePromise;
  } finally {
    reader.releaseLock();
  }
  const out = new Uint8Array(total);
  let off = 0;
  for (const c of chunks) {
    out.set(c, off);
    off += c.byteLength;
  }
  return out;
}

function readCString(bytes, start, maxLen) {
  let end = start;
  const limit = start + maxLen;
  while (end < limit && bytes[end] !== 0) end++;
  return TEXT_DECODER.decode(bytes.subarray(start, end));
}

function parseOctal(bytes, start, len) {
  const raw = readCString(bytes, start, len).trim();
  if (!raw) return 0;
  if (!/^[0-7]+$/.test(raw)) {
    throw new AotArchiveError(`invalid octal field in tar header: ${JSON.stringify(raw)}`);
  }
  const val = parseInt(raw, 8);
  if (!Number.isSafeInteger(val) || val < 0) {
    throw new AotArchiveError(`tar octal overflow: ${JSON.stringify(raw)}`);
  }
  return val;
}

function isZeroBlock(bytes, off) {
  for (let i = 0; i < TAR_BLOCK; i++) {
    if (bytes[off + i] !== 0) return false;
  }
  return true;
}

function verifyHeaderChecksum(bytes, off) {
  const expected = parseOctal(bytes, off + 148, 8);
  let sum = 0;
  for (let i = 0; i < TAR_BLOCK; i++) {
    sum += i >= 148 && i < 156 ? 32 : bytes[off + i];
  }
  if (sum !== expected) {
    throw new AotArchiveError(`tar header checksum mismatch at offset ${off} (${sum} != ${expected})`);
  }
}

function parsePaxRecords(data) {
  const out = {};
  let pos = 0;
  const text = TEXT_DECODER.decode(data);
  while (pos < text.length) {
    const sp = text.indexOf(' ', pos);
    if (sp < 0) break;
    const len = parseInt(text.slice(pos, sp), 10);
    if (!Number.isFinite(len) || len <= 0) break;
    const recordEnd = pos + len;
    const body = text.slice(sp + 1, recordEnd).replace(/\n$/, '');
    const eq = body.indexOf('=');
    if (eq > 0) {
      out[body.slice(0, eq)] = body.slice(eq + 1);
    }
    pos = recordEnd;
  }
  return out;
}

function sanitizeTarEntryPath(rawPath) {
  let p = String(rawPath).replace(/\\/g, '/');
  while (p.startsWith('./')) p = p.slice(2);
  while (p.endsWith('/')) p = p.slice(0, -1);
  if (!p || p === '.') return null;
  if (p.startsWith('/') || p.includes('\0')) {
    throw new AotArchiveError(`unsafe tar entry path: ${JSON.stringify(rawPath)}`);
  }
  const parts = p.split('/');
  for (const part of parts) {
    if (!part || part === '.' || part === '..') {
      throw new AotArchiveError(`unsafe tar traversal path: ${JSON.stringify(rawPath)}`);
    }
  }
  if (!SAFE_TAR_PATH_RE.test(p)) {
    throw new AotArchiveError(`disallowed characters in tar path: ${JSON.stringify(rawPath)}`);
  }
  return p;
}

/**
 * Unpacks an uncompressed POSIX ustar/PAX/GNU-longname tar buffer into a Map<relPath, Uint8Array>.
 * Rejects symlinks, hardlinks, device nodes, absolute paths, and `..` traversals.
 */
export function unpackTar(tarBytes, { maxFiles = 20000, maxTotalBytes = 512 * 1024 * 1024 } = {}) {
  const bytes = toUint8Array(tarBytes);
  if (bytes.byteLength % TAR_BLOCK !== 0) {
    throw new AotArchiveError(`tar length ${bytes.byteLength} is not a multiple of ${TAR_BLOCK}`);
  }
  const files = new Map();
  let totalBytes = 0;
  let off = 0;
  let pendingPax = null;
  let pendingLongName = null;

  while (off + TAR_BLOCK <= bytes.byteLength) {
    if (isZeroBlock(bytes, off)) {
      off += TAR_BLOCK;
      continue;
    }
    verifyHeaderChecksum(bytes, off);

    const nameField = readCString(bytes, off, 100);
    const typeFlag = bytes[off + 156];
    const typeChar = typeFlag === 0 ? '0' : String.fromCharCode(typeFlag);
    const prefix = readCString(bytes, off + 345, 155);
    let size = parseOctal(bytes, off + 124, 12);

    const dataStart = off + TAR_BLOCK;
    if (pendingPax && pendingPax.size !== undefined) {
      const paxSize = Number(pendingPax.size);
      if (!Number.isSafeInteger(paxSize) || paxSize < 0) {
        throw new AotArchiveError(`invalid PAX size: ${pendingPax.size}`);
      }
      size = paxSize;
    }
    const dataEnd = dataStart + size;
    if (dataEnd > bytes.byteLength) {
      throw new AotArchiveError(`truncated tar entry ${JSON.stringify(nameField)} (${size} bytes)`);
    }
    const padded = Math.ceil(size / TAR_BLOCK) * TAR_BLOCK;
    const payload = bytes.subarray(dataStart, dataEnd);
    off = dataStart + padded;

    if (typeChar === 'x') {
      pendingPax = parsePaxRecords(payload);
      continue;
    }
    if (typeChar === 'g') {
      // Global PAX header (e.g. git archive pax_global_header); ignore metadata.
      continue;
    }
    if (typeChar === 'L') {
      pendingLongName = readCString(payload, 0, payload.byteLength);
      continue;
    }

    let rawName = pendingLongName ?? (prefix ? `${prefix}/${nameField}` : nameField);
    if (pendingPax && pendingPax.path) {
      rawName = pendingPax.path;
    }
    pendingPax = null;
    pendingLongName = null;

    if (typeChar === '5') {
      // Directory entry: validate path if non-root, no payload stored.
      sanitizeTarEntryPath(rawName);
      continue;
    }
    if (typeChar !== '0') {
      throw new AotArchiveError(
        `unsupported tar entry type ${JSON.stringify(typeChar)} for ${JSON.stringify(rawName)}`,
      );
    }

    const cleanPath = sanitizeTarEntryPath(rawName);
    if (!cleanPath) {
      throw new AotArchiveError(`empty tar file path: ${JSON.stringify(rawName)}`);
    }
    if (files.size >= maxFiles) {
      throw new AotArchiveError(`tar archive exceeds maxFiles (${maxFiles})`);
    }
    totalBytes += size;
    if (totalBytes > maxTotalBytes) {
      throw new AotArchiveError(`tar archive exceeds maxTotalBytes (${maxTotalBytes})`);
    }
    // Copy slice so callers can drop the full decompressed tar buffer cleanly.
    files.set(cleanPath, new Uint8Array(payload));
  }

  return files;
}

/**
 * Convenience helper: verifies (optional) gzip archive digest, decompresses, and unpacks tar entries.
 */
export async function unpackTarGz(gzBytes, { spec = null, label = 'archive', gunzip = null, ...tarOpts } = {}) {
  const verified = await verifyArtifactBytes(gzBytes, spec, label);
  const tar = await gunzipBytes(verified, gunzip);
  return unpackTar(tar, tarOpts);
}
