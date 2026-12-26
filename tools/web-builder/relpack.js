// Clean-room MIT JavaScript ES module for packing PS Vita SCE relocation tables (.velf).
// Implements the exact dual-model (kernel + Vita3K) safety rules and packed SCE relocation formats
// (0, 1, 2, 3, 6, 7, 8, 9) matching tools/vita/relpack/relpack.py bit-for-bit.
// Works in Browser, Web Worker, and Node.js with zero dependencies.
'use strict';

export const PT_LOAD = 1;
export const PT_SCE_RELA = 0x60000000;
export const SHT_SCE_RELA = 0x60000000;

export const R_ARM_NONE = 0;
export const R_ARM_ABS32 = 2;
export const R_ARM_REL32 = 3;
export const R_ARM_THM_CALL = 10;
export const R_ARM_CALL = 28;
export const R_ARM_JUMP24 = 29;
export const R_ARM_THM_JUMP24 = 30;
export const R_ARM_TARGET1 = 38;
export const R_ARM_V4BX = 40;
export const R_ARM_TARGET2 = 41;
export const R_ARM_PREL31 = 42;
export const R_ARM_MOVW_ABS_NC = 43;
export const R_ARM_MOVT_ABS = 44;
export const R_ARM_THM_MOVW_ABS_NC = 47;
export const R_ARM_THM_MOVT_ABS = 48;

export const CODE_NAMES = Object.freeze({
  0: 'NONE',
  2: 'ABS32',
  3: 'REL32',
  10: 'THM_CALL',
  28: 'CALL',
  29: 'JUMP24',
  30: 'THM_JUMP24',
  38: 'TARGET1',
  40: 'V4BX',
  41: 'TARGET2',
  42: 'PREL31',
  43: 'MOVW_ABS_NC',
  44: 'MOVT_ABS',
  47: 'THM_MOVW_ABS_NC',
  48: 'THM_MOVT_ABS',
});

export const PCREL_CODES = new Set([
  R_ARM_REL32,
  R_ARM_THM_CALL,
  R_ARM_CALL,
  R_ARM_JUMP24,
  R_ARM_THM_JUMP24,
  R_ARM_TARGET2,
  R_ARM_PREL31,
]);

export const ABS_CODES = new Set([R_ARM_ABS32, R_ARM_TARGET1]);

const MOV_PAIRS = new Map([
  [R_ARM_THM_MOVW_ABS_NC, [R_ARM_THM_MOVT_ABS, 1]],
  [R_ARM_MOVW_ABS_NC, [R_ARM_MOVT_ABS, 0]],
]);

export const MODELS = Object.freeze(['kernel', 'vita3k']);

// Formats 7, 8, 9: [format, max word deltas per entry, bits per delta].
const PACKED_WORDS = [
  [9, 14, 2],
  [8, 7, 4],
  [7, 4, 7],
];

const BITS_OF = { 7: 7, 8: 4, 9: 2 };
const ENTRY_SIZE = { 0: 12, 1: 8, 2: 8, 3: 8, 4: 4, 5: 4, 6: 4, 7: 4, 8: 4, 9: 4 };
const POW32 = 4294967296; // 2^32, exact in IEEE-754 double; seg * POW32 + off fits in 36 bits < 53 bits

export class RelpackError extends Error {
  constructor(message) {
    super(message);
    this.name = 'RelpackError';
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
  throw new RelpackError('expected Uint8Array or ArrayBuffer');
}

function siteKey(seg, off) {
  return seg * POW32 + (off >>> 0);
}

function readU32(bytes, off) {
  return (
    bytes[off] |
    (bytes[off + 1] << 8) |
    (bytes[off + 2] << 16) |
    (bytes[off + 3] << 24)
  ) >>> 0;
}

function writeU32(bytes, off, v) {
  bytes[off] = v & 0xFF;
  bytes[off + 1] = (v >>> 8) & 0xFF;
  bytes[off + 2] = (v >>> 16) & 0xFF;
  bytes[off + 3] = (v >>> 24) & 0xFF;
}

class U32Builder {
  constructor(initialWords = 1024) {
    this.buf = new Uint32Array(initialWords);
    this.len = 0;
  }

  _ensure(extra) {
    const need = this.len + extra;
    if (need <= this.buf.length) return;
    let cap = this.buf.length;
    while (cap < need) cap *= 2;
    const next = new Uint32Array(cap);
    next.set(this.buf.subarray(0, this.len));
    this.buf = next;
  }

  push1(w0) {
    this._ensure(1);
    this.buf[this.len++] = w0 >>> 0;
  }

  push2(w0, w1) {
    this._ensure(2);
    this.buf[this.len++] = w0 >>> 0;
    this.buf[this.len++] = w1 >>> 0;
  }

  push3(w0, w1, w2) {
    this._ensure(3);
    this.buf[this.len++] = w0 >>> 0;
    this.buf[this.len++] = w1 >>> 0;
    this.buf[this.len++] = w2 >>> 0;
  }

