import assert from 'node:assert/strict';
import { test } from 'node:test';
import zlib from 'node:zlib';

import {
  AotArchiveError,
  gunzipBytes,
  sha256Hex,
  unpackTar,
  unpackTarGz,
  verifyArtifactBytes,
} from '../aot_tar.js';
import {
  AotCompileError,
  VITA_CC1_FLAGS,
  VITA_DEFAULT_WRAPS,
  buildVitaEboot,
  buildVitaIncludeArgs,
  buildVitaLinkArgs,
  detectCxxVersion,
  mountReadOnlyTree,
  recommendWorkerCount,
  scheduleTus,
} from '../aot_compile.js';
import { createBrowserCompilePool } from '../aot_pool.js';
import { WasiVfs } from '../wasi_vfs.js';

function makePaxRecord(key, value) {
  const enc = new TextEncoder();
  const body = enc.encode(` ${key}=${value}\n`);
  let len = body.byteLength + 2;
  while (enc.encode(String(len)).byteLength + body.byteLength !== len) {
    len = enc.encode(String(len)).byteLength + body.byteLength;
  }
  const prefix = enc.encode(String(len));
  const out = new Uint8Array(len);
  out.set(prefix, 0);
  out.set(body, prefix.byteLength);
  return out;
}

function concatBytes(...parts) {
  const total = parts.reduce((a, b) => a + b.byteLength, 0);
  const out = new Uint8Array(total);
  let off = 0;
  for (const p of parts) {
    out.set(p, off);
    off += p.byteLength;
  }
  return out;
}

function makeTarHeader(name, size, typeFlag = '0', prefix = '') {
  const hdr = new Uint8Array(512);
  const enc = new TextEncoder();
  const nameBytes = enc.encode(name);
  assert.ok(nameBytes.length <= 100);
  hdr.set(nameBytes, 0);
  hdr.set(enc.encode('0000644\0'), 100);
  hdr.set(enc.encode('0000000\0'), 108);
  hdr.set(enc.encode('0000000\0'), 116);
  hdr.set(enc.encode(size.toString(8).padStart(11, '0') + '\0'), 124);
  hdr.set(enc.encode('00000000000\0'), 136);
  hdr.fill(32, 148, 156);
  hdr[156] = typeFlag.charCodeAt(0);
  hdr.set(enc.encode('ustar\0'), 257);
  hdr.set(enc.encode('00'), 263);
  if (prefix) {
    const pb = enc.encode(prefix);
    assert.ok(pb.length <= 155);
    hdr.set(pb, 345);
  }
  let sum = 0;
  for (let i = 0; i < 512; i++) sum += hdr[i];
  hdr.set(enc.encode(sum.toString(8).padStart(6, '0') + '\0 '), 148);
  return hdr;
}

function makeTar(entries, { eofBlocks = 2, trailingBlock = null } = {}) {
  const chunks = [];
  for (const { name, data = new Uint8Array(0), typeFlag = '0', prefix = '' } of entries) {
    const payload = typeof data === 'string' ? new TextEncoder().encode(data) : data;
    chunks.push(makeTarHeader(name, payload.byteLength, typeFlag, prefix));
    if (payload.byteLength > 0) {
      chunks.push(payload);
      const rem = payload.byteLength % 512;
      if (rem !== 0) chunks.push(new Uint8Array(512 - rem));
    }
  }
  if (eofBlocks > 0) chunks.push(new Uint8Array(512 * eofBlocks));
  if (trailingBlock) chunks.push(trailingBlock);
  return concatBytes(...chunks);
}

