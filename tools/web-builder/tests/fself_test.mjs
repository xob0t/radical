// Unit tests and CLI bridge for tools/web-builder/fself.js.
// Standalone mode: node tools/web-builder/tests/fself_test.mjs
// CLI make mode:   node tools/web-builder/tests/fself_test.mjs --make <in.velf> <out.self> [--uncompressed] [--unsafe] [--zlib9]
import assert from 'node:assert/strict';
import { readFile, writeFile } from 'node:fs/promises';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import zlib from 'node:zlib';

const here = dirname(fileURLToPath(import.meta.url));
const fself = await import(pathToFileURL(join(here, '..', 'fself.js')).href);

const {
  makeFself,
  parseFself,
  computeModuleNid,
  FselfError,
  SCE_MAGIC,
  SCE_HEADER_LEN,
  SCE_SECURITY_HEADER_LEN,
  SCE_SELF_TYPE_NPDRM,
  SCE_SELF_TYPE_SECURITY,
  ET_SCE_EXEC,
  ET_SCE_RELEXEC,
  AUTHID_UNSAFE,
  AUTHID_SAFE,
  AUTHID_SECRET_SAFE,
  COMPRESSION_NONE,
  COMPRESSION_DEFLATE,
  ENCRYPTION_PLAIN,
  DIGEST_CONSTANT,
} = fself;

function buildTinyVelf({ eType = ET_SCE_RELEXEC, alignSeg0 = 0x10000, emptySeg2 = false } = {}) {
  // Build a realistic minimal .velf with:
  //   phdr 0: PT_LOAD (text + sce_module_info at offset 0x20)
  //   phdr 1: PT_LOAD (data)
  //   phdr 2: PT_SCE_RELA (relocation table, optionally empty)
  const seg0 = new Uint8Array(0x200);
  // Populate fake instructions + sce_module_info_raw (0x5C bytes at seg0 + 0x20)
  for (let i = 0; i < seg0.length; i++) seg0[i] = (i * 13 + 7) & 0xFF;
  const modInfoOff = 0x20;
  const modName = new TextEncoder().encode('RadicalTestMod\0');
  seg0.fill(0, modInfoOff, modInfoOff + 0x5C);
  seg0[modInfoOff + 2] = 1;
  seg0[modInfoOff + 3] = 1;
  seg0.set(modName, modInfoOff + 4);

  const seg1 = new Uint8Array(0x135); // intentionally non-4-byte-aligned size to test padding
  for (let i = 0; i < seg1.length; i++) seg1[i] = (i & 3) === 0 ? 0xAA : 0x55; // highly compressible

  const seg2 = emptySeg2 ? new Uint8Array(0) : new Uint8Array(24);
  if (!emptySeg2) seg2.fill(0x11);

  const o0 = 0x100;
  const o1 = o0 + seg0.length;
  const o2 = ((o1 + seg1.length + 15) & ~15);
  const total = o2 + seg2.length;

  const buf = new Uint8Array(total);
  const dv = new DataView(buf.buffer);

  buf.set([0x7F, 0x45, 0x4C, 0x46, 1, 1, 1], 0);
  dv.setUint16(0x10, eType, true);
  dv.setUint16(0x12, 0x28, true);
  dv.setUint32(0x14, 1, true);
  // For ET_SCE_RELEXEC: e_entry = (seg << 30) | offset_of_module_info_in_seg
  dv.setUint32(0x18, eType === ET_SCE_RELEXEC ? ((0 << 30) | modInfoOff) : 0x81000000, true);
  dv.setUint32(0x1C, 0x34, true); // e_phoff
  dv.setUint32(0x20, 0, true);
  dv.setUint32(0x24, 0x05000000, true);
  dv.setUint16(0x28, 0x34, true);
  dv.setUint16(0x2A, 0x20, true);
  dv.setUint16(0x2C, 3, true); // 3 phdrs

  const phdrs = [
    [1, o0, 0x81000000, eType === ET_SCE_EXEC ? modInfoOff : 0x81000000, seg0.length, seg0.length, 5, alignSeg0],
    [1, o1, 0x81010000, 0x81010000, seg1.length, seg1.length + 0x400, 6, 0x1000],
    [0x60000000, o2, 0, 0, seg2.length, 0, 0, 0x10],
  ];
  for (let i = 0; i < phdrs.length; i++) {
    for (let k = 0; k < 8; k++) dv.setUint32(0x34 + i * 0x20 + k * 4, phdrs[i][k], true);
  }
  buf.set(seg0, o0);
  buf.set(seg1, o1);
  buf.set(seg2, o2);
  return { velf: buf, modInfoFileOff: o0 + modInfoOff, seg0, seg1, seg2 };
}

