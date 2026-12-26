// Clean-room MIT POSIX ustar/PAX tar reader & SHA-256 verification helpers for Radical browser AOT.
// Zero external dependencies; works in both browser Web Workers and Node.js.
'use strict';

const TAR_BLOCK = 512;
const DEFAULT_MAX_FILES = 20000;
const DEFAULT_MAX_TOTAL_BYTES = 512 * 1024 * 1024;
const GUNZIP_INPUT_CHUNK_BYTES = 64 * 1024;
const TEXT_DECODER = new TextDecoder('utf-8');
const SAFE_TAR_PATH_RE = /^[A-Za-z0-9_.+-]+(\/[A-Za-z0-9_.+-]+)*$/;
const SHA256_HEX_RE = /^[0-9a-f]{64}$/i;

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
 * Verifies exact byte length and SHA-256 digest when a manifest spec is supplied.
 * If `spec` is non-null/non-undefined, both `size` (non-negative safe integer) and
 * `sha256` (64-hex string) are mandatory so malformed specs never disable verification.
 */
export async function verifyArtifactBytes(bytes, spec, label = 'artifact') {
  const view = toUint8Array(bytes);
  if (spec === null || spec === undefined) {
    return view;
  }
  if (typeof spec !== 'object' || Array.isArray(spec)) {
    throw new AotArchiveError(`${label}: invalid artifact specification`);
  }
  if (!Number.isSafeInteger(spec.size) || spec.size < 0) {
    throw new AotArchiveError(`${label}: manifest spec has invalid size (${JSON.stringify(spec.size)})`);
  }
  if (typeof spec.sha256 !== 'string' || !SHA256_HEX_RE.test(spec.sha256)) {
    throw new AotArchiveError(`${label}: manifest spec has invalid sha256`);
  }
  if (view.byteLength !== spec.size) {
    throw new AotArchiveError(
      `${label}: size mismatch (got ${view.byteLength} bytes, expected ${spec.size})`,
    );
  }
  const got = await sha256Hex(view);
  if (got !== spec.sha256.toLowerCase()) {
    throw new AotArchiveError(
      `${label}: SHA-256 mismatch (got ${got.slice(0, 16)}..., expected ${spec.sha256.slice(0, 16)}...)`,
    );
  }
  return view;
}

/**
 * Decompresses gzip bytes using standard DecompressionStream('gzip') (or caller-provided gunzip),
 * feeding bounded compressed chunks with backpressure and enforcing `maxBytes` during streaming so
 * oversized archives cannot exhaust browser memory (including Chromium's InflateTransformer).
 *
 * When a custom `gunzipFn` is supplied, it receives `(bytes, { maxBytes })` and MUST enforce
 * `maxBytes` internally (e.g. `zlib.gunzipSync(buf, { maxOutputLength: maxBytes })`); the returned
 * buffer is also checked against `maxBytes` as a defense-in-depth guard.
 */
