// Clean-room MIT JavaScript ES module for generating PS Vita FSELF executables (eboot.bin)
// from a VitaSDK .velf (ET_SCE_RELEXEC / ET_SCE_EXEC), matching `vita-make-fself -c -s`.
// Works in Browser, Web Worker, and Node.js with zero npm dependencies.
'use strict';

export const SCE_MAGIC = 0x00454353; // "SCE\0" (little-endian)
export const SCE_HEADER_VERSION = 3;
export const SCE_HEADER_TYPE_SELF = 1;
export const SCE_HEADER_LEN = 0x1000;
export const SCE_SECURITY_HEADER_LEN = 0x800;

export const SCE_SELF_TYPE_KERNEL = 7;
export const SCE_SELF_TYPE_NPDRM = 8;
export const SCE_SELF_TYPE_KBL = 9;
export const SCE_SELF_TYPE_SECURITY = 0xB;
export const SCE_SELF_TYPE_USER = 0xD;

export const ET_SCE_EXEC = 0xFE00;
export const ET_SCE_RELEXEC = 0xFE04;

// PS Vita homebrew Program Authority IDs (PAID) matching vita-make-fself:
//   unsafe (default without -s): 0x2F00000000000001
//   safe (-s):                   0x2F00000000000002
//   secret-safe (-ss):           0x2F00000000000003
export const AUTHID_UNSAFE = 0x2F00000000000001n;
export const AUTHID_SAFE = 0x2F00000000000002n;
export const AUTHID_SECRET_SAFE = 0x2F00000000000003n;

export const COMPRESSION_NONE = 1;
export const COMPRESSION_DEFLATE = 2;
export const ENCRYPTION_ENCRYPTED = 1;
export const ENCRYPTION_PLAIN = 2;

const PT_LOAD = 1;
const MAX_U64 = 0xFFFFFFFFFFFFFFFFn;
const MAX_SAFE_BIGINT = BigInt(Number.MAX_SAFE_INTEGER);
const SCE_HEADER_SIZE = 0x80;
const SCE_APPINFO_SIZE = 0x20;
const ELF32_EHDR_SIZE = 0x34;
const ELF32_PHDR_SIZE = 0x20;
const SEGMENT_INFO_SIZE = 0x20;
const SCE_VERSION_SIZE = 0x10;
const CONTROLINFO_4_SIZE = 0x50;
const CONTROLINFO_5_SIZE = 0x110;
const CONTROLINFO_6_SIZE = 0x110;
const CONTROLINFO_7_SIZE = 0x50;
const MODULE_INFO_NID_OFFSET = 0x34; // offsetof(sce_module_info_raw, module_nid)
const MODULE_INFO_MIN_SIZE = 0x5C;
const SEGMENT_ALIGNMENT = 0x10;

// Standard 20-byte constant placed in SCE_controlinfo_4 before the 32-byte ELF SHA-256 digest.
export const DIGEST_CONSTANT = new Uint8Array([
  0x62, 0x7C, 0xB1, 0x80, 0x8A, 0xB9, 0x38, 0xE3, 0x2C, 0x8C,
  0x09, 0x17, 0x08, 0x72, 0x6A, 0x57, 0x9E, 0x25, 0x86, 0xE4,
]);

export class FselfError extends Error {
  constructor(message) {
    super(message);
    this.name = 'FselfError';
  }
}

function toUint8Array(data) {
  if (data instanceof Uint8Array) return data;
  if (ArrayBuffer.isView(data)) {
    return new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
  }
  if (data instanceof ArrayBuffer || (typeof SharedArrayBuffer !== 'undefined' && data instanceof SharedArrayBuffer)) {
    return new Uint8Array(data);
  }
  throw new FselfError('expected Uint8Array or ArrayBuffer');
}

function concatUint8Arrays(parts) {
  let total = 0;
  for (let i = 0; i < parts.length; i++) total += parts[i].byteLength;
  const out = new Uint8Array(total);
  let pos = 0;
  for (let i = 0; i < parts.length; i++) {
    out.set(parts[i], pos);
    pos += parts[i].byteLength;
  }
  return out;
}

async function sha256(bytes) {
  // SubtleCrypto rejects SharedArrayBuffer-backed views in browsers; copy only if shared.
  let view = bytes;
  if (typeof SharedArrayBuffer !== 'undefined' && bytes.buffer instanceof SharedArrayBuffer) {
    view = new Uint8Array(bytes);
  }
  return new Uint8Array(await globalThis.crypto.subtle.digest('SHA-256', view));
}