  toUint8Array() {
    const byteLen = this.len * 4;
    const out = new Uint8Array(byteLen);
    const dv = new DataView(out.buffer);
    for (let i = 0; i < this.len; i++) {
      dv.setUint32(i * 4, this.buf[i], true);
    }
    return out;
  }
}

// ---------------------------------------------------------------------------------------------------------------
// The .velf container (little-endian ELF32)

export class Velf {
  constructor(data) {
    const d = toUint8Array(data);
    // Keep an isolated view; callers may pass a slice or SharedArrayBuffer view.
    this.data = d;
    if (d.byteLength < 0x34 || d[0] !== 0x7F || d[1] !== 0x45 || d[2] !== 0x4C || d[3] !== 0x46 || d[4] !== 1 || d[5] !== 1) {
      throw new RelpackError('not a little-endian ELF32');
    }
    const dv = new DataView(d.buffer, d.byteOffset, d.byteLength);
    this.e_phoff = dv.getUint32(0x1C, true);
    this.e_shoff = dv.getUint32(0x20, true);
    this.e_phentsize = dv.getUint16(0x2A, true);
    this.e_phnum = dv.getUint16(0x2C, true);
    this.e_shentsize = dv.getUint16(0x2E, true);
    this.e_shnum = dv.getUint16(0x30, true);
    this.e_shstrndx = dv.getUint16(0x32, true);

    if (this.e_phentsize < 32) {
      throw new RelpackError(`invalid e_phentsize: ${this.e_phentsize}`);
    }
    if (this.e_phoff + this.e_phnum * this.e_phentsize > d.byteLength) {
      throw new RelpackError('program header table runs past end of file');
    }
    if (this.e_shnum > 0 && this.e_shentsize < 40) {
      throw new RelpackError(`invalid e_shentsize: ${this.e_shentsize}`);
    }
    this.phdrs = [];
    for (let i = 0; i < this.e_phnum; i++) {
      const base = this.e_phoff + i * this.e_phentsize;
      const ph = new Array(8);
      for (let k = 0; k < 8; k++) ph[k] = dv.getUint32(base + k * 4, true);
      const pType = ph[0];
      const pOffset = ph[1];
      const pFilesz = ph[4];
      const pMemsz = ph[5];
      if (pOffset + pFilesz > d.byteLength) {
        throw new RelpackError(`program header ${i} extends past end of file`);
      }
      if (pType === PT_LOAD && pMemsz < pFilesz) {
        throw new RelpackError(`PT_LOAD segment ${i} has p_memsz (${pMemsz}) < p_filesz (${pFilesz})`);
      }
      this.phdrs.push(ph);
    }

    const hasSh = this.e_shoff !== 0 && (this.e_shoff + this.e_shnum * this.e_shentsize <= d.byteLength);
    this.shdrs = [];
    if (hasSh) {
      for (let i = 0; i < this.e_shnum; i++) {
        const base = this.e_shoff + i * this.e_shentsize;
        const sh = new Array(10);
        for (let k = 0; k < 10; k++) sh[k] = dv.getUint32(base + k * 4, true);
        this.shdrs.push(sh);
      }
    }
  }

  loads() {
    // Map<phdrIndex, { vaddr, filesz, memsz, offset }>
    const out = new Map();
    for (let i = 0; i < this.phdrs.length; i++) {
      const p = this.phdrs[i];
      if (p[0] === PT_LOAD) {
        out.set(i, { vaddr: p[2], filesz: p[4], memsz: p[5], offset: p[1] });
      }
    }
    return out;
  }

  relPhdrs() {
    const out = [];
    for (let i = 0; i < this.phdrs.length; i++) {
      if (this.phdrs[i][0] === PT_SCE_RELA) out.push(i);
    }
    return out;
  }

  relTable(i) {
    const p = this.phdrs[i];
    return this.data.subarray(p[1], p[1] + p[4]);
  }