test('unpackTar extracts regular files, prefix paths, UTF-8 PAX records, and GNU longnames', () => {
  // Multi-byte UTF-8 comment preceding ASCII path verifies byte-offset PAX parsing (not UTF-16 chars).
  const paxWithUtf8 = concatBytes(
    makePaxRecord('comment', 'héllo-🚀-日本語'),
    makePaxRecord('path', 'deep/pax/long_header_file.h'),
  );
  const tar = makeTar([
    { name: 'inc/', typeFlag: '5' },
    { name: 'hello.h', data: 'int x = 1;\n', prefix: 'inc/dn2cpp' },
    { name: 'PaxHeader', data: paxWithUtf8, typeFlag: 'x' },
    { name: 'ignored.h', data: 'int y = 2;\n' },
    { name: '././@LongLink', data: 'gnu/very/long/path/header.h\0', typeFlag: 'L' },
    { name: 'trunc', data: 'int z = 3;\n' },
  ]);
  const files = unpackTar(tar);
  assert.equal(files.size, 3);
  assert.equal(new TextDecoder().decode(files.get('inc/dn2cpp/hello.h')), 'int x = 1;\n');
  assert.equal(new TextDecoder().decode(files.get('deep/pax/long_header_file.h')), 'int y = 2;\n');
  assert.equal(new TextDecoder().decode(files.get('gnu/very/long/path/header.h')), 'int z = 3;\n');
});

test('unpackTar rejects traversal, symlinks, bad checksums, duplicates, dangling headers, bad EOF, and limits', () => {
  assert.throws(() => unpackTar(makeTar([{ name: '../escape.h', data: 'x' }])), AotArchiveError);
  assert.throws(() => unpackTar(makeTar([{ name: '/abs/file.h', data: 'x' }])), AotArchiveError);
  assert.throws(() => unpackTar(makeTar([{ name: 'link.h', typeFlag: '2' }])), AotArchiveError);
  const bad = makeTar([{ name: 'a.h', data: 'abc' }]);
  bad[10] ^= 0xFF;
  assert.throws(() => unpackTar(bad), AotArchiveError);
  // Duplicate normalized path rejected
  assert.throws(
    () => unpackTar(makeTar([{ name: 'a.h', data: '1' }, { name: './a.h', data: '2' }])),
    AotArchiveError,
  );
  // Directory / file collisions & duplicate directories rejected
  assert.throws(
    () => unpackTar(makeTar([{ name: 'dir/', typeFlag: '5' }, { name: './dir', data: 'x' }])),
    AotArchiveError,
  );
  assert.throws(
    () => unpackTar(makeTar([{ name: 'dir/', typeFlag: '5' }, { name: './dir/', typeFlag: '5' }])),
    AotArchiveError,
  );
  assert.throws(
    () => unpackTar(makeTar([{ name: 'dir', data: 'x' }, { name: 'dir/sub.h', data: 'y' }])),
    AotArchiveError,
  );
  assert.throws(
    () => unpackTar(makeTar([{ name: 'dir/sub.h', data: 'y' }, { name: 'dir', data: 'x' }])),
    AotArchiveError,
  );
  // Dangling PAX header before EOF rejected
  assert.throws(
    () => unpackTar(makeTar([{ name: 'PaxHeader', data: makePaxRecord('path', 'a.h'), typeFlag: 'x' }])),
    AotArchiveError,
  );
  // Missing EOF zero blocks rejected
  assert.throws(
    () => unpackTar(makeTar([{ name: 'a.h', data: '1' }], { eofBlocks: 0 })),
    AotArchiveError,
  );
  // Single zero block rejected
  assert.throws(
    () => unpackTar(makeTar([{ name: 'a.h', data: '1' }], { eofBlocks: 1 })),
    AotArchiveError,
  );
  // Non-zero trailing block after EOF rejected
  const nonZero = new Uint8Array(512);
  nonZero[0] = 1;
  assert.throws(
    () => unpackTar(makeTar([{ name: 'a.h', data: '1' }], { eofBlocks: 2, trailingBlock: nonZero })),
    AotArchiveError,
  );
  // Limits enforced including directory entries
  assert.throws(
    () => unpackTar(makeTar([{ name: 'a.h', data: '123456' }]), { maxTotalBytes: 4 }),
    AotArchiveError,
  );
  assert.throws(
    () => unpackTar(makeTar([{ name: 'dir1/', typeFlag: '5' }, { name: 'a.h', data: '1' }]), { maxFiles: 1 }),
    AotArchiveError,
  );
});