async function runWebStreamTransform(stream, input) {
  const writer = stream.writable.getWriter();
  const reader = stream.readable.getReader();
  const chunks = [];
  const CHUNK = 1 << 20;

  const writePromise = (async () => {
    try {
      if (input.byteLength === 0) {
        await writer.close();
        return;
      }
      for (let off = 0; off < input.byteLength; off += CHUNK) {
        const end = Math.min(off + CHUNK, input.byteLength);
        let slice = input.subarray(off, end);
        if (typeof SharedArrayBuffer !== 'undefined' && slice.buffer instanceof SharedArrayBuffer) {
          slice = new Uint8Array(slice);
        }
        await writer.write(slice);
      }
      await writer.close();
    } catch (err) {
      await writer.abort(err).catch(() => {});
      throw err;
    }
  })();

  const readPromise = (async () => {
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      chunks.push(value instanceof Uint8Array ? value : new Uint8Array(value));
    }
  })();

  await Promise.all([writePromise, readPromise]);
  return concatUint8Arrays(chunks);
}

// Default RFC 1950 zlib deflate using Web CompressionStream('deflate'), with Node.js node:zlib fallback.
export async function defaultZlibDeflate(bytes) {
  const input = toUint8Array(bytes);
  if (typeof globalThis.CompressionStream === 'function') {
    return runWebStreamTransform(new globalThis.CompressionStream('deflate'), input);
  }
  const zlib = await import('node:zlib');
  const out = zlib.deflateSync(input, { level: zlib.constants.Z_BEST_COMPRESSION });
  return new Uint8Array(out.buffer, out.byteOffset, out.byteLength);
}

// Default RFC 1950 zlib inflate using Web DecompressionStream('deflate'), with Node.js node:zlib fallback.
// FSELF segment_info.length includes 0..3 bytes of 4-byte zero padding after the zlib trailer;
// Web DecompressionStream rejects trailing bytes after stream end, so we trim up to 3 trailing zero
// padding bytes on retry.
export async function defaultZlibInflate(bytes) {
  const input = toUint8Array(bytes);
  if (typeof globalThis.DecompressionStream === 'function') {
    let lastErr = null;
    for (let trim = 0; trim <= 3; trim++) {
      if (trim > 0 && (input.byteLength < trim || input[input.byteLength - trim] !== 0)) {
        break;
      }
      const slice = trim === 0 ? input : input.subarray(0, input.byteLength - trim);
      try {
        return await runWebStreamTransform(new globalThis.DecompressionStream('deflate'), slice);
      } catch (err) {
        lastErr = err;
      }
    }
    throw lastErr;
  }
  const zlib = await import('node:zlib');
  const out = zlib.inflateSync(input);
  return new Uint8Array(out.buffer, out.byteOffset, out.byteLength);
}

function parseAuthId(authid) {
  let val;
  if (typeof authid === 'bigint') {
    val = authid;
  } else if (typeof authid === 'number') {
    if (!Number.isSafeInteger(authid) || authid < 0) {
      throw new RangeError(
        `authid number ${authid} must be a non-negative safe integer; pass a BigInt or integer string for 64-bit PAIDs`
      );
    }
    val = BigInt(authid);
  } else if (typeof authid === 'string') {
    const trimmed = authid.trim();
    if (!/^(?:0[xX][0-9a-fA-F]+|[0-9]+)$/.test(trimmed)) {
      throw new TypeError(`invalid authid string: ${JSON.stringify(authid)}`);
    }
    val = BigInt(trimmed);
  } else {
    throw new TypeError(`authid must be a BigInt, safe integer Number, or integer string (got ${typeof authid})`);
  }
  if (val < 0n || val > MAX_U64) {
    throw new RangeError(`authid 0x${val.toString(16)} is outside unsigned 64-bit range [0, 0xFFFFFFFFFFFFFFFF]`);
  }
  return val;
}

function resolveAuthId(options) {
  if (options.authid !== undefined && options.authid !== null) {
    return parseAuthId(options.authid);
  }
  const safe = options.safe === undefined ? true : options.safe;
  if (safe === false || safe === 0) return AUTHID_UNSAFE;
  if (safe === true || safe === 2 || safe === 'safe') return AUTHID_SAFE;
  if (safe === 3 || safe === 'secret' || safe === 'secret-safe') return AUTHID_SECRET_SAFE;
  throw new FselfError(`invalid safe option: ${String(safe)}`);
}

function bigToSafeNumber(val, label) {
  if (val > MAX_SAFE_BIGINT) {
    throw new FselfError(`${label} exceeds Number.MAX_SAFE_INTEGER: 0x${val.toString(16)}`);
  }
  return Number(val);
}

function checkFselfRange(offset, size, totalLen, label, minOffset = 0) {
  if (offset < minOffset || size < 0 || offset > totalLen || size > totalLen - offset) {
    throw new FselfError(
      `${label} [0x${offset.toString(16)}..0x${(offset + size).toString(16)}) ` +
      `is out of bounds (valid range [0x${minOffset.toString(16)}..0x${totalLen.toString(16)}])`
    );
  }
}

