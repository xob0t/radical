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
  buildVitaIncludeArgs,
  buildVitaLinkArgs,
  recommendWorkerCount,
  scheduleTus,
} from '../aot_compile.js';
import { createBrowserCompilePool } from '../aot_pool.js';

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

function makeTar(entries) {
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
  chunks.push(new Uint8Array(1024));
  const total = chunks.reduce((a, c) => a + c.byteLength, 0);
  const out = new Uint8Array(total);
  let off = 0;
  for (const c of chunks) {
    out.set(c, off);
    off += c.byteLength;
  }
  return out;
}

test('unpackTar extracts regular files, prefix paths, PAX paths, and GNU longnames', () => {
  const paxRec = '32 path=deep/pax/long_header_file.h\n';
  const paxBuf = new TextEncoder().encode(`${paxRec.length - 3 + String(paxRec.length).length} path=deep/pax/long_header_file.h\n`);
  const exactPax = (() => {
    const body = ' path=deep/pax/long_header_file.h\n';
    let len = body.length + 2;
    while (String(len).length + body.length !== len) len = String(len).length + body.length;
    return new TextEncoder().encode(`${len}${body}`);
  })();
  const tar = makeTar([
    { name: 'inc/', typeFlag: '5' },
    { name: 'hello.h', data: 'int x = 1;\n', prefix: 'inc/dn2cpp' },
    { name: 'PaxHeader', data: exactPax, typeFlag: 'x' },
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

test('unpackTar rejects path traversal, symlinks, bad checksums, and limits', () => {
  assert.throws(() => unpackTar(makeTar([{ name: '../escape.h', data: 'x' }])), AotArchiveError);
  assert.throws(() => unpackTar(makeTar([{ name: '/abs/file.h', data: 'x' }])), AotArchiveError);
  assert.throws(() => unpackTar(makeTar([{ name: 'link.h', typeFlag: '2' }])), AotArchiveError);
  const bad = makeTar([{ name: 'a.h', data: 'abc' }]);
  bad[10] ^= 0xFF;
  assert.throws(() => unpackTar(bad), AotArchiveError);
  assert.throws(
    () => unpackTar(makeTar([{ name: 'a.h', data: '123456' }]), { maxTotalBytes: 4 }),
    AotArchiveError,
  );
  assert.throws(
    () => unpackTar(makeTar([{ name: 'a.h', data: '1' }, { name: 'b.h', data: '2' }]), { maxFiles: 1 }),
    AotArchiveError,
  );
});

test('verifyArtifactBytes and unpackTarGz enforce exact size and SHA-256', async () => {
  const tar = makeTar([{ name: 'lib/test.a', data: 'ARCHIVE' }]);
  const gz = new Uint8Array(zlib.gzipSync(tar));
  const sha = await sha256Hex(gz);
  await verifyArtifactBytes(gz, { size: gz.byteLength, sha256: sha }, 'test.tar.gz');
  await assert.rejects(
    verifyArtifactBytes(gz, { size: gz.byteLength + 1, sha256: sha }, 'test.tar.gz'),
    AotArchiveError,
  );
  await assert.rejects(
    verifyArtifactBytes(gz, { size: gz.byteLength, sha256: '0'.repeat(64) }, 'test.tar.gz'),
    AotArchiveError,
  );
  const raw = await gunzipBytes(gz, (b) => new Uint8Array(zlib.gunzipSync(b)));
  assert.deepEqual(raw, tar);
  const map = await unpackTarGz(gz, {
    spec: { size: gz.byteLength, sha256: sha },
    gunzip: (b) => new Uint8Array(zlib.gunzipSync(b)),
  });
  assert.equal(new TextDecoder().decode(map.get('lib/test.a')), 'ARCHIVE');
});

test('aot_compile helpers produce exact Vita flags, includes, TU order, and link args', () => {
  assert.ok(VITA_CC1_FLAGS.includes('-mrelocation-model'));
  assert.ok(VITA_CC1_FLAGS.includes('static'));
  assert.ok(VITA_CC1_FLAGS.includes('cortex-a9'));
  assert.ok(VITA_CC1_FLAGS.includes('+neon'));
  assert.ok(VITA_CC1_FLAGS.includes('-femulated-tls'));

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

test('createBrowserCompilePool steals work across mock workers and terminates cleanly', async () => {
  let created = 0;
  let terminated = 0;

  class MockWorker {
    constructor() {
      created++;
      this._listeners = new Map();
    }
    addEventListener(type, fn) {
      if (!this._listeners.has(type)) this._listeners.set(type, new Set());
      this._listeners.get(type).add(fn);
    }
    removeEventListener(type, fn) {
      this._listeners.get(type)?.delete(fn);
    }
    _emit(type, data) {
      for (const fn of [...(this._listeners.get(type) || [])]) fn({ data });
    }
    postMessage(msg) {
      queueMicrotask(() => {
        if (msg.cmd === 'init') {
          this._emit('message', { id: msg.id, ok: true });
        } else if (msg.cmd === 'compile') {
          const out = new Uint8Array([msg.source.byteLength & 0xFF, 0x7F]);
          this._emit('message', {
            id: msg.id,
            name: msg.name,
            objBuffer: out.buffer,
            durationMs: 3.5,
          });
        }
      });
    }
    terminate() {
      terminated++;
    }
  }

  const pool = createBrowserCompilePool({
    llvmModule: {},
    headers: new Map(),
    generatedH: new Uint8Array(4),
    workerCount: 3,
    WorkerCtor: MockWorker,
  });
  const tus = [
    { name: 'a.cpp', bytes: new Uint8Array(10), size: 10 },
    { name: 'b.cpp', bytes: new Uint8Array(20), size: 20 },
    { name: 'c.cpp', bytes: new Uint8Array(30), size: 30 },
    { name: 'd.cpp', bytes: new Uint8Array(40), size: 40 },
    { name: 'e.cpp', bytes: new Uint8Array(50), size: 50 },
  ];
  const seen = [];
  const results = await pool.compileAll({
    tus,
    pchBytes: new Uint8Array(8),
    onTuDone: (done, total, name) => seen.push([done, total, name]),
  });
  assert.equal(created, 3);
  assert.equal(terminated, 3);
  assert.equal(results.length, 5);
  assert.equal(seen.length, 5);
  assert.deepEqual(results.map((r) => r.name), ['a.cpp', 'b.cpp', 'c.cpp', 'd.cpp', 'e.cpp']);
  assert.equal(results[2].objBytes[0], 30);
});

test('AotCompileError preserves stage, exitCode, and stderr', () => {
  const err = new AotCompileError('boom', { stage: 'link', exitCode: 1, stderr: 'undef foo' });
  assert.equal(err.stage, 'link');
  assert.equal(err.exitCode, 1);
  assert.equal(err.stderr, 'undef foo');
});