test('verifyArtifactBytes rejects malformed specs and enforces exact size and SHA-256', async () => {
  const tar = makeTar([{ name: 'lib/test.a', data: 'ARCHIVE' }]);
  const gz = new Uint8Array(zlib.gzipSync(tar));
  const sha = await sha256Hex(gz);
  await verifyArtifactBytes(gz, { size: gz.byteLength, sha256: sha }, 'test.tar.gz');
  await assert.rejects(
    verifyArtifactBytes(gz, { size: String(gz.byteLength), sha256: null }, 'test.tar.gz'),
    AotArchiveError,
  );
  await assert.rejects(
    verifyArtifactBytes(gz, { size: gz.byteLength, sha256: 'not-hex' }, 'test.tar.gz'),
    AotArchiveError,
  );
  await assert.rejects(
    verifyArtifactBytes(gz, { size: gz.byteLength + 1, sha256: sha }, 'test.tar.gz'),
    AotArchiveError,
  );
  await assert.rejects(
    verifyArtifactBytes(gz, { size: gz.byteLength, sha256: '0'.repeat(64) }, 'test.tar.gz'),
    AotArchiveError,
  );
});

test('gunzipBytes enforces streaming maxBytes and handles truncated gzip cleanly with default DecompressionStream', async () => {
  const payload = new Uint8Array(128 * 1024);
  payload.fill(0x41);
  const gz = new Uint8Array(zlib.gzipSync(payload));

  // Default DecompressionStream roundtrip
  const out = await gunzipBytes(gz);
  assert.equal(out.byteLength, payload.byteLength);

  // Streaming cap aborts before full archive is buffered (also with small inputChunkBytes)
  await assert.rejects(
    gunzipBytes(gz, null, { maxBytes: 4096, inputChunkBytes: 512 }),
    AotArchiveError,
  );

  // Custom gunzip also respects maxBytes
  await assert.rejects(
    gunzipBytes(gz, (b) => new Uint8Array(zlib.gunzipSync(b)), { maxBytes: 4096 }),
    AotArchiveError,
  );

  // Truncated gzip must reject cleanly without unhandled rejection
  const truncated = gz.subarray(0, gz.byteLength - 1);
  await assert.rejects(gunzipBytes(truncated), AotArchiveError);
  // Give the event loop a tick to confirm no unhandledRejection fires
  await new Promise((r) => setTimeout(r, 20));
});

test('aot_compile helpers validate VFS paths, prevent escapes/collisions, and build exact Vita args', () => {
  assert.ok(VITA_CC1_FLAGS.includes('-mrelocation-model'));
  assert.ok(VITA_CC1_FLAGS.includes('static'));
  assert.ok(VITA_CC1_FLAGS.includes('cortex-a9'));
  assert.ok(VITA_CC1_FLAGS.includes('+neon'));
  assert.ok(VITA_CC1_FLAGS.includes('-femulated-tls'));

  const vfs = new WasiVfs();
  assert.throws(
    () => mountReadOnlyTree(vfs, new Map([['../src/extra.h', new Uint8Array(1)]]), '/sdk'),
    AotCompileError,
  );
  assert.throws(
    () => mountReadOnlyTree(vfs, new Map([['inc/a.h', new Uint8Array(1)], ['a.h', new Uint8Array(2)]]), '/sdk/inc', 'inc/'),
    AotCompileError,
  );
  assert.throws(
    () => scheduleTus(new Map([['a/x.cpp', new Uint8Array(1)], ['b/x.cpp', new Uint8Array(2)]])),
    AotCompileError,
  );

  const headers = new Map([
    ['inc/cxx/15.2.0/vector', new Uint8Array(1)],
    ['inc/vitasdk/stdio.h', new Uint8Array(1)],
  ]);
  const inc = buildVitaIncludeArgs(headers);
  assert.ok(inc.includes('/sdk/inc/cxx/15.2.0'));
  assert.ok(inc.includes('/sdk/inc/cxx/15.2.0/arm-vita-eabi'));
  assert.ok(inc.includes('/sdk/inc/clang'));
  assert.ok(inc.includes('/sdk/inc/vitasdk'));

  const tus = scheduleTus(new Map([
    ['generated_b1.cpp', new Uint8Array(100)],
    ['generated.h', new Uint8Array(99999)],
    ['generated.cpp', new Uint8Array(5000)],
    ['generated_data_0.cpp', new Uint8Array(1000)],
  ]));
  assert.deepEqual(tus.map((t) => t.name), [
    'generated.cpp',
    'generated_data_0.cpp',
    'generated_b1.cpp',
  ]);

  const linkArgs = buildVitaLinkArgs({
    objPaths: ['/obj/a.o', '/obj/b.o'],
    extraGroupLibs: ['/sdk/lib/libradical_physics3d.a'],
  });
  assert.equal(linkArgs[0], 'ld.lld');
  assert.ok(linkArgs.includes('--emit-relocs'));
  assert.ok(linkArgs.includes('--target2=rel'));
  assert.ok(linkArgs.includes('/sdk/lib/radical_engine_prelowered.o'));
  assert.ok(linkArgs.includes('/sdk/lib/libradical_physics3d.a'));
  for (const sym of VITA_DEFAULT_WRAPS) {
    const idx = linkArgs.indexOf(sym);
    assert.ok(idx > 0 && linkArgs[idx - 1] === '--wrap', `missing --wrap ${sym}`);
  }

  assert.equal(recommendWorkerCount({ hardwareConcurrency: 16, deviceMemory: 16 }), 8);
  assert.equal(recommendWorkerCount({ hardwareConcurrency: 16, deviceMemory: 8 }), 4);
  assert.equal(recommendWorkerCount({ hardwareConcurrency: 2, deviceMemory: 16 }), 2);
});