// Computes vita-make-fself's module NID: big-endian first 4 bytes of SHA-256(SHA-256(velfBytes)).
export async function computeModuleNid(velfBytes) {
  const first = await sha256(toUint8Array(velfBytes));
  const second = await sha256(first);
  return ((second[0] << 24) | (second[1] << 16) | (second[2] << 8) | second[3]) >>> 0;
}

/**
 * Wraps a PS Vita .velf (ET_SCE_RELEXEC or ET_SCE_EXEC) into an FSELF (eboot.bin).
 * Defaults match `vita-make-fself -c -s` (compressed, safe mode).
 *
 * Options:
 *   - compressed: boolean (default true) — zlib deflate each segment (`-c`)
 *   - safe: boolean | 'safe' | 'secret' | 0 | 2 | 3 (default true -> safe, 0x2F00000000000002n)
 *   - authid: bigint | string | number | null (default null) — explicit PAID (`-a`), overrides `safe`
 *   - noAslr: boolean (default false) — disable ASLR (`-na`)
 *   - selfType: number (default SCE_SELF_TYPE_NPDRM = 8)
 *   - memBudget: number (default 0) — total memory budget in KiB (`-m`)
 *   - phycontMemBudget: number (default 0) — phycont budget in KiB (`-pm`)
 *   - attributeCinfo: number (default 0) — control info 6 attr word (`-at`)
 *   - patchModuleNid: boolean (default true) — write double-SHA256 module NID into sce_module_info
 *   - compress: (Uint8Array) => Promise<Uint8Array> | Uint8Array (optional custom zlib deflate)
 *
 * Returns: { bytes: Uint8Array, stats: { ... } }
 */