async function sha256Bytes(bytes) {
  return new Uint8Array(await globalThis.crypto.subtle.digest('SHA-256', bytes));
}

async function runSelfTests() {
  // 1. Default compressed safe FSELF round-trip (ET_SCE_RELEXEC)
  const { velf, modInfoFileOff, seg0, seg1, seg2 } = buildTinyVelf();
  const velfCopy = new Uint8Array(velf);
  const { bytes: selfBytes, stats } = await makeFself(velf);

  // Must not mutate caller buffer
  assert.deepEqual(velf, velfCopy, 'makeFself mutated input velf buffer');

  const parsed = await parseFself(selfBytes, { decompress: true });
  assert.equal(parsed.header.magic, SCE_MAGIC);
  assert.equal(parsed.header.version, 3);
  assert.equal(parsed.header.sdk_type, 0xC0);
  assert.equal(parsed.header.header_type, 1);
  assert.equal(parsed.header.metadata_offset, 0x600);
  assert.equal(parsed.header.header_len, SCE_HEADER_LEN);
  assert.equal(parsed.header.elf_filesize, velf.byteLength);
  assert.equal(parsed.header.self_filesize, selfBytes.byteLength);
  assert.equal(parsed.header.self_offset, 4);
  assert.equal(parsed.header.appinfo_offset, 0x80);
  assert.equal(parsed.header.elf_offset, 0xA0);
  assert.equal(parsed.header.phdr_offset, 0xE0);
  assert.equal(parsed.header.controlinfo_size, 0x50 + 0x110 + 0x110 + 0x50);

  // Appinfo safe mode (default matches vita-make-fself -s)
  assert.equal(parsed.appinfo.authid, AUTHID_SAFE);
  assert.equal(parsed.appinfo.vendor_id, 0);
  assert.equal(parsed.appinfo.self_type, SCE_SELF_TYPE_NPDRM);
  assert.equal(parsed.appinfo.version, 0x0001000000000000n);

  // p_align clamped to 0x1000
  assert.equal(parsed.phdrs[0].p_align, 0x1000);
  assert.equal(parsed.elfHeader.e_flags, 0x05000000);

  // Module NID = double-SHA256 big-endian first 4 bytes, written LE at module_info + 0x34
  const expectedNid = await computeModuleNid(velf);
  assert.equal(stats.moduleNid, expectedNid);
  const expectedModVelf = new Uint8Array(velf);
  new DataView(expectedModVelf.buffer).setUint32(modInfoFileOff + 0x34, expectedNid, true);
  const expectedDigest = await sha256Bytes(expectedModVelf);

  // Verify controlinfo blocks (4, 5, 6, 7) and SHA-256 digest
  assert.deepEqual(parsed.controlInfos.map((c) => c.type), [4, 5, 6, 7]);
  assert.deepEqual(parsed.controlInfos[0].constant, DIGEST_CONSTANT);
  assert.deepEqual(parsed.controlInfos[0].elf_digest, expectedDigest);
  assert.equal(parsed.controlInfos[2].is_used, 1);

  // Verify segments: compressed, plain, 4-byte padded, 16-byte aligned between segments, exact round-trip
  assert.equal(parsed.segments.length, 3);
  assert.equal(parsed.segmentInfos[0].offset, SCE_HEADER_LEN);
  for (let i = 0; i < 3; i++) {
    const si = parsed.segmentInfos[i];
    assert.equal(si.compression, COMPRESSION_DEFLATE);
    assert.equal(si.encryption, ENCRYPTION_PLAIN);
    assert.equal(si.length % 4, 0, `segment ${i} length not 4-byte padded`);
    assert.equal(si.offset % 16, 0, `segment ${i} offset not 16-byte aligned`);
  }
  const expectedSeg0 = expectedModVelf.subarray(0x100, 0x100 + seg0.length);
  assert.deepEqual(parsed.segments[0].data, expectedSeg0);
  assert.deepEqual(parsed.segments[1].data, seg1);
  assert.deepEqual(parsed.segments[2].data, seg2);

  // Also verify Node's zlib.inflateSync directly decompresses CompressionStream output
  for (let i = 0; i < 3; i++) {
    const inf = new Uint8Array(zlib.inflateSync(parsed.segments[i].raw));
    assert.deepEqual(inf, parsed.segments[i].data);
  }

  // 2. Uncompressed + unsafe + noAslr + memBudget
  const uncomp = await makeFself(velf, {
    compressed: false,
    safe: false,
    noAslr: true,
    memBudget: 0x1000,
    phycontMemBudget: 0x400,
    attributeCinfo: 0x1234,
  });
  const pUncomp = await parseFself(uncomp.bytes, { decompress: true });
  assert.equal(pUncomp.appinfo.authid, AUTHID_UNSAFE);
  assert.equal(pUncomp.elfHeader.e_flags, 0x05001000);
  assert.equal(pUncomp.segmentInfos[0].compression, COMPRESSION_NONE);
  assert.equal(pUncomp.segmentInfos[1].length, (seg1.length + 3) & ~3);
  assert.deepEqual(pUncomp.segments[1].data, seg1);
  assert.equal(pUncomp.controlInfos[2].attr, 0x1234);
  assert.equal(pUncomp.controlInfos[2].phycont_memsize, 0x400);
  assert.equal(pUncomp.controlInfos[2].total_memsize, 0x1000);

  // 3. Secret-safe, explicit authid, and security selfType
  const secSafe = await makeFself(velf, { safe: 'secret' });
  assert.equal((await parseFself(secSafe.bytes)).appinfo.authid, AUTHID_SECRET_SAFE);

  const customAuth = await makeFself(velf, { authid: 0x2800000000000001n });
  assert.equal((await parseFself(customAuth.bytes)).appinfo.authid, 0x2800000000000001n);

  const secMod = await makeFself(velf, { selfType: SCE_SELF_TYPE_SECURITY });
  const pSec = await parseFself(secMod.bytes);
  assert.equal(pSec.header.header_len, SCE_SECURITY_HEADER_LEN);
  assert.equal(pSec.header.sdk_type, 0x40);
  assert.deepEqual(pSec.controlInfos.map((c) => c.type), [4, 6, 7]);
  assert.equal(pSec.elfHeader.e_machine, 0xF00D);

  // 4. ET_SCE_EXEC + empty segment + SharedArrayBuffer input + custom zlib compressor
  const execCase = buildTinyVelf({ eType: ET_SCE_EXEC, emptySeg2: true });
  const sab = new SharedArrayBuffer(execCase.velf.byteLength);
  new Uint8Array(sab).set(execCase.velf);
  const execRes = await makeFself(new Uint8Array(sab), {
    compress: (buf) => zlib.deflateSync(buf, { level: zlib.constants.Z_BEST_COMPRESSION }),
  });
  const pExec = await parseFself(execRes.bytes, { decompress: true });
  assert.equal(pExec.segments[2].data.byteLength, 0);
  const expectedExecNid = await computeModuleNid(execCase.velf);
  assert.equal(new DataView(pExec.segments[0].data.buffer, pExec.segments[0].data.byteOffset).getUint32(0x20 + 0x34, true), expectedExecNid);

  // 5. Error handling
  await assert.rejects(() => makeFself(new Uint8Array(10)), FselfError);
  await assert.rejects(() => makeFself(new Uint8Array(64)), FselfError);
  await assert.rejects(() => parseFself(new Uint8Array(200)), FselfError);

  // 6. Regression tests for FSELF module_nid patching boundary (Finding 4)
  // 6a. ET_SCE_RELEXEC: e_entry offset spills past seg0.p_filesz into seg1 (must NOT overwrite seg1!)
  const spillRel = new Uint8Array(velf);
  new DataView(spillRel.buffer).setUint32(0x18, (0 << 30) | (seg0.length - 0x20), true);
  await assert.rejects(() => makeFself(spillRel), FselfError);

  // 6b. ET_SCE_RELEXEC: e_entry points to a non-PT_LOAD segment (phdr 2 = PT_SCE_RELA)
  const nonLoadRel = new Uint8Array(velf);
  new DataView(nonLoadRel.buffer).setUint32(0x18, (2 << 30) | 0, true);
  await assert.rejects(() => makeFself(nonLoadRel), FselfError);

  // 6c. ET_SCE_RELEXEC: e_entry segment index out of range
  const badSegRel = new Uint8Array(velf);
  new DataView(badSegRel.buffer).setUint32(0x18, (3 << 30) | 0, true);
  await assert.rejects(() => makeFself(badSegRel), FselfError);

  // 6d. ET_SCE_EXEC: p_paddr offset spills past phdr[0].p_filesz into seg1
  const spillExec = new Uint8Array(execCase.velf);
  new DataView(spillExec.buffer).setUint32(0x34 + 12, seg0.length - 0x20, true);
  await assert.rejects(() => makeFself(spillExec), FselfError);

  // 6e. ET_SCE_EXEC: phdr[0] is not PT_LOAD
  const nonLoadExec = new Uint8Array(execCase.velf);
  new DataView(nonLoadExec.buffer).setUint32(0x34 + 0, 0x60000000, true);
  await assert.rejects(() => makeFself(nonLoadExec), FselfError);

  // 7. Regression tests for parseFself strict validation (Finding 7)
  // 7a. 64-bit header field exceeding Number.MAX_SAFE_INTEGER
  const hugeAppOff = new Uint8Array(selfBytes);
  new DataView(hugeAppOff.buffer).setBigUint64(0x38, BigInt(Number.MAX_SAFE_INTEGER) + 1n, true);
  await assert.rejects(() => parseFself(hugeAppOff), FselfError);

  // 7b. Metadata range (controlinfo_offset + controlinfo_size) out of bounds
  const badCinfo = new Uint8Array(selfBytes);
  new DataView(badCinfo.buffer).setBigUint64(0x70, BigInt(selfBytes.byteLength), true);
  await assert.rejects(() => parseFself(badCinfo), FselfError);

  // 7c. Segment payload byte range out of bounds (segment_info[0].length past EOF)
  const badSegLen = new Uint8Array(selfBytes);
  new DataView(badSegLen.buffer).setBigUint64(parsed.header.section_info_offset + 0x08, BigInt(selfBytes.byteLength), true);
  await assert.rejects(() => parseFself(badSegLen), FselfError);

  // 7d. Segment 64-bit offset > MAX_SAFE_INTEGER
  const hugeSegOff = new Uint8Array(selfBytes);
  new DataView(hugeSegOff.buffer).setBigUint64(parsed.header.section_info_offset + 0x00, 0x100000000000000n, true);
  await assert.rejects(() => parseFself(hugeSegOff), FselfError);

  // 7e. Decompressed segment length mismatch (truncated compressed payload)
  const truncComp = new Uint8Array(selfBytes);
  // Increase embedded phdr[1].p_filesz so decompressed bytes are shorter than p_filesz
  new DataView(truncComp.buffer).setUint32(parsed.header.phdr_offset + 0x20 + 16, seg1.length + 16, true);
  await assert.rejects(() => parseFself(truncComp, { decompress: true }), FselfError);

  // 7f. Truncated uncompressed segment (si.length < p_filesz)
  const truncUncomp = new Uint8Array(uncomp.bytes);
  new DataView(truncUncomp.buffer).setBigUint64(pUncomp.header.section_info_offset + 0x20 + 0x08, BigInt(seg1.length - 8), true);
  await assert.rejects(() => parseFself(truncUncomp, { decompress: true }), FselfError);

  // 7g. Oversized / non-32 embedded e_phentsize (e.g. 65535, 40, 16)
  for (const badPhent of [65535, 40, 16, 0]) {
    const badPhEntBuf = new Uint8Array(selfBytes);
    new DataView(badPhEntBuf.buffer).setUint16(parsed.header.elf_offset + 0x2A, badPhent, true);
    await assert.rejects(() => parseFself(badPhEntBuf), FselfError, `expected FselfError for e_phentsize=${badPhent}`);
  }

  // 7h. Out-of-range metadata_offset (0xffffffff, > header_len, and < SCE_header size)
  for (const badMetaOff of [0xffffffff, SCE_HEADER_LEN + 0x10, 0x10]) {
    const badMetaBuf = new Uint8Array(selfBytes);
    new DataView(badMetaBuf.buffer).setUint32(0x0C, badMetaOff, true);
    await assert.rejects(
      () => parseFself(badMetaBuf),
      FselfError,
      `expected FselfError for metadata_offset=0x${badMetaOff.toString(16)}`,
    );
  }

  // 7i. Header sub-table offset outside header_len (e.g. sceversion_offset = header_len)
  const badSceVer = new Uint8Array(selfBytes);
  new DataView(badSceVer.buffer).setBigUint64(0x60, BigInt(SCE_HEADER_LEN), true);
  await assert.rejects(() => parseFself(badSceVer), FselfError);

  // 8. Regression tests for explicit authid precision & validation (Finding 8)
  const hexStrAuth = await makeFself(velf, { authid: '0x2F00000000000005' });
  assert.equal((await parseFself(hexStrAuth.bytes)).appinfo.authid, 0x2F00000000000005n);

  const decStrAuth = await makeFself(velf, { authid: '3386706919782612994' });
  assert.equal((await parseFself(decStrAuth.bytes)).appinfo.authid, AUTHID_SAFE);

  const safeNumAuth = await makeFself(velf, { authid: 42 });
  assert.equal((await parseFself(safeNumAuth.bytes)).appinfo.authid, 42n);

  // Unsafe JS Number (> Number.MAX_SAFE_INTEGER) must be rejected
  await assert.rejects(() => makeFself(velf, { authid: 0x2F00000000000002 }), RangeError);
  await assert.rejects(() => makeFself(velf, { authid: -1 }), RangeError);
  await assert.rejects(() => makeFself(velf, { authid: Number.NaN }), RangeError);
  await assert.rejects(() => makeFself(velf, { authid: 1.5 }), RangeError);
  // Out-of-range BigInts and invalid strings must be rejected
  await assert.rejects(() => makeFself(velf, { authid: -1n }), RangeError);
  await assert.rejects(() => makeFself(velf, { authid: 0x10000000000000000n }), RangeError);
  await assert.rejects(() => makeFself(velf, { authid: '0x10000000000000000' }), RangeError);
  await assert.rejects(() => makeFself(velf, { authid: 'not-a-paid' }), TypeError);
  await assert.rejects(() => makeFself(velf, { authid: '-1' }), TypeError);

  console.log(JSON.stringify({
    ok: true,
    tests: 8,
    selfFilesize: stats.selfFilesize,
    elfFilesize: stats.elfFilesize,
    moduleNid: `0x${stats.moduleNid.toString(16).padStart(8, '0')}`,
  }));
}

const args = process.argv.slice(2);
if (args[0] === '--make') {
  const inPath = resolve(args[1]);
  const outPath = resolve(args[2]);
  const flags = new Set(args.slice(3));
  const opts = {
    compressed: !flags.has('--uncompressed'),
    safe: !flags.has('--unsafe'),
  };
  if (flags.has('--zlib9')) {
    opts.compress = (buf) => zlib.deflateSync(buf, { level: zlib.constants.Z_BEST_COMPRESSION });
  }
  const input = new Uint8Array(await readFile(inPath));
  const { bytes, stats } = await makeFself(input, opts);
  await writeFile(outPath, bytes);
  console.log(JSON.stringify({
    ok: true,
    elfFilesize: stats.elfFilesize,
    selfFilesize: stats.selfFilesize,
    moduleNid: stats.moduleNid,
    authid: `0x${stats.authid.toString(16)}`,
    elfDigestHex: stats.elfDigestHex,
  }));
} else {
  await runSelfTests();
}
