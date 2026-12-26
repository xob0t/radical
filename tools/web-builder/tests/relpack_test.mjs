// Unit tests and CLI bridge for tools/web-builder/relpack.js.
// Standalone mode: node tools/web-builder/tests/relpack_test.mjs
// CLI pack mode:   node tools/web-builder/tests/relpack_test.mjs --pack <in.velf> <out.velf> [--stats <stats.json>]
import assert from 'node:assert/strict';
import { readFile, writeFile } from 'node:fs/promises';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const relpack = await import(pathToFileURL(join(here, '..', 'relpack.js')).href);
const fself = await import(pathToFileURL(join(here, '..', 'fself.js')).href);

const { makeFself, parseFself } = fself;

const {
  Velf,
  Layout,
  RelpackError,
  PT_LOAD,
  PT_SCE_RELA,
  SHT_SCE_RELA,
  R_ARM_NONE,
  R_ARM_ABS32,
  R_ARM_REL32,
  R_ARM_THM_CALL,
  R_ARM_CALL,
  R_ARM_JUMP24,
  R_ARM_TARGET1,
  R_ARM_V4BX,
  R_ARM_PREL31,
  R_ARM_MOVW_ABS_NC,
  R_ARM_MOVT_ABS,
  R_ARM_THM_MOVW_ABS_NC,
  R_ARM_THM_MOVT_ABS,
  MODELS,
  applyTable,
  packVelf,
  walk,
  formatCounts,
  replaceRelTable,
} = relpack;

function writeU32(buf, off, v) {
  new DataView(buf.buffer, buf.byteOffset, buf.byteLength).setUint32(off, v >>> 0, true);
}

function writeU16(buf, off, v) {
  new DataView(buf.buffer, buf.byteOffset, buf.byteLength).setUint16(off, v & 0xFFFF, true);
}

function align(x, a = 16) {
  return (x + a - 1) & ~(a - 1);
}

const V0 = 0x81000000;
const V1 = 0x81800000;
const MOVW_THUMB = 0x0000F240;
const MOVT_THUMB = 0x0000F2C0;
const MOVW_ARM = 0xE3000000;
const MOVT_ARM = 0xE3400000;
const BL_THUMB = 0xF800F000;
const B_ARM = 0xEA000000;