export async function makeFself(velfBytes, options = {}) {
  const src = toUint8Array(velfBytes);
  if (src.byteLength < ELF32_EHDR_SIZE) {
    throw new FselfError('input is smaller than an ELF32 header');
  }
  if (src[0] !== 0x7F || src[1] !== 0x45 || src[2] !== 0x4C || src[3] !== 0x46 || src[4] !== 1 || src[5] !== 1) {
    throw new FselfError('input is not a little-endian ELF32');
  }

  // Work on a private copy so module_nid patching never mutates caller's buffer.
  const input = new Uint8Array(src.byteLength);
  input.set(src);
  const inView = new DataView(input.buffer);

  const eType = inView.getUint16(0x10, true);
  const eEntry = inView.getUint32(0x18, true);
  const ePhoff = inView.getUint32(0x1C, true);
  const ePhentsize = inView.getUint16(0x2A, true);
  const ePhnum = inView.getUint16(0x2C, true);

  if (ePhentsize < ELF32_PHDR_SIZE) {
    throw new FselfError(`invalid e_phentsize: ${ePhentsize}`);
  }
  if (ePhoff + ePhnum * ePhentsize > input.byteLength) {
    throw new FselfError('program headers extend past end of input .velf');
  }

  const phdrs = [];
  for (let i = 0; i < ePhnum; i++) {
    const base = ePhoff + i * ePhentsize;
    const ph = {
      p_type: inView.getUint32(base + 0, true),
      p_offset: inView.getUint32(base + 4, true),
      p_vaddr: inView.getUint32(base + 8, true),
      p_paddr: inView.getUint32(base + 12, true),
      p_filesz: inView.getUint32(base + 16, true),
      p_memsz: inView.getUint32(base + 20, true),
      p_flags: inView.getUint32(base + 24, true),
      p_align: inView.getUint32(base + 28, true),
    };
    if (ph.p_offset + ph.p_filesz > input.byteLength) {
      throw new FselfError(`program header ${i} data extends past end of input .velf`);
    }
    if (ph.p_type === PT_LOAD && ph.p_memsz < ph.p_filesz) {
      throw new FselfError(`PT_LOAD program header ${i} has p_memsz (${ph.p_memsz}) < p_filesz (${ph.p_filesz})`);
    }
    phdrs.push(ph);
  }

  // Compute and patch module_nid before hashing the modified ELF for controlinfo_4.
  const modNid = await computeModuleNid(input);
  const patchModuleNid = options.patchModuleNid !== false;
  if (patchModuleNid) {
    if (eType === ET_SCE_EXEC) {
      if (ePhnum < 1) throw new FselfError('ET_SCE_EXEC has no program headers');
      const segPhdr = phdrs[0];
      if (segPhdr.p_type !== PT_LOAD) {
        throw new FselfError(`ET_SCE_EXEC segment 0 is not PT_LOAD (p_type=0x${segPhdr.p_type.toString(16)})`);
      }
      const modOff = segPhdr.p_paddr;
      if (modOff + MODULE_INFO_MIN_SIZE > segPhdr.p_filesz) {
        throw new FselfError(
          `ET_SCE_EXEC sce_module_info at seg 0 offset 0x${modOff.toString(16)} ` +
          `exceeds p_filesz 0x${segPhdr.p_filesz.toString(16)}`
        );
      }
      const infoOff = segPhdr.p_offset + modOff;
      if (infoOff + MODULE_INFO_MIN_SIZE > input.byteLength) {
        throw new FselfError(`ET_SCE_EXEC sce_module_info at 0x${infoOff.toString(16)} is out of bounds`);
      }
      inView.setUint32(infoOff + MODULE_INFO_NID_OFFSET, modNid, true);
    } else if (eType === ET_SCE_RELEXEC) {
      const seg = eEntry >>> 30;
      const off = eEntry & 0x3FFFFFFF;
      if (seg >= ePhnum) {
        throw new FselfError(`ET_SCE_RELEXEC e_entry segment ${seg} >= e_phnum ${ePhnum}`);
      }
      const segPhdr = phdrs[seg];
      if (segPhdr.p_type !== PT_LOAD) {
        throw new FselfError(
          `ET_SCE_RELEXEC e_entry segment ${seg} is not PT_LOAD (p_type=0x${segPhdr.p_type.toString(16)})`
        );
      }
      if (off + MODULE_INFO_MIN_SIZE > segPhdr.p_filesz) {
        throw new FselfError(
          `ET_SCE_RELEXEC sce_module_info at seg ${seg} offset 0x${off.toString(16)} ` +
          `exceeds p_filesz 0x${segPhdr.p_filesz.toString(16)}`
        );
      }
      const infoOff = segPhdr.p_offset + off;
      if (infoOff + MODULE_INFO_MIN_SIZE > input.byteLength) {
        throw new FselfError(`ET_SCE_RELEXEC sce_module_info at 0x${infoOff.toString(16)} is out of bounds`);
      }
      inView.setUint32(infoOff + MODULE_INFO_NID_OFFSET, modNid, true);
    }
  }

  const elfDigest = await sha256(input);

  const compressed = options.compressed !== false;
  const noAslr = Boolean(options.noAslr);
  const selfType = options.selfType === undefined ? SCE_SELF_TYPE_NPDRM : (options.selfType >>> 0);
  const isSecurity = selfType === SCE_SELF_TYPE_SECURITY;
  const authid = resolveAuthId(options);
  const memBudget = (options.memBudget || 0) >>> 0;
  const phycontMemBudget = (options.phycontMemBudget || 0) >>> 0;
  const attributeCinfo = (options.attributeCinfo || 0) >>> 0;
  const compressFn = options.compress || defaultZlibDeflate;

  // Layout offsets in the SELF header region.
  const headerLen = isSecurity ? SCE_SECURITY_HEADER_LEN : SCE_HEADER_LEN;
  const metadataOffset = isSecurity ? 0x370 : 0x600;
  const sdkType = isSecurity ? 0x40 : 0xC0;
  const appinfoOffset = SCE_HEADER_SIZE; // 0x80
  const elfOffset = SCE_HEADER_SIZE + SCE_APPINFO_SIZE; // 0xA0
  const phdrOffset = (elfOffset + ELF32_EHDR_SIZE + 0xF) & ~0xF; // 0xE0
  const sectionInfoOffset = phdrOffset + ELF32_PHDR_SIZE * ePhnum;
  const sceversionOffset = sectionInfoOffset + SEGMENT_INFO_SIZE * ePhnum;
  const controlinfoOffset = sceversionOffset + SCE_VERSION_SIZE;
  const controlinfoSize = isSecurity
    ? (CONTROLINFO_4_SIZE + CONTROLINFO_6_SIZE + CONTROLINFO_7_SIZE)
    : (CONTROLINFO_4_SIZE + CONTROLINFO_5_SIZE + CONTROLINFO_6_SIZE + CONTROLINFO_7_SIZE);

  if (controlinfoOffset + controlinfoSize > headerLen) {
    throw new FselfError(`SELF header metadata (0x${(controlinfoOffset + controlinfoSize).toString(16)}) exceeds header_len (0x${headerLen.toString(16)})`);
  }

  // Prepare segment payloads (compressing if enabled) and compute exact offsets.
  const segPayloads = new Array(ePhnum);
  const segInfos = new Array(ePhnum);
  let cursor = headerLen;
  let totalRawBytes = 0;
  let totalStoredBytes = 0;

  for (let i = 0; i < ePhnum; i++) {
    const ph = phdrs[i];
    const raw = input.subarray(ph.p_offset, ph.p_offset + ph.p_filesz);
    totalRawBytes += raw.byteLength;
    let payload;
    let compMode;
    if (compressed) {
      payload = toUint8Array(await compressFn(raw));
      compMode = COMPRESSION_DEFLATE;
    } else {
      payload = raw;
      compMode = COMPRESSION_NONE;
    }
    const pad4 = ((payload.byteLength + 3) & ~3) - payload.byteLength;
    const paddedLen = payload.byteLength + pad4;
    const segOffset = cursor;
    segPayloads[i] = payload;
    segInfos[i] = {
      offset: segOffset,
      length: paddedLen,
      rawLength: payload.byteLength,
      compression: compMode,
      encryption: ENCRYPTION_PLAIN,
    };
    totalStoredBytes += paddedLen;
    cursor = segOffset + paddedLen;
    if (i + 1 < ePhnum) {
      const pad16 = (SEGMENT_ALIGNMENT - (cursor & (SEGMENT_ALIGNMENT - 1))) & (SEGMENT_ALIGNMENT - 1);
      cursor += pad16;
    }
  }

  const selfFilesize = cursor;
  const out = new Uint8Array(selfFilesize);
  const view = new DataView(out.buffer);

  // 1. SCE_header (0x00..0x7F)
  view.setUint32(0x00, SCE_MAGIC, true);
  view.setUint32(0x04, SCE_HEADER_VERSION, true);
  view.setUint16(0x08, sdkType, true);
  view.setUint16(0x0A, SCE_HEADER_TYPE_SELF, true);
  view.setUint32(0x0C, metadataOffset, true);
  view.setBigUint64(0x10, BigInt(headerLen), true);
  view.setBigUint64(0x18, BigInt(input.byteLength), true);
  view.setBigUint64(0x20, BigInt(selfFilesize), true);
  view.setBigUint64(0x28, 0n, true); // unknown
  view.setBigUint64(0x30, 4n, true); // self_offset
  view.setBigUint64(0x38, BigInt(appinfoOffset), true);
  view.setBigUint64(0x40, BigInt(elfOffset), true);
  view.setBigUint64(0x48, BigInt(phdrOffset), true);
  view.setBigUint64(0x50, 0n, true); // shdr_offset
  view.setBigUint64(0x58, BigInt(sectionInfoOffset), true);
  view.setBigUint64(0x60, BigInt(sceversionOffset), true);
  view.setBigUint64(0x68, BigInt(controlinfoOffset), true);
  view.setBigUint64(0x70, BigInt(controlinfoSize), true);
  view.setBigUint64(0x78, 0n, true); // padding

  // 2. SCE_appinfo (0x80..0x9F)
  view.setBigUint64(appinfoOffset + 0x00, authid, true);
  view.setUint32(appinfoOffset + 0x08, 0, true); // vendor_id
  view.setUint32(appinfoOffset + 0x0C, selfType, true);
  view.setBigUint64(appinfoOffset + 0x10, 0x0001000000000000n, true); // version
  view.setBigUint64(appinfoOffset + 0x18, 0n, true); // padding

  // 3. Embedded Elf32_Ehdr (0xA0..0xD3)
  out[elfOffset + 0] = 0x7F;
  out[elfOffset + 1] = 0x45; // 'E'
  out[elfOffset + 2] = 0x4C; // 'L'
  out[elfOffset + 3] = 0x46; // 'F'
  out[elfOffset + 4] = 1;
  out[elfOffset + 5] = 1;
  out[elfOffset + 6] = 1;
  out[elfOffset + 7] = 0;
  view.setUint16(elfOffset + 0x10, eType, true);
  view.setUint16(elfOffset + 0x12, isSecurity ? 0xF00D : 0x28, true);
  view.setUint32(elfOffset + 0x14, 1, true);
  view.setUint32(elfOffset + 0x18, eEntry, true);
  view.setUint32(elfOffset + 0x1C, ELF32_EHDR_SIZE, true);
  view.setUint32(elfOffset + 0x20, 0, true);
  view.setUint32(elfOffset + 0x24, isSecurity ? 0x08060000 : (noAslr ? 0x05001000 : 0x05000000), true);
  view.setUint16(elfOffset + 0x28, ELF32_EHDR_SIZE, true);
  view.setUint16(elfOffset + 0x2A, ELF32_PHDR_SIZE, true);
  view.setUint16(elfOffset + 0x2C, ePhnum, true);
  if (isSecurity) {
    view.setUint16(elfOffset + 0x2E, 0x28, true);
    view.setUint16(elfOffset + 0x30, 8, true);
    view.setUint16(elfOffset + 0x32, 7, true);
  }

  // 4. Program headers (with vita-make-fself p_align <= 0x1000 clamp)
  for (let i = 0; i < ePhnum; i++) {
    const ph = phdrs[i];
    const base = phdrOffset + i * ELF32_PHDR_SIZE;
    view.setUint32(base + 0, ph.p_type, true);
    view.setUint32(base + 4, ph.p_offset, true);
    view.setUint32(base + 8, ph.p_vaddr, true);
    view.setUint32(base + 12, ph.p_paddr, true);
    view.setUint32(base + 16, ph.p_filesz, true);
    view.setUint32(base + 20, ph.p_memsz, true);
    view.setUint32(base + 24, ph.p_flags, true);
    view.setUint32(base + 28, ph.p_align > 0x1000 ? 0x1000 : ph.p_align, true);
  }

  // 5. segment_info table
  for (let i = 0; i < ePhnum; i++) {
    const si = segInfos[i];
    const base = sectionInfoOffset + i * SEGMENT_INFO_SIZE;
    view.setBigUint64(base + 0x00, BigInt(si.offset), true);
    view.setBigUint64(base + 0x08, BigInt(si.length), true);
    view.setBigUint64(base + 0x10, BigInt(si.compression), true);
    view.setBigUint64(base + 0x18, BigInt(si.encryption), true);
  }

  // 6. SCE_version
  view.setUint32(sceversionOffset + 0x00, 1, true);
  view.setUint32(sceversionOffset + 0x04, 0, true);
  view.setUint32(sceversionOffset + 0x08, 16, true);
  view.setUint32(sceversionOffset + 0x0C, 0, true);

  // 7. SCE_controlinfo blocks (4, [5], 6, 7)
  let cOff = controlinfoOffset;
  // Control info 4: ELF SHA-256 digest
  view.setUint32(cOff + 0x00, 4, true);
  view.setUint32(cOff + 0x04, CONTROLINFO_4_SIZE, true);
  view.setUint32(cOff + 0x08, 1, true);
  view.setUint32(cOff + 0x0C, 0, true);
  out.set(DIGEST_CONSTANT, cOff + 0x10);
  out.set(elfDigest, cOff + 0x24);
  view.setUint32(cOff + 0x44, 0, true);
  view.setBigUint64(cOff + 0x48, 0n, true); // min_required_fw
  cOff += CONTROLINFO_4_SIZE;

  // Control info 5: NPDRM info (omitted for security modules)
  if (!isSecurity) {
    view.setUint32(cOff + 0x00, 5, true);
    view.setUint32(cOff + 0x04, CONTROLINFO_5_SIZE, true);
    view.setUint32(cOff + 0x08, 1, true);
    view.setUint32(cOff + 0x0C, 0, true);
    cOff += CONTROLINFO_5_SIZE;
  }

  // Control info 6: memory budget & attributes
  view.setUint32(cOff + 0x00, 6, true);
  view.setUint32(cOff + 0x04, CONTROLINFO_6_SIZE, true);
  view.setUint32(cOff + 0x08, 1, true);
  view.setUint32(cOff + 0x0C, 0, true);
  view.setUint32(cOff + 0x10, 1, true); // is_used
  if (memBudget) {
    view.setUint32(cOff + 0x14, attributeCinfo, true);
    view.setUint32(cOff + 0x18, phycontMemBudget, true);
    view.setUint32(cOff + 0x1C, memBudget, true);
  }
  cOff += CONTROLINFO_6_SIZE;

  // Control info 7: shared secret
  view.setUint32(cOff + 0x00, 7, true);
  view.setUint32(cOff + 0x04, CONTROLINFO_7_SIZE, true);
  view.setUint32(cOff + 0x08, 0, true);
  view.setUint32(cOff + 0x0C, 0, true);

  // 8. Segment payloads (zero padding already initialized by new Uint8Array)
  for (let i = 0; i < ePhnum; i++) {
    out.set(segPayloads[i], segInfos[i].offset);
  }

  return {
    bytes: out,
    stats: {
      elfFilesize: input.byteLength,
      selfFilesize,
      segmentCount: ePhnum,
      compressed,
      authid,
      moduleNid: modNid,
      elfDigestHex: [...elfDigest].map((b) => b.toString(16).padStart(2, '0')).join(''),
      totalRawBytes,
      totalStoredBytes,
    },
  };
}