export async function gunzipBytes(
  gzBytes,
  gunzipFn = null,
  { maxBytes = DEFAULT_MAX_TOTAL_BYTES, inputChunkBytes = GUNZIP_INPUT_CHUNK_BYTES } = {},
) {
  if (!Number.isSafeInteger(maxBytes) || maxBytes < 0) {
    throw new AotArchiveError(`invalid maxBytes limit: ${maxBytes}`);
  }
  if (!Number.isSafeInteger(inputChunkBytes) || inputChunkBytes < 1) {
    throw new AotArchiveError(`invalid inputChunkBytes: ${inputChunkBytes}`);
  }
  const view = toUint8Array(gzBytes);
  if (typeof gunzipFn === 'function') {
    const out = toUint8Array(await gunzipFn(view, { maxBytes }));
    if (out.byteLength > maxBytes) {
      throw new AotArchiveError(
        `decompressed archive exceeds maxBytes (${out.byteLength} > ${maxBytes})`,
      );
    }
    return out;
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
  const reader = ds.readable.getReader();

  let stopWriting = false;
  let writeError = null;
  const writePromise = (async () => {
    try {
      for (let off = 0; off < copy.byteLength; off += inputChunkBytes) {
        if (stopWriting) return;
        const end = Math.min(off + inputChunkBytes, copy.byteLength);
        await writer.ready;
        if (stopWriting) return;
        await writer.write(copy.subarray(off, end));
      }
      if (!stopWriting) {
        await writer.close();
      }
    } catch (err) {
      if (!stopWriting) {
        writeError = err;
      }
    }
  })();

  const chunks = [];
  let total = 0;
  let readError = null;
  try {
    while (true) {
      const { done, value } = await reader.read();
      if (done) break;
      const chunk = toUint8Array(value);
      if (total + chunk.byteLength > maxBytes) {
        stopWriting = true;
        const limitErr = new AotArchiveError(
          `decompressed archive exceeds maxBytes (${total + chunk.byteLength} > ${maxBytes})`,
        );
        await reader.cancel(limitErr).catch(() => {});
        await writer.abort(limitErr).catch(() => {});
        throw limitErr;
      }
      chunks.push(chunk);
      total += chunk.byteLength;
    }
  } catch (err) {
    stopWriting = true;
    readError = err;
    await reader.cancel(err).catch(() => {});
    await writer.abort(err).catch(() => {});
  } finally {
    stopWriting = true;
    await writePromise;
    try {
      reader.releaseLock();
    } catch {
      // already released
    }
    try {
      writer.releaseLock();
    } catch {
      // already released
    }
  }

  if (readError) {
    if (readError instanceof AotArchiveError) throw readError;
    throw new AotArchiveError(`gzip decompression failed: ${readError.message || readError}`);
  }
  if (writeError) {
    if (writeError instanceof AotArchiveError) throw writeError;
    throw new AotArchiveError(`gzip decompression failed: ${writeError.message || writeError}`);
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

/**
 * Parses POSIX PAX extended header records using exact UTF-8 byte lengths (not UTF-16 code units).
 * Record format: `<byte-length> <key>=<value>\n`.
 */
function parsePaxRecords(data) {
  const out = {};
  let pos = 0;
  while (pos < data.byteLength) {
    let sp = pos;
    while (sp < data.byteLength && data[sp] !== 0x20 /* ' ' */) {
      if (data[sp] < 0x30 || data[sp] > 0x39) {
        throw new AotArchiveError(`invalid PAX record length byte at offset ${sp}`);
      }
      sp++;
    }
    if (sp === pos || sp >= data.byteLength) {
      throw new AotArchiveError(`malformed PAX record length at offset ${pos}`);
    }
    const lenStr = TEXT_DECODER.decode(data.subarray(pos, sp));
    const recLen = Number(lenStr);
    if (!Number.isSafeInteger(recLen) || recLen <= (sp - pos) + 2) {
      throw new AotArchiveError(`invalid PAX record length ${JSON.stringify(lenStr)} at offset ${pos}`);
    }
    const recordEnd = pos + recLen;
    if (recordEnd > data.byteLength) {
      throw new AotArchiveError(`truncated PAX record at offset ${pos} (needs ${recLen} bytes)`);
    }
    if (data[recordEnd - 1] !== 0x0a /* '\n' */) {
      throw new AotArchiveError(`PAX record at offset ${pos} missing trailing newline`);
    }
    let eq = sp + 1;
    while (eq < recordEnd - 1 && data[eq] !== 0x3d /* '=' */) eq++;
    if (eq <= sp + 1 || eq >= recordEnd - 1) {
      throw new AotArchiveError(`malformed PAX key=value record at offset ${pos}`);
    }
    const key = TEXT_DECODER.decode(data.subarray(sp + 1, eq));
    const val = TEXT_DECODER.decode(data.subarray(eq + 1, recordEnd - 1));
    out[key] = val;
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

function registerAncestors(cleanPath, files, implicitDirs) {
  const parts = cleanPath.split('/');
  let cur = '';
  for (let i = 0; i < parts.length - 1; i++) {
    cur = cur ? `${cur}/${parts[i]}` : parts[i];
    if (files.has(cur)) {
      throw new AotArchiveError(
        `tar path conflict: ${JSON.stringify(cleanPath)} traverses regular file ${JSON.stringify(cur)}`,
      );
    }
    implicitDirs.add(cur);
  }
}

/**
 * Unpacks an uncompressed POSIX ustar/PAX/GNU-longname tar buffer into a Map<relPath, Uint8Array>.
 * Rejects symlinks, hardlinks, device nodes, absolute paths, `..` traversals, duplicate paths,
 * file/directory path collisions, dangling extended headers, and non-zero trailing data after EOF.
 */
export function unpackTar(
  tarBytes,
  { maxFiles = DEFAULT_MAX_FILES, maxTotalBytes = DEFAULT_MAX_TOTAL_BYTES } = {},
) {
  const bytes = toUint8Array(tarBytes);
  if (bytes.byteLength < 2 * TAR_BLOCK || bytes.byteLength % TAR_BLOCK !== 0) {
    throw new AotArchiveError(
      `tar length ${bytes.byteLength} must be a multiple of ${TAR_BLOCK} (>= ${2 * TAR_BLOCK})`,
    );
  }
  const files = new Map();
  const explicitDirs = new Set();
  const implicitDirs = new Set();
  let entryCount = 0;
  let totalBytes = 0;
  let off = 0;
  let pendingPax = null;
  let pendingLongName = null;
  let sawEof = false;

  while (off + TAR_BLOCK <= bytes.byteLength) {
    if (isZeroBlock(bytes, off)) {
      if (pendingPax !== null || pendingLongName !== null) {
        throw new AotArchiveError('dangling PAX/GNU extended header before end-of-archive');
      }
      if (off + 2 * TAR_BLOCK > bytes.byteLength || !isZeroBlock(bytes, off + TAR_BLOCK)) {
        throw new AotArchiveError(`invalid single zero block at offset ${off}`);
      }
      for (let z = off + 2 * TAR_BLOCK; z + TAR_BLOCK <= bytes.byteLength; z += TAR_BLOCK) {
        if (!isZeroBlock(bytes, z)) {
          throw new AotArchiveError(`unexpected non-zero block at offset ${z} after end-of-archive`);
        }
      }
      sawEof = true;
      break;
    }

    verifyHeaderChecksum(bytes, off);

    const nameField = readCString(bytes, off, 100);
    const typeFlag = bytes[off + 156];
    const typeChar = typeFlag === 0 ? '0' : String.fromCharCode(typeFlag);
    const prefix = readCString(bytes, off + 345, 155);
    let size = parseOctal(bytes, off + 124, 12);

    const dataStart = off + TAR_BLOCK;
    if (typeChar !== 'x' && typeChar !== 'g' && typeChar !== 'L' && pendingPax && pendingPax.size !== undefined) {
      if (!/^[0-9]+$/.test(pendingPax.size)) {
        throw new AotArchiveError(`invalid PAX size: ${JSON.stringify(pendingPax.size)}`);
      }
      const paxSize = Number(pendingPax.size);
      if (!Number.isSafeInteger(paxSize) || paxSize < 0) {
        throw new AotArchiveError(`invalid PAX size: ${JSON.stringify(pendingPax.size)}`);
      }
      size = paxSize;
    }
    const dataEnd = dataStart + size;
    if (dataEnd > bytes.byteLength) {
      throw new AotArchiveError(`truncated tar entry ${JSON.stringify(nameField)} (${size} bytes)`);
    }
    const padded = Math.ceil(size / TAR_BLOCK) * TAR_BLOCK;
    if (dataStart + padded > bytes.byteLength) {
      throw new AotArchiveError(`truncated tar padding for ${JSON.stringify(nameField)}`);
    }
    const payload = bytes.subarray(dataStart, dataEnd);
    off = dataStart + padded;

    if (typeChar === 'x') {
      if (pendingPax !== null) {
        throw new AotArchiveError('consecutive PAX extended headers without target entry');
      }
      pendingPax = parsePaxRecords(payload);
      continue;
    }
    if (typeChar === 'g') {
      if (pendingPax !== null || pendingLongName !== null) {
        throw new AotArchiveError('dangling PAX/GNU header before global PAX header');
      }
      parsePaxRecords(payload);
      continue;
    }
    if (typeChar === 'L') {
      if (pendingLongName !== null) {
        throw new AotArchiveError('consecutive GNU LongName headers without target entry');
      }
      pendingLongName = readCString(payload, 0, payload.byteLength);
      continue;
    }

    let rawName = pendingLongName ?? (prefix ? `${prefix}/${nameField}` : nameField);
    if (pendingPax && pendingPax.path !== undefined) {
      rawName = pendingPax.path;
    }
    pendingPax = null;
    pendingLongName = null;

    entryCount++;
    if (entryCount > maxFiles) {
      throw new AotArchiveError(`tar archive exceeds maxFiles (${maxFiles})`);
    }

    if (typeChar === '5') {
      const cleanDir = sanitizeTarEntryPath(rawName);
      if (cleanDir) {
        if (files.has(cleanDir)) {
          throw new AotArchiveError(`tar directory conflicts with regular file: ${JSON.stringify(cleanDir)}`);
        }
        if (explicitDirs.has(cleanDir)) {
          throw new AotArchiveError(`duplicate tar directory entry: ${JSON.stringify(cleanDir)}`);
        }
        registerAncestors(cleanDir, files, implicitDirs);
        explicitDirs.add(cleanDir);
        implicitDirs.add(cleanDir);
      }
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
    if (files.has(cleanPath)) {
      throw new AotArchiveError(`duplicate tar entry path: ${JSON.stringify(cleanPath)}`);
    }
    if (explicitDirs.has(cleanPath) || implicitDirs.has(cleanPath)) {
      throw new AotArchiveError(`tar regular file conflicts with directory: ${JSON.stringify(cleanPath)}`);
    }
    registerAncestors(cleanPath, files, implicitDirs);

    totalBytes += size;
    if (totalBytes > maxTotalBytes) {
      throw new AotArchiveError(`tar archive exceeds maxTotalBytes (${maxTotalBytes})`);
    }
    files.set(cleanPath, new Uint8Array(payload));
  }

  if (pendingPax !== null || pendingLongName !== null) {
    throw new AotArchiveError('dangling PAX/GNU extended header at end of archive');
  }
  if (!sawEof) {
    throw new AotArchiveError('tar archive missing end-of-archive zero blocks');
  }

  return files;
}

/**
 * Convenience helper: verifies (optional) gzip archive digest, decompresses with streaming
 * size cap, and unpacks tar entries.
 */
export async function unpackTarGz(
  gzBytes,
  {
    spec = null,
    label = 'archive',
    gunzip = null,
    maxFiles = DEFAULT_MAX_FILES,
    maxTotalBytes = DEFAULT_MAX_TOTAL_BYTES,
    maxArchiveBytes = null,
  } = {},
) {
  const verified = await verifyArtifactBytes(gzBytes, spec, label);
  const archiveCap =
    maxArchiveBytes !== null && maxArchiveBytes !== undefined
      ? maxArchiveBytes
      : maxTotalBytes + (maxFiles + 2) * TAR_BLOCK * 2;
  const tar = await gunzipBytes(verified, gunzip, { maxBytes: archiveCap });
  return unpackTar(tar, { maxFiles, maxTotalBytes });
}