function buildSyntheticVelf(seg0Init, seg1Init, memsz1, entries) {
  const seg0 = new Uint8Array(seg0Init);
  const seg1Full = new Uint8Array(memsz1);
  seg1Full.set(seg1Init, 0);

  const table = new Uint8Array(entries.length * 12);
  const tdv = new DataView(table.buffer);
  for (let i = 0; i < entries.length; i++) {
    const [seg, off, code, sym, add] = entries[i];
    tdv.setUint32(i * 12 + 0, ((sym << 4) | (code << 8) | (seg << 16)) >>> 0, true);
    tdv.setUint32(i * 12 + 4, add >>> 0, true);
    tdv.setUint32(i * 12 + 8, off >>> 0, true);
  }

  const loads = new Map([
    [0, { vaddr: V0, filesz: seg0.byteLength, memsz: seg0.byteLength, offset: 0 }],
    [1, { vaddr: V1, filesz: seg1Init.byteLength, memsz: memsz1, offset: 0 }],
  ]);
  const images = new Map([[0, seg0], [1, seg1Full]]);
  applyTable(table, images, new Layout(loads, new Map([[0, V0], [1, V1]])), 'kernel');

  const seg1 = seg1Full.subarray(0, seg1Init.byteLength);
  const o0 = 0x100;
  const o1 = align(o0 + seg0.byteLength, 16);
  const orel = align(o1 + seg1.byteLength, 16);
  const shstr = new TextEncoder().encode('\0.text\0.data\0.bss\0.sce.rel\0.shstrtab\0');
  const ostr = orel + table.byteLength;
  const oshdr = align(ostr + shstr.byteLength, 4);
  const nsh = 6;
  const out = new Uint8Array(oshdr + nsh * 40);

  out.set([0x7F, 0x45, 0x4C, 0x46, 1, 1, 1], 0);
  writeU16(out, 0x10, 0xFE04);
  writeU16(out, 0x12, 40);
  writeU32(out, 0x14, 1);
  writeU32(out, 0x18, 0); // seg 0, off 0
  writeU32(out, 0x1C, 52);
  writeU32(out, 0x20, oshdr);
  writeU32(out, 0x24, 0x05000000);
  writeU16(out, 0x28, 52);
  writeU16(out, 0x2A, 32);
  writeU16(out, 0x2C, 3);
  writeU16(out, 0x2E, 40);
  writeU16(out, 0x30, nsh);
  writeU16(out, 0x32, 5);

  const phdrs = [
    [PT_LOAD, o0, V0, V0, seg0.byteLength, seg0.byteLength, 5, 0x10],
    [PT_LOAD, o1, V1, V1, seg1.byteLength, memsz1, 6, 0x10],
    [PT_SCE_RELA, orel, 0, 0, table.byteLength, 0, 0, 0x10],
  ];
  for (let i = 0; i < phdrs.length; i++) {
    for (let k = 0; k < 8; k++) writeU32(out, 52 + i * 32 + k * 4, phdrs[i][k]);
  }
  out.set(seg0, o0);
  out.set(seg1, o1);
  out.set(table, orel);
  out.set(shstr, ostr);

  const shdrs = [
    [0, 0, 0, 0, 0, 0, 0, 0, 0, 0],
    [1, 1, 6, V0, o0, seg0.byteLength, 0, 0, 4, 0],
    [7, 1, 3, V1, o1, seg1.byteLength, 0, 0, 4, 0],
    [13, 8, 3, V1 + seg1.byteLength, o1 + seg1.byteLength, memsz1 - seg1.byteLength, 0, 0, 4, 0],
    [18, SHT_SCE_RELA, 0, 0, orel, table.byteLength, 0, 0, 4, 0],
    [27, 3, 0, 0, ostr, shstr.byteLength, 0, 0, 1, 0],
  ];
  for (let i = 0; i < shdrs.length; i++) {
    for (let k = 0; k < 10; k++) writeU32(out, oshdr + i * 40 + k * 4, shdrs[i][k]);
  }
  return out;
}