/**
 * Parses an FSELF binary into structured header, metadata, and segment entries.
 * If `options.decompress` is true, inflates compressed segments into `segments[i].data`.
 */
export async function parseFself(selfBytes, options = {}) {
  const bytes = toUint8Array(selfBytes);
  if (bytes.byteLength < SCE_HEADER_SIZE) {
    throw new FselfError('FSELF is smaller than SCE_header');
  }
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const magic = view.getUint32(0x00, true);
  if (magic !== SCE_MAGIC) {
    throw new FselfError(`invalid SCE magic: 0x${magic.toString(16)}`);
  }

  const header = {
    magic,
    version: view.getUint32(0x04, true),
    sdk_type: view.getUint16(0x08, true),
    header_type: view.getUint16(0x0A, true),
    metadata_offset: view.getUint32(0x0C, true),
    header_len: bigToSafeNumber(view.getBigUint64(0x10, true), 'header_len'),
    elf_filesize: bigToSafeNumber(view.getBigUint64(0x18, true), 'elf_filesize'),
    self_filesize: bigToSafeNumber(view.getBigUint64(0x20, true), 'self_filesize'),
    unknown: bigToSafeNumber(view.getBigUint64(0x28, true), 'unknown'),
    self_offset: bigToSafeNumber(view.getBigUint64(0x30, true), 'self_offset'),
    appinfo_offset: bigToSafeNumber(view.getBigUint64(0x38, true), 'appinfo_offset'),
    elf_offset: bigToSafeNumber(view.getBigUint64(0x40, true), 'elf_offset'),
    phdr_offset: bigToSafeNumber(view.getBigUint64(0x48, true), 'phdr_offset'),
    shdr_offset: bigToSafeNumber(view.getBigUint64(0x50, true), 'shdr_offset'),
    section_info_offset: bigToSafeNumber(view.getBigUint64(0x58, true), 'section_info_offset'),
    sceversion_offset: bigToSafeNumber(view.getBigUint64(0x60, true), 'sceversion_offset'),
    controlinfo_offset: bigToSafeNumber(view.getBigUint64(0x68, true), 'controlinfo_offset'),
    controlinfo_size: bigToSafeNumber(view.getBigUint64(0x70, true), 'controlinfo_size'),
  };

  if (header.self_filesize < SCE_HEADER_SIZE || header.self_filesize > bytes.byteLength) {
    throw new FselfError(
      `FSELF self_filesize invalid or truncated: header says ${header.self_filesize}, got ${bytes.byteLength}`
    );
  }
  const limit = header.self_filesize;
  if (header.header_len < SCE_HEADER_SIZE || header.header_len > limit) {
    throw new FselfError(`FSELF header_len 0x${header.header_len.toString(16)} is out of bounds`);
  }
  const headerLimit = header.header_len;
  if (header.metadata_offset < SCE_HEADER_SIZE || header.metadata_offset > headerLimit) {
    throw new FselfError(
      `FSELF metadata_offset 0x${header.metadata_offset.toString(16)} is out of bounds ` +
      `(expected [0x${SCE_HEADER_SIZE.toString(16)}..0x${headerLimit.toString(16)}])`
    );
  }
  if (header.shdr_offset !== 0 && header.shdr_offset > limit) {
    throw new FselfError(`FSELF shdr_offset 0x${header.shdr_offset.toString(16)} is out of bounds`);
  }

  checkFselfRange(header.appinfo_offset, SCE_APPINFO_SIZE, headerLimit, 'SCE_appinfo', SCE_HEADER_SIZE);
  const ai = header.appinfo_offset;
  const appinfo = {
    authid: view.getBigUint64(ai + 0x00, true),
    vendor_id: view.getUint32(ai + 0x08, true),
    self_type: view.getUint32(ai + 0x0C, true),
    version: view.getBigUint64(ai + 0x10, true),
    padding: view.getBigUint64(ai + 0x18, true),
  };

  checkFselfRange(header.elf_offset, ELF32_EHDR_SIZE, headerLimit, 'embedded Elf32_Ehdr', SCE_HEADER_SIZE);
  const eo = header.elf_offset;
  if (
    bytes[eo + 0] !== 0x7F || bytes[eo + 1] !== 0x45 ||
    bytes[eo + 2] !== 0x4C || bytes[eo + 3] !== 0x46 ||
    bytes[eo + 4] !== 1 || bytes[eo + 5] !== 1
  ) {
    throw new FselfError('embedded ELF header is not a little-endian ELF32');
  }
  const elfHeader = {
    e_type: view.getUint16(eo + 0x10, true),
    e_machine: view.getUint16(eo + 0x12, true),
    e_version: view.getUint32(eo + 0x14, true),
    e_entry: view.getUint32(eo + 0x18, true),
    e_phoff: view.getUint32(eo + 0x1C, true),
    e_shoff: view.getUint32(eo + 0x20, true),
    e_flags: view.getUint32(eo + 0x24, true),
    e_ehsize: view.getUint16(eo + 0x28, true),
    e_phentsize: view.getUint16(eo + 0x2A, true),
    e_phnum: view.getUint16(eo + 0x2C, true),
  };
  if (elfHeader.e_phentsize !== ELF32_PHDR_SIZE) {
    throw new FselfError(
      `invalid embedded e_phentsize: ${elfHeader.e_phentsize} (expected ${ELF32_PHDR_SIZE})`
    );
  }

  checkFselfRange(
    header.phdr_offset,
    elfHeader.e_phnum * elfHeader.e_phentsize,
    headerLimit,
    'program headers',
    SCE_HEADER_SIZE,
  );
  const phdrs = [];
  for (let i = 0; i < elfHeader.e_phnum; i++) {
    const base = header.phdr_offset + i * elfHeader.e_phentsize;
    phdrs.push({
      p_type: view.getUint32(base + 0, true),
      p_offset: view.getUint32(base + 4, true),
      p_vaddr: view.getUint32(base + 8, true),
      p_paddr: view.getUint32(base + 12, true),
      p_filesz: view.getUint32(base + 16, true),
      p_memsz: view.getUint32(base + 20, true),
      p_flags: view.getUint32(base + 24, true),
      p_align: view.getUint32(base + 28, true),
    });
  }

  checkFselfRange(
    header.section_info_offset,
    elfHeader.e_phnum * SEGMENT_INFO_SIZE,
    headerLimit,
    'segment_info table',
    SCE_HEADER_SIZE,
  );
  const decompressFn = options.decompressFn || defaultZlibInflate;
  const segmentInfos = [];
  const segments = [];
  for (let i = 0; i < elfHeader.e_phnum; i++) {
    const base = header.section_info_offset + i * SEGMENT_INFO_SIZE;
    const si = {
      offset: bigToSafeNumber(view.getBigUint64(base + 0x00, true), `segment ${i} offset`),
      length: bigToSafeNumber(view.getBigUint64(base + 0x08, true), `segment ${i} length`),
      compression: bigToSafeNumber(view.getBigUint64(base + 0x10, true), `segment ${i} compression`),
      encryption: bigToSafeNumber(view.getBigUint64(base + 0x18, true), `segment ${i} encryption`),
    };
    checkFselfRange(si.offset, si.length, limit, `segment ${i} payload`);
    segmentInfos.push(si);
    const rawSlice = bytes.subarray(si.offset, si.offset + si.length);
    let data = null;
    if (options.decompress) {
      if (si.compression === COMPRESSION_DEFLATE) {
        data = toUint8Array(await decompressFn(rawSlice));
        if (data.byteLength !== phdrs[i].p_filesz) {
          throw new FselfError(
            `segment ${i} decompressed length (${data.byteLength}) does not match p_filesz (${phdrs[i].p_filesz})`
          );
        }
      } else if (si.compression === COMPRESSION_NONE) {
        if (si.length < phdrs[i].p_filesz) {
          throw new FselfError(
            `segment ${i} uncompressed length (${si.length}) is smaller than p_filesz (${phdrs[i].p_filesz})`
          );
        }
        data = rawSlice.subarray(0, phdrs[i].p_filesz);
      } else {
        throw new FselfError(`unknown segment compression ${si.compression}`);
      }
    }
    segments.push({ info: si, raw: rawSlice, data });
  }

  checkFselfRange(header.sceversion_offset, SCE_VERSION_SIZE, headerLimit, 'SCE_version', SCE_HEADER_SIZE);
  const sv = header.sceversion_offset;
  const sceVersion = {
    unk1: view.getUint32(sv + 0x00, true),
    unk2: view.getUint32(sv + 0x04, true),
    unk3: view.getUint32(sv + 0x08, true),
    unk4: view.getUint32(sv + 0x0C, true),
  };

  checkFselfRange(
    header.controlinfo_offset,
    header.controlinfo_size,
    headerLimit,
    'SCE_controlinfo',
    SCE_HEADER_SIZE,
  );
  const controlInfos = [];
  let pos = header.controlinfo_offset;
  const end = pos + header.controlinfo_size;
  while (pos < end) {
    if (pos + 16 > end) {
      throw new FselfError(`truncated controlinfo header at 0x${pos.toString(16)}`);
    }
    const type = view.getUint32(pos + 0x00, true);
    const size = view.getUint32(pos + 0x04, true);
    const unk = view.getUint32(pos + 0x08, true);
    if (size < 16 || pos + size > end) {
      throw new FselfError(`invalid controlinfo size ${size} at 0x${pos.toString(16)}`);
    }
    const ci = { type, size, unk };
    if (type === 4) {
      if (size < CONTROLINFO_4_SIZE) {
        throw new FselfError(`controlinfo type 4 too small (${size}) at 0x${pos.toString(16)}`);
      }
      ci.constant = bytes.slice(pos + 0x10, pos + 0x24);
      ci.elf_digest = bytes.slice(pos + 0x24, pos + 0x44);
      ci.min_required_fw = view.getBigUint64(pos + 0x48, true);
    } else if (type === 6) {
      if (size < 0x20) {
        throw new FselfError(`controlinfo type 6 too small (${size}) at 0x${pos.toString(16)}`);
      }
      ci.is_used = view.getUint32(pos + 0x10, true);
      ci.attr = view.getUint32(pos + 0x14, true);
      ci.phycont_memsize = view.getUint32(pos + 0x18, true);
      ci.total_memsize = view.getUint32(pos + 0x1C, true);
    }
    controlInfos.push(ci);
    pos += size;
  }

  return { header, appinfo, elfHeader, phdrs, segmentInfos, sceVersion, controlInfos, segments };
}