  image(seg) {
    const info = this.loads().get(seg);
    if (!info) throw new RelpackError(`segment ${seg} is not a PT_LOAD segment`);
    const img = new Uint8Array(info.memsz);
    img.set(this.data.subarray(info.offset, info.offset + info.filesz), 0);
    return img;
  }
}

export function replaceRelTable(velf, tableBytes) {
  const table = toUint8Array(tableBytes);
  const rels = velf.relPhdrs();
  if (rels.length !== 1) {
    throw new RelpackError(`expected one SCE relocation segment, found ${rels.length}`);
  }
  const ri = rels[0];
  const p = velf.phdrs[ri];
  const off = p[1];
  const old = p[4];
  const end = off + old;
  if (off < 0x34) {
    throw new RelpackError('relocation table overlaps the ELF header');
  }
  const phSize = velf.e_phnum * velf.e_phentsize;
  if (
    (phSize > 0 && velf.e_phoff < end && velf.e_phoff + phSize > off) ||
    (phSize === 0 && off <= velf.e_phoff && velf.e_phoff < end)
  ) {
    throw new RelpackError('program header table overlaps the relocation table');
  }
  const shSize = velf.shdrs.length * velf.e_shentsize;
  if (
    velf.e_shoff &&
    ((shSize > 0 && velf.e_shoff < end && velf.e_shoff + shSize > off) ||
      (shSize === 0 && off <= velf.e_shoff && velf.e_shoff < end))
  ) {
    throw new RelpackError('section header table overlaps the relocation table');
  }

  const delta = table.byteLength - old;
  // Round delta up toward +infinity to a multiple of 16 so later offsets keep their 16-byte alignment.
  const shift = (Math.ceil(delta / 16) * 16) || 0;
  const d = velf.data;
  const out = new Uint8Array(d.byteLength + shift);
  out.set(d.subarray(0, off), 0);
  out.set(table, off);
  // Zero padding between off + table.byteLength and end + shift is already 0 in new Uint8Array.
  out.set(d.subarray(end), end + shift);

  const dv = new DataView(out.buffer, out.byteOffset, out.byteLength);
  const moved = (o) => (o >= end ? o + shift : o);

  // Program headers
  const phoff = moved(velf.e_phoff);
  dv.setUint32(0x1C, phoff >>> 0, true);
  for (let i = 0; i < velf.phdrs.length; i++) {
    const ph = velf.phdrs[i].slice();
    if (i === ri) {
      ph[4] = table.byteLength;
    } else if (ph[4] && ph[1] < end && ph[1] + ph[4] > off) {
      throw new RelpackError(`program header ${i} overlaps the relocation table`);
    } else if (ph[1] >= end) {
      ph[1] += shift;
    } else if (ph[1] > off && ph[1] < end) {
      throw new RelpackError(`program header ${i} offset falls inside the relocation table`);
    }
    const base = phoff + i * velf.e_phentsize;
    for (let k = 0; k < 8; k++) dv.setUint32(base + k * 4, ph[k] >>> 0, true);
  }

  // Section headers
  const shoff = velf.e_shoff ? moved(velf.e_shoff) : 0;
  dv.setUint32(0x20, shoff >>> 0, true);
  let found = false;
  for (let i = 0; i < velf.shdrs.length; i++) {
    const sh = velf.shdrs[i].slice();
    const nobits = sh[1] === 8;
    if (sh[1] === SHT_SCE_RELA && sh[4] === off) {
      sh[5] = table.byteLength;
      found = true;
    } else if (!nobits && sh[5] && sh[4] >= end) {
      sh[4] += shift;
    } else if (!nobits && sh[5] && sh[4] < end && sh[4] + sh[5] > off) {
      throw new RelpackError(`section ${i} overlaps the relocation table`);
    } else if (sh[4] >= end) {
      sh[4] += shift;
    }
    const base = shoff + i * velf.e_shentsize;
    for (let k = 0; k < 10; k++) dv.setUint32(base + k * 4, sh[k] >>> 0, true);
  }
  if (velf.shdrs.length > 0 && !found) {
    throw new RelpackError('no .sce.rel section at the relocation segment\'s offset');
  }
  return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Decoding

export function decodeType0(tableBytes) {
  const table = toUint8Array(tableBytes);
  if (table.byteLength % 12 !== 0) {
    throw new RelpackError('table size is not a multiple of 12: not all format 0');
  }
  const n = table.byteLength / 12;
  const out = new Array(n);
  const dv = new DataView(table.buffer, table.byteOffset, table.byteLength);
  for (let i = 0; i < n; i++) {
    const pos = i * 12;
    const w0 = dv.getUint32(pos, true);
    const addend = dv.getUint32(pos + 4, true);
    const offset = dv.getUint32(pos + 8, true);
    if ((w0 & 0xF) !== 0) {
      throw new RelpackError(`format ${w0 & 0xF} entry in a table expected to be all format 0`);
    }
    if (((w0 >>> 20) & 0x7F) !== 0) {
      throw new RelpackError('format 0 entry with a second relocation code');
    }
    out[i] = [(w0 >>> 16) & 0xF, offset, (w0 >>> 8) & 0xFF, (w0 >>> 4) & 0xF, addend];
  }
  return out;
}

export function* walk(tableBytes, model) {
  const table = toUint8Array(tableBytes);
  const dv = new DataView(table.buffer, table.byteOffset, table.byteLength);
  let pos = 0;
  const n = table.byteLength;
  while (pos < n) {
    if (pos + 4 > n) {
      throw new RelpackError(`truncated entry at ${pos}`);
    }
    const w0 = dv.getUint32(pos, true);
    const f = w0 & 0xF;
    const size = ENTRY_SIZE[f];
    if (size === undefined) {
      throw new RelpackError(`unknown relocation format ${f} at ${pos}`);
    }
    if (pos + size > n) {
      throw new RelpackError(`format ${f} entry at ${pos} runs past the table's end`);
    }
    let e;
    if (f === 0) {
      const w1 = dv.getUint32(pos + 4, true);
      const w2 = dv.getUint32(pos + 8, true);
      const code2 = model === 'kernel' ? ((w0 >>> 20) & 0x7F) : ((w0 >>> 20) & 0xFF);
      const append = model === 'kernel' ? ((w0 >>> 27) & 0x1F) : (((w0 >>> 28) & 0xF) * 2);
      e = {
        symseg: (w0 >>> 4) & 0xF,
        code: (w0 >>> 8) & 0xFF,
        seg: (w0 >>> 16) & 0xF,
        code2,
        append,
        addend: w1,
        offset: w2,
      };
    } else if (f === 1) {
      const w1 = dv.getUint32(pos + 4, true);
      e = {
        symseg: (w0 >>> 4) & 0xF,
        code: (w0 >>> 8) & 0xFF,
        seg: (w0 >>> 16) & 0xF,
        offset: (((w0 >>> 20) & 0xFFF) | ((w1 & 0x3FF) << 12)) >>> 0,
        addend: w1 >>> 10,
      };
    } else if (f === 2) {
      const w1 = dv.getUint32(pos + 4, true);
      e = {
        symseg: (w0 >>> 4) & 0xF,
        code: (w0 >>> 8) & 0xFF,
        delta: w0 >>> 16,
        addend: w1,
      };
    } else if (f === 3) {
      const w1 = dv.getUint32(pos + 4, true);
      e = {
        symseg: (w0 >>> 4) & 0xF,
        thumb: (w0 >>> 8) & 1,
        delta: (w0 >>> 9) & 0x3FFFF,
        append: w0 >>> 27,
        addend: model === 'kernel' ? w1 : (w1 & 0x3FFFFF) >>> 0,
      };
    } else if (f === 4) {
      e = { delta: (w0 >>> 4) & 0x7FFFFF, append: w0 >>> 27 };
    } else if (f === 5) {
      e = {
        delta1: (w0 >>> 4) & 0x1FF,
        append1: (w0 >>> 13) & 0x1F,
        delta2: (w0 >>> 18) & 0x1FF,
        append2: w0 >>> 27,
      };
    } else if (f === 6) {
      e = { delta: w0 >>> 4 };
    } else {
      e = { words: w0 >>> 4 };
    }
    yield [f, e, pos];
    pos += size;
  }
}

export function formatCounts(tableBytes) {
  const counts = {};
  for (const [f] of walk(tableBytes, 'kernel')) {
    counts[f] = (counts[f] || 0) + 1;
  }
  const sorted = {};
  for (const k of Object.keys(counts).map(Number).sort((a, b) => a - b)) {
    sorted[k] = counts[k];
  }
  return sorted;
}

// ---------------------------------------------------------------------------------------------------------------
// Applying relocations (both loader models)

export function writeKernel(img, off, code, s, a, p) {
  const dst = readU32(img, off);
  if (code === R_ARM_NONE || code === R_ARM_V4BX) return;
  if (code === R_ARM_ABS32 || code === R_ARM_TARGET1) {
    writeU32(img, off, (s + a) >>> 0);
  } else if (code === R_ARM_REL32 || code === R_ARM_TARGET2) {
    writeU32(img, off, (s - p + a) >>> 0);
  } else if (code === R_ARM_THM_CALL) {
    const x = (s - p + a) >>> 0;
    const val = x >>> 24;
    let tmp = (x >>> 1) & 0x7FF;
    if ((dst & 0x10000000) === 0) tmp &= ~1;
    const out = (
      (dst & 0xD000F800) |
      (((val ^ ~(x >>> 23)) & 1) << 29) |
      (((val ^ ~(x >>> 22)) & 1) << 27) |
      (tmp << 16) |
      ((val & 1) << 10) |
      ((x >>> 12) & 0x3FF)
    ) >>> 0;
    writeU32(img, off, out);
  } else if (code === R_ARM_CALL || code === R_ARM_JUMP24) {
    const x = (s - p + a) >>> 0;
    let val = dst;
    if ((val & 0xF0000000) === 0) {
      val = ((val & 0xFE7FFFFF) | ((x & 3) << 23)) >>> 0;
    }
    writeU32(img, off, ((val & 0xFF000000) | ((x >>> 2) & 0xFFFFFF)) >>> 0);
  } else if (code === R_ARM_PREL31) {
    writeU32(img, off, ((((s - p + a) >>> 0) & 0x7FFFFFFF) | (dst & 0x80000000)) >>> 0);
  } else if (code === R_ARM_MOVW_ABS_NC) {
    const x = (s + a) >>> 0;
    writeU32(img, off, ((dst & 0xFFF0F000) | (x & 0xFFF) | ((x << 4) & 0xF0000)) >>> 0);
  } else if (code === R_ARM_MOVT_ABS) {
    const x = (s + a) >>> 0;
    writeU32(img, off, ((dst & 0xFFF0F000) | ((x >>> 16) & 0xFFF) | ((x >>> 28) << 16)) >>> 0);
  } else if (code === R_ARM_THM_MOVW_ABS_NC) {
    if (((dst & 0x8000FBF0) >>> 0) !== 0x0000F240) {
      throw new RelpackError(`THM_MOVW_ABS_NC site at 0x${off.toString(16)} is not a movw`);
    }
    const x = (s + a) >>> 0;
    const out = (
      (dst & 0x8F00FBF0) |
      ((x & 0xFF) << 16) |
      ((x & 0x700) << 20) |
      (((x >>> 11) & 1) << 10) |
      ((x >>> 12) & 0xF)
    ) >>> 0;
    writeU32(img, off, out);
  } else if (code === R_ARM_THM_MOVT_ABS) {
    if (((dst & 0x8000FBF0) >>> 0) !== 0x0000F2C0) {
      throw new RelpackError(`THM_MOVT_ABS site at 0x${off.toString(16)} is not a movt`);
    }
    const x = (s + a) >>> 0;
    const out = (
      (dst & 0x8F00FBF0) |
      (x & 0xFF0000) |
      (((x >>> 24) & 7) << 28) |
      ((x >>> 17) & 0x400) |
      (x >>> 28)
    ) >>> 0;
    writeU32(img, off, out);
  } else {
    throw new RelpackError(`relocation code ${code} not handled by the kernel's loader`);
  }
}

export function writeVita3k(img, off, code, s, a, p) {
  if (code === R_ARM_NONE || code === R_ARM_V4BX || code === 255) return;
  if (code === R_ARM_ABS32 || code === R_ARM_TARGET1) {
    writeU32(img, off, (s + a) >>> 0);
  } else if (code === R_ARM_REL32 || code === R_ARM_TARGET2) {
    writeU32(img, off, (s + a - p) >>> 0);
  } else if (code === R_ARM_PREL31) {
    writeU32(img, off, (((s + a - p) >>> 0) & 0x7FFFFFFF) >>> 0);
  } else if (code === R_ARM_THM_CALL) {
    const x = (s + a - p) >>> 0;
    const w = readU32(img, off);
    let up = w & 0xFFFF;
    let lo = w >>> 16;
    lo = (lo & ~0x7FF) | ((x >>> 1) & 0x7FF);
    const sign = (x >>> 24) & 1;
    up = (up & ~0x7FF) | ((x >>> 12) & 0x3FF) | (sign << 10);
    const inv = (~x) >>> 0;
    const j2 = (sign ^ (inv >>> 22)) & 1;
    const j1 = (sign ^ (inv >>> 23)) & 1;
    lo = (lo & ~(1 << 11) & ~(1 << 13)) | (j2 << 11) | (j1 << 13);
    writeU32(img, off, (up | (lo << 16)) >>> 0);
  } else if (code === R_ARM_CALL || code === R_ARM_JUMP24) {
    const x = ((s + a - p) >>> 0) >>> 2;
    const w = readU32(img, off);
    writeU32(img, off, ((w & 0xFF000000) | (x & 0xFFFFFF)) >>> 0);
  } else if (code === R_ARM_MOVW_ABS_NC || code === R_ARM_MOVT_ABS) {
    let x = (s + a) >>> 0;
    if (code === R_ARM_MOVT_ABS) x >>>= 16;
    x &= 0xFFFF;
    const w = readU32(img, off);
    writeU32(img, off, ((w & ~0xF0FFF) | (x & 0xFFF) | (((x >>> 12) & 0xF) << 16)) >>> 0);
  } else if (code === R_ARM_THM_MOVW_ABS_NC || code === R_ARM_THM_MOVT_ABS) {
    let x = (s + a) >>> 0;
    if (code === R_ARM_THM_MOVT_ABS) x >>>= 16;
    x &= 0xFFFF;
    const w = readU32(img, off);
    let up = w & 0xFFFF;
    let lo = w >>> 16;
    lo = (lo & ~0x70FF) | (x & 0xFF) | (((x >>> 8) & 7) << 12);
    up = (up & ~0x40F) | (((x >>> 11) & 1) << 10) | ((x >>> 12) & 0xF);
    writeU32(img, off, (up | (lo << 16)) >>> 0);
  }
}

export const WRITERS = { kernel: writeKernel, vita3k: writeVita3k };

export class Layout {
  constructor(loads, bases) {
    this.segs = [...loads.keys()].sort((a, b) => a - b);
    this.vaddr = new Map();
    this.memsz = new Map();
    this.base = new Map();
    for (const s of this.segs) {
      const info = loads.get(s);
      this.vaddr.set(s, info.vaddr >>> 0);
      this.memsz.set(s, info.memsz >>> 0);
      this.base.set(s, (bases instanceof Map ? bases.get(s) : bases[s]) >>> 0);
    }
  }

  findKernel(value) {
    const v = value >>> 0;
    for (let i = 0; i < this.segs.length; i++) {
      const seg = this.segs[i];
      if (((v - this.vaddr.get(seg)) >>> 0) < this.memsz.get(seg)) {
        return seg;
      }
    }
    return null;
  }

  findVita3k(value) {
    const v = value >>> 0;
    let found = null;
    for (let i = 0; i < this.segs.length; i++) {
      const seg = this.segs[i];
      const va = this.vaddr.get(seg);
      if (v >= va && v < va + this.memsz.get(seg)) {
        found = seg;
      }
    }
    return found;
  }
}

export function applyTable(tableBytes, images, layout, model, resolved = null) {
  const write = WRITERS[model];
  if (!write) throw new RelpackError(`unknown loader model: ${model}`);
  const kernel = model === 'kernel';
  let seg = 0;
  let off = 0;
  let symseg = 0;
  let addend = 0;
  let code1 = 0;
  let code2 = 0;
  let first = true;

  for (const [f, e, pos] of walk(tableBytes, model)) {
    if (first && f >= 2) {
      throw new RelpackError(`table starts with format ${f}; the loader needs a format 0 or 1 first`);
    }
    first = false;
    let sites;
    if (f === 0 || f === 1) {
      seg = e.seg;
      off = e.offset;
      symseg = e.symseg;
      addend = e.addend;
      code1 = e.code;
      code2 = e.code2 || 0;
      sites = [[off, code1]];
      if (code2) sites.push([off + e.append, code2]);
    } else if (f === 2) {
      off += e.delta;
      symseg = e.symseg;
      addend = e.addend;
      code1 = e.code;
      code2 = 0;
      sites = [[off, code1]];
    } else if (f === 3) {
      off += e.delta;
      symseg = e.symseg;
      addend = e.addend;
      if (e.thumb) {
        code1 = R_ARM_THM_MOVW_ABS_NC;
        code2 = R_ARM_THM_MOVT_ABS;
      } else {
        code1 = R_ARM_MOVW_ABS_NC;
        code2 = R_ARM_MOVT_ABS;
      }
      sites = [[off, code1], [off + e.append, code2]];
    } else if (f === 4) {
      const ok =
        (code1 === R_ARM_MOVW_ABS_NC && code2 === R_ARM_MOVT_ABS) ||
        (code1 === R_ARM_THM_MOVW_ABS_NC && code2 === R_ARM_THM_MOVT_ABS);
      if (!ok) throw new RelpackError(`format 4 at ${pos} after a non-MOVW/MOVT entry`);
      off += e.delta;
      sites = [[off, code1], [off + e.append, code2]];
    } else if (f === 5) {
      const ok =
        (code1 === R_ARM_MOVW_ABS_NC && code2 === R_ARM_MOVT_ABS) ||
        (code1 === R_ARM_THM_MOVW_ABS_NC && code2 === R_ARM_THM_MOVT_ABS);
      if (!ok) throw new RelpackError(`format 5 at ${pos} after a non-MOVW/MOVT entry`);
      off += e.delta1;
      const o2 = off + e.delta2;
      sites = [[off, code1], [off + e.append1, code2], [o2, code1], [o2 + e.append2, code2]];
      off = o2;
    } else {
      let deltas;
      if (f === 6) {
        if (e.delta === 0) throw new RelpackError(`format 6 at ${pos} with offset 0`);
        deltas = [e.delta];
      } else {
        const bits = BITS_OF[f];
        const mask = (1 << bits) - 1;
        let w = e.words >>> 0;
        deltas = [];
        for (;;) {
          deltas.push((w & mask) * 4);
          w >>>= bits;
          if (w === 0) break;
        }
      }
      const img = images.get(seg);
      if (!img) {
        throw new RelpackError(`format ${f} at ${pos}: unknown segment ${seg}`);
      }
      let sseg = 0;
      let a = 0;
      for (let d = 0; d < deltas.length; d++) {
        off += deltas[d];
        if (off + 4 > img.byteLength) {
          throw new RelpackError(`format ${f} at ${pos}: offset 0x${off.toString(16)} past segment ${seg}`);
        }
        const value = readU32(img, off);
        sseg = kernel ? layout.findKernel(value) : layout.findVita3k(value);
        if (sseg === null) {
          throw new RelpackError(`format ${f} at ${pos}: word 0x${value.toString(16)} at ${seg}:0x${off.toString(16)} is in no segment`);
        }
        a = (value - layout.vaddr.get(sseg)) >>> 0;
        writeU32(img, off, (layout.base.get(sseg) + a) >>> 0);
        if (resolved !== null) resolved.push([seg, off, R_ARM_ABS32, sseg, a]);
      }
      code1 = R_ARM_ABS32;
      code2 = 0;
      if (!kernel) {
        symseg = sseg;
        addend = a;
      }
      continue;
    }

    const img = images.get(seg);
    if (!img) {
      throw new RelpackError(`format ${f} at ${pos}: unknown segment ${seg}`);
    }
    if (symseg !== 0xF && !layout.base.has(symseg)) {
      throw new RelpackError(`format ${f} at ${pos}: unknown symbol segment ${symseg}`);
    }
    const s = symseg === 0xF ? 0 : layout.base.get(symseg);
    const segBase = layout.base.get(seg);
    for (let k = 0; k < sites.length; k++) {
      const o = sites[k][0];
      const c = sites[k][1];
      if (o + 4 > img.byteLength) {
        throw new RelpackError(`format ${f} at ${pos}: offset 0x${o.toString(16)} past segment ${seg}`);
      }
      write(img, o, c, s, addend, (segBase + o) >>> 0);
      if (resolved !== null) resolved.push([seg, o, c, symseg, addend]);
    }
  }
  return images;
}

// ---------------------------------------------------------------------------------------------------------------
// Packing

function unchangedAtLink(seg, off, code, symseg, addend, layout, images) {
  const img = images.get(seg);
  if (off + 4 > img.byteLength) return false;
  const origWord = readU32(img, off);
  const tmp = new Uint8Array(4);
  const symVaddr = layout.vaddr.get(symseg);
  const siteVaddr = (layout.vaddr.get(seg) + off) >>> 0;
  for (let m = 0; m < MODELS.length; m++) {
    writeU32(tmp, 0, origWord);
    try {
      WRITERS[MODELS[m]](tmp, 0, code, symVaddr, addend, siteVaddr);
    } catch (err) {
      if (err instanceof RelpackError) return false;
      throw err;
    }
    if (readU32(tmp, 0) !== origWord) return false;
  }
  return true;
}

function emitHead(builder, fmtCounts, seg, off, code, symseg, addend) {
  if (off < (1 << 22) && addend < (1 << 22)) {
    fmtCounts[1] = (fmtCounts[1] || 0) + 1;
    const w0 = (1 | (symseg << 4) | (code << 8) | (seg << 16) | ((off & 0xFFF) << 20)) >>> 0;
    const w1 = (((off >>> 12) & 0x3FF) | (addend << 10)) >>> 0;
    builder.push2(w0, w1);
  } else {
    fmtCounts[0] = (fmtCounts[0] || 0) + 1;
    const w0 = ((symseg << 4) | (code << 8) | (seg << 16)) >>> 0;
    builder.push3(w0, addend >>> 0, off >>> 0);
  }
}

export function pack(entries, velf, stats = null) {
  const loads = velf.loads();
  const linkBases = new Map();
  const images = new Map();
  for (const [s, info] of loads.entries()) {
    linkBases.set(s, info.vaddr);
    images.set(s, velf.image(s));
  }
  const layout = new Layout(loads, linkBases);

  for (let i = 0; i < entries.length; i++) {
    const e = entries[i];
    if (!loads.has(e[0]) || (!loads.has(e[3]) && e[3] !== 0xF)) {
      throw new RelpackError(`entry [${e.join(', ')}] names a segment that isn't loaded`);
    }
    const segInfo = loads.get(e[0]);
    const siteOff = e[1] >>> 0;
    if (siteOff + 4 > segInfo.filesz) {
      throw new RelpackError(
        `relocation site ${e[0]}:0x${siteOff.toString(16)}..0x${(siteOff + 4).toString(16)} ` +
        `exceeds PT_LOAD file-backed size 0x${segInfo.filesz.toString(16)}`
      );
    }
  }

  // Crowded sites: multiple entries on the same offset, or overlapping 4-byte words.
  const count = new Map();
  const bySeg = new Map();
  for (let i = 0; i < entries.length; i++) {
    const seg = entries[i][0];
    const off = entries[i][1];
    const key = siteKey(seg, off);
    const prev = count.get(key) || 0;
    count.set(key, prev + 1);
    if (prev === 0) {
      let arr = bySeg.get(seg);
      if (!arr) {
        arr = [];
        bySeg.set(seg, arr);
      }
      arr.push(off);
    }
  }

  const crowded = new Set();
  for (const [key, n] of count.entries()) {
    if (n > 1) crowded.add(key);
  }
  for (const [seg, offs] of bySeg.entries()) {
    offs.sort((a, b) => a - b);
    for (let i = 1; i < offs.length; i++) {
      if (offs[i] - offs[i - 1] < 4) {
        crowded.add(siteKey(seg, offs[i]));
        crowded.add(siteKey(seg, offs[i - 1]));
      }
    }
  }

  const st = {
    entries_in: entries.length,
    dropped_pcrel: 0,
    kept_pcrel: 0,
    abs_packed: 0,
    abs_explicit: 0,
    mov_pairs: 0,
    crowded: crowded.size,
    dropped_none: 0,
  };

  const kept = [];
  const words = [];
  const movw = new Map();
  const movt = new Map();
  const fallback = [];

  for (let i = 0; i < entries.length; i++) {
    const e = entries[i];
    const seg = e[0];
    const off = e[1];
    const code = e[2];
    const symseg = e[3];
    const addend = e[4];
    const key = siteKey(seg, off);
    if (crowded.has(key)) {
      fallback.push(e);
      continue;
    }
    if (code === R_ARM_NONE || code === R_ARM_V4BX) {
      st.dropped_none++;
      continue;
    }
    if (PCREL_CODES.has(code) && symseg === seg) {
      if (unchangedAtLink(seg, off, code, symseg, addend, layout, images)) {
        st.dropped_pcrel++;
        continue;
      }
      st.kept_pcrel++;
    } else if (ABS_CODES.has(code) && symseg !== 0xF && (off & 3) === 0 && off + 4 <= images.get(seg).byteLength) {
      const value = readU32(images.get(seg), off);
      if (
        layout.findKernel(value) === symseg &&
        layout.findVita3k(value) === symseg &&
        ((value - layout.vaddr.get(symseg)) >>> 0) === addend
      ) {
        words.push([seg, off]);
        st.abs_packed++;
        continue;
      }
      st.abs_explicit++;
    } else if (MOV_PAIRS.has(code) && symseg !== 0xF) {
      movw.set(key, e);
      continue;
    } else if ((code === R_ARM_MOVT_ABS || code === R_ARM_THM_MOVT_ABS) && symseg !== 0xF) {
      movt.set(key, e);
      continue;
    }
    kept.push(e);
  }

  // Pair MOVW/MOVT on one symbol when MOVT is 1..31 bytes after MOVW.
  const movwKeys = [...movw.keys()].sort((a, b) => a - b);
  const pairs = [];
  for (let i = 0; i < movwKeys.length; i++) {
    const e = movw.get(movwKeys[i]);
    const seg = e[0];
    const off = e[1];
    const [want, thumb] = MOV_PAIRS.get(e[2]);
    let mate = null;
    if (e[4] < (1 << 22)) {
      const step = thumb ? 2 : 4;
      for (let d = step; d < 32; d += step) {
        const t = movt.get(siteKey(seg, off + d));
        if (t !== undefined && t[2] === want && t[3] === e[3] && t[4] === e[4]) {
          mate = d;
          break;
        }
      }
    }
    if (mate === null) {
      kept.push(e);
    } else {
      movt.delete(siteKey(seg, off + mate));
      pairs.push([seg, off, e[3], e[4], thumb, mate]);
    }
  }
  for (const e of movt.values()) kept.push(e);
  st.mov_pairs = pairs.length;

  // Build per-segment sorted unit arrays.
  // kind: 0 = pointer word, 1 = MOVW/MOVT pair, 2 = explicit single relocation
  const units = new Map();
  const pushUnit = (seg, u) => {
    let arr = units.get(seg);
    if (!arr) {
      arr = [];
      units.set(seg, arr);
    }
    arr.push(u);
  };
  for (let i = 0; i < words.length; i++) {
    pushUnit(words[i][0], [words[i][1], 0, null]);
  }
  for (let i = 0; i < pairs.length; i++) {
    const p = pairs[i];
    pushUnit(p[0], [p[1], 1, [p[2], p[3], p[4], p[5]]]);
  }
  for (let i = 0; i < kept.length; i++) {
    const e = kept[i];
    pushUnit(e[0], [e[1], 2, [e[2], e[3], e[4]]]);
  }

  for (const us of units.values()) {
    us.sort((a, b) => a[0] - b[0]);
    const split = [];
    for (let i = 0; i < us.length; i++) {
      if (us[i][1] === 1 && (i === 0 || us[i][0] - us[i - 1][0] >= (1 << 18))) {
        split.push(i);
      }
    }
    if (split.length > 0) {
      for (let sIdx = split.length - 1; sIdx >= 0; sIdx--) {
        const i = split[sIdx];
        const off = us[i][0];
        const [symseg, addend, thumb, d] = us[i][2];
        const c1 = thumb ? R_ARM_THM_MOVW_ABS_NC : R_ARM_MOVW_ABS_NC;
        const c2 = thumb ? R_ARM_THM_MOVT_ABS : R_ARM_MOVT_ABS;
        us[i] = [off, 2, [c1, symseg, addend]];
        us.push([off + d, 2, [c2, symseg, addend]]);
      }
      us.sort((a, b) => a[0] - b[0]);
    }
    st.mov_pairs -= split.length;
  }

  const builder = new U32Builder(Math.max(1024, entries.length));
  const fmt = {};

  const sortedSegs = [...units.keys()].sort((a, b) => a - b);
  for (let sIdx = 0; sIdx < sortedSegs.length; sIdx++) {
    const seg = sortedSegs[sIdx];
    const us = units.get(seg);
    let cur = null;
    let i = 0;
    const n = us.length;
    while (i < n) {
      const off = us[i][0];
      const kind = us[i][1];
      const data = us[i][2];
      if (kind === 0 && cur !== null) {
        let j = i;
        const deltas = [];
        let prev = cur;
        while (j < n && us[j][1] === 0) {
          deltas.push(us[j][0] - prev);
          prev = us[j][0];
          j++;
        }
        let k = 0;
        while (k < deltas.length) {
          let bestF = 0;
          let bestC = 0;
          let bestBits = 0;
          for (let p = 0; p < PACKED_WORDS.length; p++) {
            const [f, maxn, bits] = PACKED_WORDS[p];
            const lim = (1 << bits) * 4;
            let c = 0;
            while (c < maxn && k + c < deltas.length && (deltas[k + c] & 3) === 0 && deltas[k + c] > 0 && deltas[k + c] < lim) {
              c++;
            }
            if (c > 0 && c > bestC) {
              bestF = f;
              bestC = c;
              bestBits = bits;
            }
          }
          if (bestC === 0) {
            const dl = deltas[k];
            if (!(dl > 0 && dl < (1 << 28))) {
              throw new RelpackError(`pointer delta 0x${dl.toString(16)} at ${seg}:0x${us[i + k][0].toString(16)}`);
            }
            fmt[6] = (fmt[6] || 0) + 1;
            builder.push1((6 | (dl << 4)) >>> 0);
            k++;
          } else {
            let v = 0;
            for (let t = 0; t < bestC; t++) {
              v = (v | ((deltas[k + t] >>> 2) << (bestBits * t))) >>> 0;
            }
            fmt[bestF] = (fmt[bestF] || 0) + 1;
            builder.push1((bestF | (v << 4)) >>> 0);
            k += bestC;
          }
        }
        cur = us[j - 1][0];
        i = j;
        continue;
      }
      if (kind === 1) {
        const [symseg, addend, thumb, d] = data;
        if (cur === null || off < cur || off - cur >= (1 << 18)) {
          throw new RelpackError(`internal error: invalid format 3 delta at ${seg}:0x${off.toString(16)}`);
        }
        fmt[3] = (fmt[3] || 0) + 1;
        const w0 = (3 | (symseg << 4) | (thumb << 8) | ((off - cur) << 9) | (d << 27)) >>> 0;
        builder.push2(w0, addend >>> 0);
        cur = off;
        i++;
        continue;
      }
      let code, symseg, addend;
      if (kind === 0) {
        const value = readU32(images.get(seg), off);
        symseg = layout.findKernel(value);
        code = R_ARM_ABS32;
        addend = (value - layout.vaddr.get(symseg)) >>> 0;
      } else {
        [code, symseg, addend] = data;
      }
      if (cur !== null && off - cur < (1 << 16)) {
        fmt[2] = (fmt[2] || 0) + 1;
        const w0 = (2 | (symseg << 4) | (code << 8) | ((off - cur) << 16)) >>> 0;
        builder.push2(w0, addend >>> 0);
      } else {
        emitHead(builder, fmt, seg, off, code, symseg, addend);
      }
      cur = off;
      i++;
    }
  }

  for (let i = 0; i < fallback.length; i++) {
    const [seg, off, code, symseg, addend] = fallback[i];
    fmt[0] = (fmt[0] || 0) + 1;
    const w0 = ((symseg << 4) | (code << 8) | (seg << 16)) >>> 0;
    builder.push3(w0, addend >>> 0, off >>> 0);
  }

  const outBytes = builder.toUint8Array();
  if (stats !== null) {
    Object.assign(stats, st);
    const sortedFmt = {};
    for (const k of Object.keys(fmt).map(Number).sort((a, b) => a - b)) {
      sortedFmt[k] = fmt[k];
    }
    stats.formats = sortedFmt;
    stats.bytes_out = outBytes.byteLength;
  }
  return outBytes;
}

export function packVelf(velfBytes) {
  const t0 = typeof performance !== 'undefined' && performance.now ? performance.now() : Date.now();
  const velf = new Velf(velfBytes);
  const rels = velf.relPhdrs();
  if (rels.length !== 1) {
    throw new RelpackError(`expected one SCE relocation segment, found ${rels.length}`);
  }
  const table = velf.relTable(rels[0]);
  const entries = decodeType0(table);
  const stats = {};
  const packed = pack(entries, velf, stats);
  const bytes = replaceRelTable(velf, packed);
  stats.bytes_in = table.byteLength;
  const loadsObj = {};
  for (const [s, info] of velf.loads().entries()) {
    loadsObj[String(s)] = { vaddr: info.vaddr, filesz: info.filesz, memsz: info.memsz };
  }
  stats.loads = loadsObj;
  const t1 = typeof performance !== 'undefined' && performance.now ? performance.now() : Date.now();
  stats.seconds = Math.round(((t1 - t0) / 1000) * 100) / 100;
  return { bytes, stats };
}

export function summary(st) {
  const mib = 1 << 20;
  const fm = Object.entries(st.formats).map(([f, n]) => `${f}:${n}`).join(' ');
  return (
    `relpack: ${st.entries_in} entries, ${(st.bytes_in / mib).toFixed(2)} MiB -> ${(st.bytes_out / mib).toFixed(2)} MiB ` +
    `(formats ${fm}); dropped ${st.dropped_pcrel} same-segment PC-relative (kept ${st.kept_pcrel}), ` +
    `${st.abs_packed} pointers from memory (${st.abs_explicit} explicit), ${st.mov_pairs} MOVW/MOVT ` +
    `pairs, ${st.crowded} crowded sites; ${st.seconds} s`
  );
}