function makeMockWorkerClass(behavior = {}) {
  const stats = { created: 0, terminated: 0, lastInit: null };
  class MockWorker {
    constructor() {
      stats.created++;
      this._listeners = new Map();
    }
    addEventListener(type, fn) {
      if (!this._listeners.has(type)) this._listeners.set(type, new Set());
      this._listeners.get(type).add(fn);
    }
    removeEventListener(type, fn) {
      this._listeners.get(type)?.delete(fn);
    }
    _emit(type, payload) {
      for (const fn of [...(this._listeners.get(type) || [])]) fn(payload);
    }
    postMessage(msg) {
      queueMicrotask(() => {
        if (msg.cmd === 'init') {
          stats.lastInit = msg;
          if (behavior.hangInit) return;
          if (behavior.initMessageError) {
            this._emit('messageerror', {});
            return;
          }
          this._emit('message', { data: { id: msg.id, ok: true } });
        } else if (msg.cmd === 'compile') {
          if (behavior.hangCompile) return;
          if (behavior.compileMessageError) {
            this._emit('messageerror', {});
            return;
          }
          const out = new Uint8Array([msg.source.byteLength & 0xFF, 0x7F]);
          this._emit('message', {
            data: {
              id: msg.id,
              name: msg.name,
              objBuffer: out.buffer,
              durationMs: 3.5,
            },
          });
        }
      });
    }
    terminate() {
      stats.terminated++;
    }
  }
  return { MockWorker, stats };
}