async function runSelfTests() {
  // 1. Rich synthetic .velf covering formats 0, 1, 2, 3 (Thumb + ARM), 6, 7, 8, 9, dropped/kept PC-rel, crowded, NONE/V4BX.
  const size0 = 4608 * 1024;
  const size1 = 16384;
  const mem1 = 8 << 20;
  const seg0 = new Uint8Array(size0);
  const seg1 = new Uint8Array(size1);
  const entries = [];

  // Same-segment PC-rel (dropped) & cross-segment PC-rel (kept)
  writeU32(seg0, 0x40, BL_THUMB);
  entries.push([0, 0x40, R_ARM_THM_CALL, 0, 0x100]);
  writeU32(seg0, 0x48, B_ARM);
  entries.push([0, 0x48, R_ARM_JUMP24, 0, 0x200]);
  entries.push([0, 0x50, R_ARM_PREL31, 0, 0x300]);
  entries.push([0, 0x58, R_ARM_REL32, 0, 0x400]);
  writeU32(seg0, 0x60, BL_THUMB);
  entries.push([0, 0x60, R_ARM_THM_CALL, 1, 0x20]); // cross-segment -> kept
  entries.push([0, 0x68, R_ARM_NONE, 0, 0]);
  entries.push([0, 0x6C, R_ARM_V4BX, 0, 0]);

  // Thumb MOVW/MOVT pair (format 3) & ARM MOVW/MOVT pair (format 3) & big-addend pair (split)
  writeU32(seg0, 0x100, MOVW_THUMB);
  writeU32(seg0, 0x104, MOVT_THUMB);
  entries.push([0, 0x100, R_ARM_THM_MOVW_ABS_NC, 1, 0x400]);
  entries.push([0, 0x104, R_ARM_THM_MOVT_ABS, 1, 0x400]);

  writeU32(seg0, 0x120, MOVW_ARM);
  writeU32(seg0, 0x128, MOVT_ARM);
  entries.push([0, 0x120, R_ARM_MOVW_ABS_NC, 0, 0x500]);
  entries.push([0, 0x128, R_ARM_MOVT_ABS, 0, 0x500]);

  writeU32(seg0, 0x140, MOVW_THUMB);
  writeU32(seg0, 0x144, MOVT_THUMB);
  entries.push([0, 0x140, R_ARM_THM_MOVW_ABS_NC, 1, 5 << 20]); // > 22 bits -> format 2/1
  entries.push([0, 0x144, R_ARM_THM_MOVT_ABS, 1, 5 << 20]);

  // Pointer runs covering formats 9 (step 4..12), 8 (step 16..60), 7 (step 64..508), 6 (step 512+)
  let off = 0x1000;
  for (let i = 0; i < 20; i++) {
    entries.push([0, off, i % 5 === 0 ? R_ARM_TARGET1 : R_ARM_ABS32, i % 2, 0x100 + i * 4]);
    off += 4; // format 9
  }
  for (let i = 0; i < 10; i++) {
    off += 24; // format 8 (delta = 6 words)
    entries.push([0, off, R_ARM_ABS32, 0, 0x200 + i * 4]);
  }
  for (let i = 0; i < 6; i++) {
    off += 200; // format 7 (delta = 50 words)
    entries.push([0, off, R_ARM_ABS32, 1, 0x300 + i * 4]);
  }
  off += 1024; // format 6 (delta > 508)
  entries.push([0, off, R_ARM_ABS32, 0, 0x400]);

  // Past 4 MiB + >64 KiB jump -> format 0 head
  entries.push([0, 0x450000, R_ARM_ABS32, 1, 0x100]);
  // Crowded site -> format 0 fallback
  entries.push([0, 0x460000, R_ARM_ABS32, 0, 0x40]);
  entries.push([0, 0x460000, R_ARM_ABS32, 0, 0x40]);

  // Segment 1 pointers
  entries.push([1, 0x10, R_ARM_ABS32, 0, 0x80]);
  entries.push([1, 0x14, R_ARM_ABS32, 1, 0x20]);

  const orig = buildSyntheticVelf(seg0, seg1, mem1, entries);
  const { bytes: packed, stats } = packVelf(orig);

  // Check all 8 output formats were exercised
  const fmtKeys = Object.keys(stats.formats).map(Number).sort((a, b) => a - b);
  assert.deepEqual(fmtKeys, [0, 1, 2, 3, 6, 7, 8, 9], `expected all formats, got ${JSON.stringify(stats.formats)}`);
  assert.equal(stats.dropped_pcrel, 4);
  assert.equal(stats.kept_pcrel, 0);
  assert.equal(stats.dropped_none, 2);
  assert.equal(stats.mov_pairs, 2);
  assert.equal(stats.crowded, 1);
  assert.ok(stats.bytes_out < stats.bytes_in);

  // Apply both original and packed tables at alternate load bases under both models and verify byte-identical images
  const origV = new Velf(orig);
  const packV = new Velf(packed);
  const testBases = [
    new Map([[0, V0], [1, V1]]),
    new Map([[0, 0x92000000], [1, 0x98000000]]),
    new Map([[0, 0xA4000000], [1, 0x82000000]]),
  ];
  for (const bases of testBases) {
    for (const model of MODELS) {
      const loads = origV.loads();
      const lay = new Layout(loads, bases);
      const a = new Map([[0, origV.image(0)], [1, origV.image(1)]]);
      const b = new Map([[0, packV.image(0)], [1, packV.image(1)]]);
      applyTable(origV.relTable(origV.relPhdrs()[0]), a, lay, model);
      applyTable(packV.relTable(packV.relPhdrs()[0]), b, lay, model);
      assert.deepEqual(b.get(0), a.get(0), `seg 0 mismatch for ${model}`);
      assert.deepEqual(b.get(1), a.get(1), `seg 1 mismatch for ${model}`);
    }
  }

  // 2. Kept PC-relative when linked word does not match
  const s0 = new Uint8Array(64);
  writeU32(s0, 8, BL_THUMB);
  const pcrelVelf = buildSyntheticVelf(s0, new Uint8Array(16), 16, [[0, 8, R_ARM_THM_CALL, 0, 0x20]]);
  writeU32(pcrelVelf, 0x100 + 8, BL_THUMB); // undo link
  const pcrelRes = packVelf(pcrelVelf);
  assert.equal(pcrelRes.stats.dropped_pcrel, 0);
  assert.equal(pcrelRes.stats.kept_pcrel, 1);

  // 3. Error cases
  assert.throws(() => new Velf(new Uint8Array(16)), RelpackError);
  assert.throws(
    () => applyTable(new Uint8Array([0x46, 0, 0, 0]), new Map([[0, new Uint8Array(16)]]),
      new Layout(new Map([[0, { vaddr: V0, filesz: 16, memsz: 16, offset: 0 }]]), new Map([[0, V0]])), 'kernel'),
    RelpackError,
  );

  // 4. formatCounts & walk sanity
  const counts = formatCounts(packV.relTable(packV.relPhdrs()[0]));
  assert.deepEqual(counts, stats.formats);
  let walked = 0;
  for (const _ of walk(packV.relTable(packV.relPhdrs()[0]), 'vita3k')) walked++;
  assert.equal(walked, Object.values(counts).reduce((a, b) => a + b, 0));

  // 5. replaceRelTable on SharedArrayBuffer-backed view
  const sab = new SharedArrayBuffer(orig.byteLength);
  new Uint8Array(sab).set(orig);
  const fromSab = packVelf(new Uint8Array(sab));
  assert.deepEqual(fromSab.bytes, packed);

  // 6. Regression tests for ELF header bounds, segment ranges, and relocation site bounds (Finding 5)
  const smallValid = buildSyntheticVelf(new Uint8Array(64), new Uint8Array(64), 128, [
    [0, 0, R_ARM_ABS32, 1, 0],
  ]);

  // 6a. e_phentsize < 32
  const badPhEnt = new Uint8Array(smallValid);
  writeU16(badPhEnt, 0x2A, 16);
  assert.throws(() => new Velf(badPhEnt), RelpackError);

  // 6b. e_shentsize < 40 when e_shnum > 0
  const badShEnt = new Uint8Array(smallValid);
  writeU16(badShEnt, 0x2E, 20);
  assert.throws(() => new Velf(badShEnt), RelpackError);

  // 6c. p_offset + p_filesz > bytes.length
  const badPhRange = new Uint8Array(smallValid);
  writeU32(badPhRange, 52 + 16, badPhRange.byteLength + 16); // phdr 0 p_filesz past EOF
  assert.throws(() => new Velf(badPhRange), RelpackError);

  // 6d. PT_LOAD p_memsz < p_filesz
  const badMemSz = new Uint8Array(smallValid);
  writeU32(badMemSz, 52 + 20, 32); // phdr 0 p_memsz (32) < p_filesz (64)
  assert.throws(() => new Velf(badMemSz), RelpackError);

  // 6e. Relocation site out of file-backed bounds: r_offset = 64 in a 64-byte segment (even with memsz=128)
  const badRelOff = new Uint8Array(smallValid);
  const relVelf = new Velf(badRelOff);
  const relPh = relVelf.phdrs[relVelf.relPhdrs()[0]];
  const relPos = relPh[1];
  // Patch entry 0 to seg=1 (filesz=64, memsz=128), r_offset=64 (past filesz!)
  writeU32(badRelOff, relPos + 0, ((0 << 4) | (R_ARM_ABS32 << 8) | (1 << 16)) >>> 0);
  writeU32(badRelOff, relPos + 4, 0);
  writeU32(badRelOff, relPos + 8, 64);
  assert.throws(() => packVelf(badRelOff), RelpackError);

  // 6f. Partial 4-byte overrun: r_offset = 62 in a 64-byte segment (62 + 4 = 66 > 64)
  const badRelEdge = new Uint8Array(badRelOff);
  writeU32(badRelEdge, relPos + 8, 62);
  assert.throws(() => packVelf(badRelEdge), RelpackError);

  // 6g. Unsigned wraparound: r_offset = 0xFFFFFFFC
  const badRelWrap = new Uint8Array(badRelOff);
  writeU32(badRelWrap, relPos + 8, 0xFFFFFFFC);
  assert.throws(() => packVelf(badRelWrap), RelpackError);

  // 6h. Last valid 4-byte slot (r_offset = 60 in a 64-byte segment) succeeds
  const edgeValid = buildSyntheticVelf(new Uint8Array(64), new Uint8Array(64), 128, [
    [1, 60, R_ARM_ABS32, 0, 0],
  ]);
  const edgePacked = packVelf(edgeValid);
  assert.ok(edgePacked.bytes.byteLength > 0);

  // 7. Regression tests for BSS-only PT_LOAD at EOF & post-reltab e_phoff / overlapping headers
  // 7a. BSS-only PT_LOAD (p_filesz === 0) sitting at EOF (oldEnd) -> packVelf -> new Velf() -> makeFself()
  {
    const bssSeg0 = new Uint8Array(0x200);
    // Valid sce_module_info_raw at seg0 + 0x20 for makeFself()
    bssSeg0[0x22] = 1;
    bssSeg0[0x23] = 1;
    bssSeg0.set(new TextEncoder().encode('BssTestMod\0'), 0x24);
    const bssSeg1 = new Uint8Array(0x100);
    const bssEntries = [];
    for (let i = 0; i < 20; i++) {
      bssEntries.push([0, 0x100 + i * 4, R_ARM_ABS32, 1, i * 4]);
    }
    const bssTable = new Uint8Array(bssEntries.length * 12);
    const btdv = new DataView(bssTable.buffer);
    for (let i = 0; i < bssEntries.length; i++) {
      const [seg, rOff, code, sym, add] = bssEntries[i];
      btdv.setUint32(i * 12 + 0, ((sym << 4) | (code << 8) | (seg << 16)) >>> 0, true);
      btdv.setUint32(i * 12 + 4, add >>> 0, true);
      btdv.setUint32(i * 12 + 8, rOff >>> 0, true);
    }
    const bssLoads = new Map([
      [0, { vaddr: V0, filesz: bssSeg0.byteLength, memsz: bssSeg0.byteLength, offset: 0 }],
      [1, { vaddr: V1, filesz: bssSeg1.byteLength, memsz: 0x200, offset: 0 }],
    ]);
    applyTable(
      bssTable,
      new Map([[0, bssSeg0], [1, new Uint8Array(0x200)]]),
      new Layout(bssLoads, new Map([[0, V0], [1, V1]])),
      'kernel',
    );
    const o0 = 0x100;
    const o1 = align(o0 + bssSeg0.byteLength, 16);
    const orel = align(o1 + bssSeg1.byteLength, 16);
    const oldEnd = orel + bssTable.byteLength;
    const bssVelf = new Uint8Array(oldEnd);
    bssVelf.set([0x7F, 0x45, 0x4C, 0x46, 1, 1, 1], 0);
    writeU16(bssVelf, 0x10, 0xFE04);
    writeU16(bssVelf, 0x12, 40);
    writeU32(bssVelf, 0x14, 1);
    writeU32(bssVelf, 0x18, (0 << 30) | 0x20);
    writeU32(bssVelf, 0x1C, 52);
    writeU32(bssVelf, 0x20, 0);
    writeU32(bssVelf, 0x24, 0x05000000);
    writeU16(bssVelf, 0x28, 52);
    writeU16(bssVelf, 0x2A, 32);
    writeU16(bssVelf, 0x2C, 4); // 4 phdrs: text, data, rel, bss-only PT_LOAD at EOF
    const bssPhdrs = [
      [PT_LOAD, o0, V0, V0, bssSeg0.byteLength, bssSeg0.byteLength, 5, 0x1000],
      [PT_LOAD, o1, V1, V1, bssSeg1.byteLength, 0x200, 6, 0x1000],
      [PT_SCE_RELA, orel, 0, 0, bssTable.byteLength, 0, 0, 0x10],
      [PT_LOAD, oldEnd, 0x81900000, 0x81900000, 0, 0x1000, 6, 0x1000], // BSS-only at EOF
    ];
    for (let i = 0; i < bssPhdrs.length; i++) {
      for (let k = 0; k < 8; k++) writeU32(bssVelf, 52 + i * 32 + k * 4, bssPhdrs[i][k]);
    }
    bssVelf.set(bssSeg0, o0);
    bssVelf.set(bssSeg1, o1);
    bssVelf.set(bssTable, orel);

    const { bytes: bssPacked, stats: bssStats } = packVelf(bssVelf);
    assert.ok(bssPacked.byteLength < bssVelf.byteLength, 'expected BSS test velf to shrink');
    assert.ok(bssStats.bytes_out < bssStats.bytes_in);
    const parsedBss = new Velf(bssPacked);
    assert.equal(parsedBss.phdrs[3][0], PT_LOAD);
    assert.equal(parsedBss.phdrs[3][4], 0);
    assert.equal(parsedBss.phdrs[3][5], 0x1000);
    assert.ok(parsedBss.phdrs[3][1] <= bssPacked.byteLength, 'BSS-only PT_LOAD p_offset ran past new EOF');
    assert.equal(parsedBss.phdrs[3][1], bssPacked.byteLength);

    // Full makeFself + parseFself round-trip on the packed BSS-only VELF
    const { bytes: selfBytes } = await makeFself(bssPacked);
    const parsedSelf = await parseFself(selfBytes, { decompress: true });
    assert.equal(parsedSelf.segments.length, 4);
    assert.equal(parsedSelf.segments[3].data.byteLength, 0);
    assert.equal(parsedSelf.phdrs[3].p_memsz, 0x1000);
  }

  // 7b. VELF whose program header table follows the relocation table (e_phoff >= relOff + relSize)
  {
    const pSeg0 = new Uint8Array(0x200);
    const pSeg1 = new Uint8Array(0x100);
    const pEntries = [];
    for (let i = 0; i < 20; i++) {
      pEntries.push([0, 0x100 + i * 4, R_ARM_ABS32, 1, i * 4]);
    }
    const pTable = new Uint8Array(pEntries.length * 12);
    const ptdv = new DataView(pTable.buffer);
    for (let i = 0; i < pEntries.length; i++) {
      const [seg, rOff, code, sym, add] = pEntries[i];
      ptdv.setUint32(i * 12 + 0, ((sym << 4) | (code << 8) | (seg << 16)) >>> 0, true);
      ptdv.setUint32(i * 12 + 4, add >>> 0, true);
      ptdv.setUint32(i * 12 + 8, rOff >>> 0, true);
    }
    const pLoads = new Map([
      [0, { vaddr: V0, filesz: pSeg0.byteLength, memsz: pSeg0.byteLength, offset: 0 }],
      [1, { vaddr: V1, filesz: pSeg1.byteLength, memsz: 0x200, offset: 0 }],
    ]);
    applyTable(
      pTable,
      new Map([[0, pSeg0], [1, new Uint8Array(0x200)]]),
      new Layout(pLoads, new Map([[0, V0], [1, V1]])),
      'kernel',
    );
    const o0 = 0x40;
    const o1 = o0 + pSeg0.byteLength;
    const orel = align(o1 + pSeg1.byteLength, 16);
    const oldEnd = orel + pTable.byteLength;
    const oldPhoff = align(oldEnd, 16);
    const phSize = 3 * 32;
    const postPhVelf = new Uint8Array(oldPhoff + phSize);
    postPhVelf.set([0x7F, 0x45, 0x4C, 0x46, 1, 1, 1], 0);
    writeU16(postPhVelf, 0x10, 0xFE04);
    writeU16(postPhVelf, 0x12, 40);
    writeU32(postPhVelf, 0x14, 1);
    writeU32(postPhVelf, 0x18, 0);
    writeU32(postPhVelf, 0x1C, oldPhoff); // program headers placed AFTER relocation table
    writeU32(postPhVelf, 0x20, 0);
    writeU32(postPhVelf, 0x24, 0x05000000);
    writeU16(postPhVelf, 0x28, 52);
    writeU16(postPhVelf, 0x2A, 32);
    writeU16(postPhVelf, 0x2C, 3);
    const phdrs = [
      [PT_LOAD, o0, V0, V0, pSeg0.byteLength, pSeg0.byteLength, 5, 0x10],
      [PT_LOAD, o1, V1, V1, pSeg1.byteLength, 0x200, 6, 0x10],
      [PT_SCE_RELA, orel, 0, 0, pTable.byteLength, 0, 0, 0x10],
    ];
    for (let i = 0; i < phdrs.length; i++) {
      for (let k = 0; k < 8; k++) writeU32(postPhVelf, oldPhoff + i * 32 + k * 4, phdrs[i][k]);
    }
    postPhVelf.set(pSeg0, o0);
    postPhVelf.set(pSeg1, o1);
    postPhVelf.set(pTable, orel);

    const { bytes: postPhPacked } = packVelf(postPhVelf);
    assert.ok(postPhPacked.byteLength < oldPhoff + phSize, 'expected newLen < oldPhoff + phSize');
    const origPostV = new Velf(postPhVelf);
    const packPostV = new Velf(postPhPacked);
    const expectedShift = postPhPacked.byteLength - postPhVelf.byteLength;
    assert.equal(packPostV.e_phoff, oldPhoff + expectedShift);
    assert.equal(packPostV.phdrs.length, 3);
    // Verify relocations apply identically at alternate load bases under both loader models
    const altBases = new Map([[0, 0x91000000], [1, 0x95000000]]);
    for (const model of MODELS) {
      const lay = new Layout(origPostV.loads(), altBases);
      const a = new Map([[0, origPostV.image(0)], [1, origPostV.image(1)]]);
      const b = new Map([[0, packPostV.image(0)], [1, packPostV.image(1)]]);
      applyTable(origPostV.relTable(2), a, lay, model);
      applyTable(packPostV.relTable(2), b, lay, model);
      assert.deepEqual(b.get(0), a.get(0), `post-reltab e_phoff seg0 mismatch (${model})`);
      assert.deepEqual(b.get(1), a.get(1), `post-reltab e_phoff seg1 mismatch (${model})`);
    }

    // 7c. Overlapping e_phoff inside [relOff, oldEnd) throws RelpackError cleanly
    const overlapPh = new Uint8Array(postPhVelf);
    // Extend PT_SCE_RELA filesz to overlap the program header table (still inside file bounds)
    writeU32(overlapPh, oldPhoff + 2 * 32 + 16, phSize + pTable.byteLength);
    assert.throws(() => replaceRelTable(new Velf(overlapPh), new Uint8Array(0)), RelpackError);
  }

  // Suppress unused import lint
  assert.equal(typeof replaceRelTable, 'function');
  assert.equal(typeof R_ARM_CALL, 'number');

  console.log(JSON.stringify({ ok: true, tests: 7, formats: stats.formats, bytes_in: stats.bytes_in, bytes_out: stats.bytes_out }));
}

const args = process.argv.slice(2);
if (args[0] === '--pack') {
  const inPath = resolve(args[1]);
  const outPath = resolve(args[2]);
  let statsPath = null;
  if (args[3] === '--stats' && args[4]) statsPath = resolve(args[4]);
  const input = new Uint8Array(await readFile(inPath));
  const { bytes, stats } = packVelf(input);
  await writeFile(outPath, bytes);
  if (statsPath) await writeFile(statsPath, JSON.stringify(stats, null, 1), 'utf8');
  console.log(JSON.stringify({ ok: true, bytes_in: stats.bytes_in, bytes_out: stats.bytes_out }));
} else {
  await runSelfTests();
}