test('createBrowserCompilePool normalizes ArrayBuffer inputs, forwards flags, and handles callback errors/timeouts/abort/messageerror', async () => {
  // 1. Normal run with raw ArrayBuffer inputs (must preserve bytes, never zero-fill)
  const { MockWorker, stats } = makeMockWorkerClass();
  const genHBuf = new Uint8Array([65, 66]).buffer;
  const pchBuf = new Uint8Array([67, 68]).buffer;
  const pool = createBrowserCompilePool({
    llvmModule: {},
    headers: new Map([['inc/cxx/15.2.0/vector', new Uint8Array(1)]]),
    generatedH: genHBuf,
    workerCount: 2,
    WorkerCtor: MockWorker,
  });
  const tus = [
    { name: 'a.cpp', bytes: new Uint8Array(10), size: 10 },
    { name: 'b.cpp', bytes: new Uint8Array(20), size: 20 },
    { name: 'c.cpp', bytes: new Uint8Array(30), size: 30 },
  ];
  const results = await pool.compileAll({
    tus,
    pchBytes: pchBuf,
    extraFlags: ['-DFOO=1'],
    cxxVersion: '15.2.0',
  });
  assert.equal(stats.created, 2);
  assert.equal(stats.terminated, 2);
  assert.deepEqual([...stats.lastInit.generatedH], [65, 66]);
  assert.deepEqual([...stats.lastInit.pchBytes], [67, 68]);
  assert.deepEqual(stats.lastInit.extraFlags, ['-DFOO=1']);
  assert.equal(stats.lastInit.cxxVersion, '15.2.0');
  assert.equal(results.length, 3);

  // 2. Mismatched extraFlags between pool and compileAll rejected
  const poolWithFlags = createBrowserCompilePool({
    llvmModule: {},
    headers: new Map(),
    generatedH: new Uint8Array(4),
    extraFlags: ['-DA=1'],
    workerCount: 1,
    WorkerCtor: MockWorker,
  });
  await assert.rejects(
    poolWithFlags.compileAll({ tus, pchBytes: new Uint8Array(4), extraFlags: ['-DB=2'] }),
    AotCompileError,
  );

  // 3. Throwing onTuDone callback rejects cleanly AND terminates every worker
  const cbCase = makeMockWorkerClass();
  const cbPool = createBrowserCompilePool({
    llvmModule: {},
    headers: new Map(),
    generatedH: new Uint8Array(4),
    workerCount: 2,
    WorkerCtor: cbCase.MockWorker,
  });
  await assert.rejects(
    cbPool.compileAll({
      tus,
      pchBytes: new Uint8Array(4),
      onTuDone: () => { throw new Error('callback exploded'); },
    }),
    /callback exploded/,
  );
  assert.equal(cbCase.stats.terminated, cbCase.stats.created);

  // 4. messageerror rejects cleanly and terminates workers
  const meCase = makeMockWorkerClass({ compileMessageError: true });
  const mePool = createBrowserCompilePool({
    llvmModule: {},
    headers: new Map(),
    generatedH: new Uint8Array(4),
    workerCount: 2,
    WorkerCtor: meCase.MockWorker,
  });
  await assert.rejects(mePool.compileAll({ tus, pchBytes: new Uint8Array(4) }), /messageerror/);
  assert.equal(meCase.stats.terminated, meCase.stats.created);

  // 5. Timeout rejects cleanly and terminates workers
  const toCase = makeMockWorkerClass({ hangCompile: true });
  const toPool = createBrowserCompilePool({
    llvmModule: {},
    headers: new Map(),
    generatedH: new Uint8Array(4),
    workerCount: 2,
    WorkerCtor: toCase.MockWorker,
    compileTimeoutMs: 25,
  });
  await assert.rejects(toPool.compileAll({ tus, pchBytes: new Uint8Array(4) }), /timed out/);
  assert.equal(toCase.stats.terminated, toCase.stats.created);

  // 6. AbortSignal cancels hung compile cleanly and terminates workers
  const abCase = makeMockWorkerClass({ hangCompile: true });
  const abPool = createBrowserCompilePool({
    llvmModule: {},
    headers: new Map(),
    generatedH: new Uint8Array(4),
    workerCount: 2,
    WorkerCtor: abCase.MockWorker,
  });
  const ac = new AbortController();
  setTimeout(() => ac.abort(new Error('user cancelled')), 15);
  await assert.rejects(
    abPool.compileAll({ tus, pchBytes: new Uint8Array(4), signal: ac.signal }),
    /user cancelled/,
  );
  // 7. Invalid workerCount (NaN / 0 / float) rejected immediately instead of hanging
  assert.throws(
    () => createBrowserCompilePool({
      llvmModule: {},
      headers: new Map(),
      generatedH: new Uint8Array(4),
      workerCount: Number.NaN,
      WorkerCtor: MockWorker,
    }),
    AotCompileError,
  );
  assert.throws(
    () => createBrowserCompilePool({
      llvmModule: {},
      headers: new Map(),
      generatedH: new Uint8Array(4),
      workerCount: 0,
      WorkerCtor: MockWorker,
    }),
    AotCompileError,
  );

  // 8. Synchronous init postMessage throw stops worker creation loop and leaks ZERO workers
  let throwCreated = 0;
  let throwTerminated = 0;
  class ThrowingInitWorker {
    constructor() { throwCreated++; }
    addEventListener() {}
    removeEventListener() {}
    postMessage() { throw new Error('DataCloneError: uncloneable'); }
    terminate() { throwTerminated++; }
  }
  const throwPool = createBrowserCompilePool({
    llvmModule: {},
    headers: new Map(),
    generatedH: new Uint8Array(4),
    workerCount: 3,
    WorkerCtor: ThrowingInitWorker,
  });
  await assert.rejects(
    throwPool.compileAll({ tus, pchBytes: new Uint8Array(4) }),
    /DataCloneError/,
  );
  assert.equal(throwCreated, 1);
  assert.equal(throwTerminated, 1);

  // 9. Async rejecting onTuDone fails compileAll cleanly with ZERO unhandledRejection
  const asyncCbCase = makeMockWorkerClass();
  const asyncCbPool = createBrowserCompilePool({
    llvmModule: {},
    headers: new Map(),
    generatedH: new Uint8Array(4),
    workerCount: 2,
    WorkerCtor: asyncCbCase.MockWorker,
  });
  await assert.rejects(
    asyncCbPool.compileAll({
      tus,
      pchBytes: new Uint8Array(4),
      onTuDone: async () => { throw new Error('async callback boom'); },
    }),
    /async callback boom/,
  );
  assert.equal(asyncCbCase.stats.terminated, asyncCbCase.stats.created);
  await new Promise((r) => setTimeout(r, 20));

  // 10. Mismatched generatedH or cxxVersion between pool and compileAll rejected
  const genMismatchPool = createBrowserCompilePool({
    llvmModule: {},
    headers: new Map([['inc/cxx/14.1.0/vector', new Uint8Array(1)]]),
    generatedH: new Uint8Array([1, 2, 3]),
    workerCount: 1,
    WorkerCtor: MockWorker,
  });
  assert.equal(genMismatchPool.resolvedCxxVersion, '14.1.0');
  await assert.rejects(
    genMismatchPool.compileAll({
      tus,
      pchBytes: new Uint8Array(4),
      generatedH: new Uint8Array([9, 9, 9]),
    }),
    /generatedH disagrees/,
  );
  await assert.rejects(
    genMismatchPool.compileAll({
      tus,
      pchBytes: new Uint8Array(4),
      cxxVersion: '15.2.0',
    }),
    /cxxVersion/,
  );
  // null vs non-null cxxVersion disagreement must also be rejected (both in compileAll and buildVitaEboot)
  await assert.rejects(
    genMismatchPool.compileAll({
      tus,
      pchBytes: new Uint8Array(4),
      cxxVersion: null,
    }),
    /cxxVersion/,
  );
  await assert.rejects(
    buildVitaEboot({
      llvmModule: {},
      vitaElfCreateModule: {},
      headers: new Map(),
      sdkFiles: new Map(),
      generatedH: new Uint8Array([1, 2, 3]),
      cppFiles: new Map([['a.cpp', new Uint8Array(1)]]),
      compilePool: genMismatchPool,
    }),
    /cxxVersion/,
  );

  // 11. Pre-aborted signal rejects buildVitaEboot before PCH stage
  const preAborted = new AbortController();
  preAborted.abort(new Error('cancelled before start'));
  await assert.rejects(
    buildVitaEboot({
      llvmModule: {},
      vitaElfCreateModule: {},
      headers: new Map(),
      sdkFiles: new Map(),
      generatedH: new Uint8Array(1),
      cppFiles: new Map([['a.cpp', new Uint8Array(1)]]),
      signal: preAborted.signal,
    }),
    /cancelled before start/,
  );
  assert.equal(detectCxxVersion(new Map([['inc/cxx/15.2.0/vector', new Uint8Array(1)]])), '15.2.0');
});

test('AotCompileError preserves stage, exitCode, and stderr', () => {
  const err = new AotCompileError('boom', { stage: 'link', exitCode: 1, stderr: 'undef foo' });
  assert.equal(err.stage, 'link');
  assert.equal(err.exitCode, 1);
  assert.equal(err.stderr, 'undef foo');
});
