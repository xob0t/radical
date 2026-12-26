// Unit tests and large-write benchmark for tools/web-builder/wasi_vfs.js.
// Run: node tools/web-builder/tests/wasi_vfs_test.mjs
import assert from 'node:assert/strict';
import { dirname, join } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const mod = await import(pathToFileURL(join(here, '..', 'wasi_vfs.js')).href);

const {
  WasiVfs,
  WasiExit,
  WASI_ERRNO,
  WASI_FILETYPE,
  WASI_OFLAGS,
  WASI_FDFLAGS,
  WASI_LOOKUPFLAGS,
  WASI_WHENCE,
  WASI_RIGHTS,
  normalizePath,
} = mod;

const enc = new TextEncoder();
const dec = new TextDecoder();

// Helper to drive WASI syscalls directly against a WebAssembly.Memory scratch area.
function makeHarness(options = {}) {
  const memory = new WebAssembly.Memory({ initial: 4 }); // 256 KiB
  const vfs = new WasiVfs({ ...options, memory });
  const api = vfs.getImports().wasi_snapshot_preview1;
  let bump = 1024;

  function resetBump() {
    bump = 1024;
  }

  function alloc(n) {
    const ptr = (bump + 7) & ~7;
    bump = ptr + n;
    return ptr;
  }

  function writeStr(s) {
    const bytes = enc.encode(s);
    const ptr = alloc(bytes.byteLength);
    new Uint8Array(memory.buffer, ptr, bytes.byteLength).set(bytes);
    return [ptr, bytes.byteLength];
  }

  function u32(ptr) {
    return new DataView(memory.buffer).getUint32(ptr, true);
  }

  function u64(ptr) {
    return new DataView(memory.buffer).getBigUint64(ptr, true);
  }

  function openPath(dirfd, path, {
    dirflags = WASI_LOOKUPFLAGS.SYMLINK_FOLLOW,
    oflags = 0,
    rightsBase = (1n << 29n) - 1n,
    rightsInheriting = (1n << 29n) - 1n,
    fdflags = 0,
  } = {}) {
    const [pPtr, pLen] = writeStr(path);
    const outPtr = alloc(4);
    const err = api.path_open(dirfd, dirflags, pPtr, pLen, oflags, rightsBase, rightsInheriting, fdflags, outPtr);
    return { err, fd: err === 0 ? u32(outPtr) : -1 };
  }

  function writeFd(fd, bytes) {
    const dataPtr = alloc(bytes.byteLength);
    new Uint8Array(memory.buffer, dataPtr, bytes.byteLength).set(bytes);
    const iovPtr = alloc(8);
    const dv = new DataView(memory.buffer);
    dv.setUint32(iovPtr, dataPtr, true);
    dv.setUint32(iovPtr + 4, bytes.byteLength, true);
    const nwPtr = alloc(4);
    const err = api.fd_write(fd, iovPtr, 1, nwPtr);
    return { err, nwritten: u32(nwPtr) };
  }

  function readFd(fd, maxLen) {
    const dataPtr = alloc(maxLen);
    const iovPtr = alloc(8);
    const dv = new DataView(memory.buffer);
    dv.setUint32(iovPtr, dataPtr, true);
    dv.setUint32(iovPtr + 4, maxLen, true);
    const nrPtr = alloc(4);
    const err = api.fd_read(fd, iovPtr, 1, nrPtr);
    const nread = u32(nrPtr);
    const data = new Uint8Array(memory.buffer, dataPtr, nread).slice();
    return { err, nread, data };
  }

  return { memory, vfs, api, alloc, resetBump, writeStr, u32, u64, openPath, writeFd, readFd };
}

function testNormalizePath() {
  assert.equal(normalizePath('/work/src/../dn2cpp_isa_common.h'), '/work/dn2cpp_isa_common.h');
  assert.equal(normalizePath('/a/./b//c/../../d.h'), '/a/d.h');
  assert.equal(normalizePath('include/sub/../common.h', { sandboxRoot: true }), 'include/common.h');
  assert.equal(normalizePath('../escape.h', { sandboxRoot: true }), null);
  assert.equal(normalizePath('a/../../escape.h', { sandboxRoot: true }), null);
  assert.equal(normalizePath('/'), '/');
  assert.equal(normalizePath('/a/b/'), '/a/b/');
}

function testTraversalAndPreopenSandbox() {
  const h = makeHarness({ preopens: { '/': '/', '/sandbox': '/work/sub' } });
  h.vfs.addFile('/work/dn2cpp_isa_common.h', '#pragma once\n// common\n');
  h.vfs.addFile('/work/sub/unit.cpp', '#include "../dn2cpp_isa_common.h"\n');
  h.vfs.addFile('/sysroot/usr/include/arm-vita-eabi/stdio.h', 'int printf(const char*, ...);\n');

  // From root preopen (fd 3), traverse '..' and '.' cleanly
  const r1 = h.openPath(3, 'work/sub/../dn2cpp_isa_common.h', { rightsBase: WASI_RIGHTS.FD_READ });
  assert.equal(r1.err, WASI_ERRNO.SUCCESS);
  const rd1 = h.readFd(r1.fd, 64);
  assert.equal(rd1.err, WASI_ERRNO.SUCCESS);
  assert.equal(dec.decode(rd1.data), '#pragma once\n// common\n');
  assert.equal(h.api.fd_close(r1.fd), WASI_ERRNO.SUCCESS);

  // Multi-level nested sysroot include with redundant slashes & dots
  const r2 = h.openPath(3, '/sysroot/usr//include/./arm-vita-eabi/../arm-vita-eabi/stdio.h', {
    rightsBase: WASI_RIGHTS.FD_READ,
  });
  assert.equal(r2.err, WASI_ERRNO.SUCCESS);
  assert.equal(dec.decode(h.readFd(r2.fd, 64).data), 'int printf(const char*, ...);\n');
  h.api.fd_close(r2.fd);

  // Trailing slash on a regular file must fail with ENOTDIR
  const r3 = h.openPath(3, 'work/dn2cpp_isa_common.h/', { rightsBase: WASI_RIGHTS.FD_READ });
  assert.equal(r3.err, WASI_ERRNO.NOTDIR);

  // Non-existent intermediate directory followed by '..' must fail with ENOENT
  const r4 = h.openPath(3, 'work/does_not_exist/../dn2cpp_isa_common.h', { rightsBase: WASI_RIGHTS.FD_READ });
  assert.equal(r4.err, WASI_ERRNO.NOENT);

  // Subdirectory preopen (fd 4 = /sandbox -> /work/sub) must block '..' escape with ENOTCAPABLE
  const r5 = h.openPath(4, '../dn2cpp_isa_common.h', { rightsBase: WASI_RIGHTS.FD_READ });
  assert.equal(r5.err, WASI_ERRNO.NOTCAPABLE);
  const r6 = h.openPath(4, './unit.cpp', { rightsBase: WASI_RIGHTS.FD_READ });
  assert.equal(r6.err, WASI_ERRNO.SUCCESS);
  h.api.fd_close(r6.fd);
}

function testO1LargeWritePerformance() {
  // Simulate clang.wasm emitting a 16 MiB .pch in 4 KiB chunks (4096 fd_write calls).
  // With O(N^2) realloc-on-write this copies ~32 GiB and takes tens of seconds;
  // with exponential capacity doubling it copies <= 32 MiB and finishes in a few ms.
  const h = makeHarness();
  const { err, fd } = h.openPath(3, 'out.pch', {
    oflags: WASI_OFLAGS.CREAT | WASI_OFLAGS.TRUNC,
    rightsBase: WASI_RIGHTS.FD_WRITE | WASI_RIGHTS.FD_READ | WASI_RIGHTS.FD_SEEK | WASI_RIGHTS.FD_TELL,
  });
  assert.equal(err, WASI_ERRNO.SUCCESS);

  const CHUNK = 4096;
  const TOTAL_BYTES = 16 * 1024 * 1024;
  const ITERS = TOTAL_BYTES / CHUNK;

  // Reuse a fixed scratch buffer in WASM memory
  const bufPtr = h.alloc(CHUNK);
  const iovPtr = h.alloc(8);
  const nwPtr = h.alloc(4);
  const dv = new DataView(h.memory.buffer);
  dv.setUint32(iovPtr, bufPtr, true);
  dv.setUint32(iovPtr + 4, CHUNK, true);
  const chunkView = new Uint8Array(h.memory.buffer, bufPtr, CHUNK);

  const t0 = performance.now();
  for (let i = 0; i < ITERS; i++) {
    chunkView[0] = i & 0xFF;
    chunkView[1] = (i >>> 8) & 0xFF;
    chunkView[CHUNK - 1] = (i ^ 0xA5) & 0xFF;
    const werr = h.api.fd_write(fd, iovPtr, 1, nwPtr);
    if (werr !== 0) assert.fail(`fd_write failed with ${werr}`);
  }
  const elapsedMs = performance.now() - t0;

  // Verify tell, file size, power-of-two capacity, and spot-check bytes
  const tellPtr = h.alloc(8);
  assert.equal(h.api.fd_tell(fd, tellPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(tellPtr), BigInt(TOTAL_BYTES));
  h.api.fd_close(fd);

  const node = h.vfs.stat('/out.pch');
  assert.equal(node.size, TOTAL_BYTES);
  assert.equal(node.capacity, TOTAL_BYTES); // exact power of 2
  const out = h.vfs.readFile('/out.pch');
  assert.equal(out.byteLength, TOTAL_BYTES);
  for (const idx of [0, 1, 17, 1023, 2048, ITERS - 1]) {
    const base = idx * CHUNK;
    assert.equal(out[base], idx & 0xFF);
    assert.equal(out[base + 1], (idx >>> 8) & 0xFF);
    assert.equal(out[base + CHUNK - 1], (idx ^ 0xA5) & 0xFF);
  }
  // Must complete well under 2 seconds even on slow CI runners (typically <30 ms)
  assert.ok(elapsedMs < 2000, `16 MiB chunked write took ${elapsedMs.toFixed(1)} ms (expected O(1)-amortized)`);
  return { totalMiB: TOTAL_BYTES / (1 << 20), elapsedMs: Number(elapsedMs.toFixed(2)), mibPerSec: Number(((TOTAL_BYTES / (1 << 20)) / Math.max(elapsedMs / 1000, 1e-6)).toFixed(1)) };
}

function testZeroCopySharedArrayBufferReadOnly() {
  const h = makeHarness();
  const sab = new SharedArrayBuffer(65536);
  const sabView = new Uint8Array(sab);
  for (let i = 0; i < sabView.length; i++) sabView[i] = (i * 31 + 17) & 0xFF;

  const node = h.vfs.addReadOnlyFile('/sdk/radical_engine_prelowered.o', sab);
  // Zero-copy check: VFS node points directly at the caller's SharedArrayBuffer!
  assert.strictEqual(node.buf.buffer, sab);
  assert.equal(node.readOnly, true);

  // Opening for write or truncate must fail with EACCES
  assert.equal(
    h.openPath(3, 'sdk/radical_engine_prelowered.o', { rightsBase: WASI_RIGHTS.FD_WRITE }).err,
    WASI_ERRNO.ACCES,
  );
  assert.equal(
    h.openPath(3, 'sdk/radical_engine_prelowered.o', { oflags: WASI_OFLAGS.TRUNC, rightsBase: WASI_RIGHTS.FD_READ }).err,
    WASI_ERRNO.ACCES,
  );

  // Opening for read works and returns exact bytes via fd_read & fd_pread
  const { err, fd } = h.openPath(3, 'sdk/radical_engine_prelowered.o', {
    rightsBase: WASI_RIGHTS.FD_READ | WASI_RIGHTS.FD_SEEK | WASI_RIGHTS.FD_FILESTAT_GET,
  });
  assert.equal(err, WASI_ERRNO.SUCCESS);

  // Writing or truncating the opened RO fd must fail with EACCES
  assert.equal(h.writeFd(fd, new Uint8Array([1, 2, 3])).err, WASI_ERRNO.ACCES);
  assert.equal(h.api.fd_filestat_set_size(fd, 0n), WASI_ERRNO.ACCES);

  // fd_pread at offset 12345
  const preadBuf = h.alloc(256);
  const iovPtr = h.alloc(8);
  const nrPtr = h.alloc(4);
  new DataView(h.memory.buffer).setUint32(iovPtr, preadBuf, true);
  new DataView(h.memory.buffer).setUint32(iovPtr + 4, 256, true);
  assert.equal(h.api.fd_pread(fd, iovPtr, 1, 12345n, nrPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u32(nrPtr), 256);
  assert.deepEqual(new Uint8Array(h.memory.buffer, preadBuf, 256), sabView.subarray(12345, 12345 + 256));

  // Confirm SharedArrayBuffer was never modified
  assert.equal(sabView[0], 17);
  h.api.fd_close(fd);
}

function testFdAndPathOperations() {
  const h = makeHarness({ args: ['clang', '-O2', 'foo.cpp'], env: { PATH: '/bin', TMPDIR: '/tmp' }, stdin: 'input-line\n' });

  // args_sizes_get / args_get
  const argcPtr = h.alloc(4);
  const argvBufSzPtr = h.alloc(4);
  assert.equal(h.api.args_sizes_get(argcPtr, argvBufSzPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u32(argcPtr), 3);
  const argvPtr = h.alloc(12);
  const argvBufPtr = h.alloc(h.u32(argvBufSzPtr));
  assert.equal(h.api.args_get(argvPtr, argvBufPtr), WASI_ERRNO.SUCCESS);
  const arg0Ptr = h.u32(argvPtr);
  assert.equal(dec.decode(new Uint8Array(h.memory.buffer, arg0Ptr, 5)), 'clang');

  // environ_sizes_get / environ_get
  const envCntPtr = h.alloc(4);
  const envSzPtr = h.alloc(4);
  assert.equal(h.api.environ_sizes_get(envCntPtr, envSzPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u32(envCntPtr), 2);

  // stdin / stdout / stderr
  assert.equal(dec.decode(h.readFd(0, 32).data), 'input-line\n');
  h.writeFd(1, enc.encode('hello stdout'));
  h.writeFd(2, enc.encode('hello stderr'));
  assert.equal(h.vfs.getStdoutText(), 'hello stdout');
  assert.equal(h.vfs.getStderrText(), 'hello stderr');

  // fd_prestat_get / fd_prestat_dir_name
  const psPtr = h.alloc(8);
  assert.equal(h.api.fd_prestat_get(3, psPtr), WASI_ERRNO.SUCCESS);
  assert.equal(new DataView(h.memory.buffer).getUint8(psPtr), 0);
  const psLen = h.u32(psPtr + 4);
  assert.equal(psLen, 1);
  const psNamePtr = h.alloc(psLen);
  assert.equal(h.api.fd_prestat_dir_name(3, psNamePtr, psLen), WASI_ERRNO.SUCCESS);
  assert.equal(dec.decode(new Uint8Array(h.memory.buffer, psNamePtr, psLen)), '/');
  assert.equal(h.api.fd_prestat_get(99, psPtr), WASI_ERRNO.BADF);

  // path_create_directory + path_open + fd_write + fd_seek + fd_tell + fd_fdstat_get + fd_filestat_get
  const [dirPtr, dirLen] = h.writeStr('tmp');
  assert.equal(h.api.path_create_directory(3, dirPtr, dirLen), WASI_ERRNO.SUCCESS);
  assert.equal(h.api.path_create_directory(3, dirPtr, dirLen), WASI_ERRNO.EXIST);

  const f1 = h.openPath(3, 'tmp/data.bin', { oflags: WASI_OFLAGS.CREAT | WASI_OFLAGS.EXCL });
  assert.equal(f1.err, WASI_ERRNO.SUCCESS);
  assert.equal(h.openPath(3, 'tmp/data.bin', { oflags: WASI_OFLAGS.CREAT | WASI_OFLAGS.EXCL }).err, WASI_ERRNO.EXIST);

  assert.equal(h.writeFd(f1.fd, enc.encode('0123456789')).nwritten, 10);

  // fd_seek SET / CUR / END + invalid negative seek
  const offPtr = h.alloc(8);
  assert.equal(h.api.fd_seek(f1.fd, -4n, WASI_WHENCE.END, offPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(offPtr), 6n);
  assert.equal(h.api.fd_seek(f1.fd, -100n, WASI_WHENCE.CUR, offPtr), WASI_ERRNO.INVAL);
  assert.equal(dec.decode(h.readFd(f1.fd, 10).data), '6789');

  // fd_fdstat_set_flags APPEND
  assert.equal(h.api.fd_fdstat_set_flags(f1.fd, WASI_FDFLAGS.APPEND), WASI_ERRNO.SUCCESS);
  const fdstatPtr = h.alloc(24);
  assert.equal(h.api.fd_fdstat_get(f1.fd, fdstatPtr), WASI_ERRNO.SUCCESS);
  assert.equal(new DataView(h.memory.buffer).getUint8(fdstatPtr), WASI_FILETYPE.REGULAR_FILE);
  assert.equal(new DataView(h.memory.buffer).getUint16(fdstatPtr + 2, true), WASI_FDFLAGS.APPEND);
  assert.equal(h.api.fd_seek(f1.fd, 0n, WASI_WHENCE.SET, offPtr), WASI_ERRNO.SUCCESS);
  h.writeFd(f1.fd, enc.encode('AB')); // APPEND writes at end despite pos=0
  assert.equal(dec.decode(h.vfs.readFile('/tmp/data.bin')), '0123456789AB');

  // fd_filestat_get + fd_filestat_set_size (truncate & sparse extend)
  const fsPtr = h.alloc(64);
  assert.equal(h.api.fd_filestat_get(f1.fd, fsPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(fsPtr + 32), 12n);
  assert.equal(h.api.fd_filestat_set_size(f1.fd, 4n), WASI_ERRNO.SUCCESS);
  assert.equal(dec.decode(h.vfs.readFile('/tmp/data.bin')), '0123');
  assert.equal(h.api.fd_filestat_set_size(f1.fd, 6n), WASI_ERRNO.SUCCESS);
  assert.deepEqual(h.vfs.readFile('/tmp/data.bin'), new Uint8Array([0x30, 0x31, 0x32, 0x33, 0, 0]));
  h.api.fd_close(f1.fd);

  // path_filestat_get
  const [pPtr, pLen] = h.writeStr('tmp/data.bin');
  assert.equal(h.api.path_filestat_get(3, 0, pPtr, pLen, fsPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(fsPtr + 32), 6n);

  // fd_readdir including small-buffer truncation & pagination
  h.vfs.addFile('/tmp/alpha.h', 'a');
  h.vfs.addFile('/tmp/beta.h', 'b');
  h.vfs.addFile('/tmp/gamma_long_name.h', 'g');
  const dOpen = h.openPath(3, 'tmp', { oflags: WASI_OFLAGS.DIRECTORY });
  assert.equal(dOpen.err, WASI_ERRNO.SUCCESS);

  const foundNames = [];
  let cookie = 0n;
  // Must exceed the largest single entry (24 + 'gamma_long_name.h'.length = 41) while still forcing
  // multi-call pagination and partial-entry truncation across entries.
  const rdBufLen = 48;
  const rdBufPtr = h.alloc(rdBufLen);
  const usedPtr = h.alloc(4);
  for (let rounds = 0; rounds < 64; rounds++) {
    assert.equal(h.api.fd_readdir(dOpen.fd, rdBufPtr, rdBufLen, cookie, usedPtr), WASI_ERRNO.SUCCESS);
    const used = h.u32(usedPtr);
    if (used === 0) break;
    let pos = 0;
    const dv = new DataView(h.memory.buffer);
    while (pos + 24 <= used) {
      const dNext = dv.getBigUint64(rdBufPtr + pos, true);
      const namlen = dv.getUint32(rdBufPtr + pos + 16, true);
      if (pos + 24 + namlen > used) break; // truncated final entry -> retry from last complete cookie
      const name = dec.decode(new Uint8Array(h.memory.buffer, rdBufPtr + pos + 24, namlen));
      foundNames.push(name);
      cookie = dNext;
      pos += 24 + namlen;
    }
    if (used < rdBufLen) break;
    assert.ok(pos > 0, 'fd_readdir made no forward progress');
  }
  assert.deepEqual(foundNames.sort(), ['.', '..', 'alpha.h', 'beta.h', 'data.bin', 'gamma_long_name.h']);
  h.api.fd_close(dOpen.fd);

  // path_remove_directory on non-empty dir -> ENOTEMPTY
  assert.equal(h.api.path_remove_directory(3, dirPtr, dirLen), WASI_ERRNO.NOTEMPTY);

  // path_rename + path_unlink_file
  const [oldP, oldL] = h.writeStr('tmp/alpha.h');
  const [newP, newL] = h.writeStr('tmp/alpha_renamed.h');
  assert.equal(h.api.path_rename(3, oldP, oldL, 3, newP, newL), WASI_ERRNO.SUCCESS);
  assert.equal(h.vfs.stat('/tmp/alpha.h'), null);
  assert.equal(dec.decode(h.vfs.readFile('/tmp/alpha_renamed.h')), 'a');

  assert.equal(h.api.path_unlink_file(3, newP, newL), WASI_ERRNO.SUCCESS);
  assert.equal(h.vfs.stat('/tmp/alpha_renamed.h'), null);
  assert.equal(h.api.path_unlink_file(3, dirPtr, dirLen), WASI_ERRNO.ISDIR);
}

function testSymlinksAndErrors() {
  const h = makeHarness();
  h.vfs.addFile('/inc/real/header.h', '#define OK 1\n');
  h.vfs.addSymlink('/inc/link_dir', 'real');
  h.vfs.addSymlink('/inc/abs_link.h', '/inc/real/header.h');
  h.vfs.addSymlink('/inc/loop_a', 'loop_b');
  h.vfs.addSymlink('/inc/loop_b', 'loop_a');

  // Relative symlink dir + '..' traversal through symlink
  const r1 = h.openPath(3, 'inc/link_dir/header.h', { rightsBase: WASI_RIGHTS.FD_READ });
  assert.equal(r1.err, WASI_ERRNO.SUCCESS);
  assert.equal(dec.decode(h.readFd(r1.fd, 32).data), '#define OK 1\n');
  h.api.fd_close(r1.fd);

  // Absolute symlink target
  const r2 = h.openPath(3, 'inc/abs_link.h', { rightsBase: WASI_RIGHTS.FD_READ });
  assert.equal(r2.err, WASI_ERRNO.SUCCESS);
  assert.equal(dec.decode(h.readFd(r2.fd, 32).data), '#define OK 1\n');
  h.api.fd_close(r2.fd);

  // path_filestat_get without SYMLINK_FOLLOW reports SYMBOLIC_LINK; with SYMLINK_FOLLOW reports REGULAR_FILE
  const [lp, ll] = h.writeStr('inc/abs_link.h');
  const stPtr = h.alloc(64);
  assert.equal(h.api.path_filestat_get(3, 0, lp, ll, stPtr), WASI_ERRNO.SUCCESS);
  assert.equal(new DataView(h.memory.buffer).getUint8(stPtr + 16), WASI_FILETYPE.SYMBOLIC_LINK);
  assert.equal(h.api.path_filestat_get(3, WASI_LOOKUPFLAGS.SYMLINK_FOLLOW, lp, ll, stPtr), WASI_ERRNO.SUCCESS);
  assert.equal(new DataView(h.memory.buffer).getUint8(stPtr + 16), WASI_FILETYPE.REGULAR_FILE);

  // path_readlink
  const rlBuf = h.alloc(64);
  const rlUsed = h.alloc(4);
  assert.equal(h.api.path_readlink(3, lp, ll, rlBuf, 64, rlUsed), WASI_ERRNO.SUCCESS);
  assert.equal(dec.decode(new Uint8Array(h.memory.buffer, rlBuf, h.u32(rlUsed))), '/inc/real/header.h');

  // Symlink loop -> ELOOP
  assert.equal(h.openPath(3, 'inc/loop_a', { rightsBase: WASI_RIGHTS.FD_READ }).err, WASI_ERRNO.LOOP);

  // path_symlink via WASI syscall
  const [tP, tL] = h.writeStr('../real/header.h');
  const [nP, nL] = h.writeStr('inc/sub/sym.h');
  h.vfs.mkdirp('/inc/sub');
  assert.equal(h.api.path_symlink(tP, tL, 3, nP, nL), WASI_ERRNO.SUCCESS);
  const r3 = h.openPath(3, 'inc/sub/sym.h', { rightsBase: WASI_RIGHTS.FD_READ });
  assert.equal(r3.err, WASI_ERRNO.SUCCESS);
  assert.equal(dec.decode(h.readFd(r3.fd, 32).data), '#define OK 1\n');
  h.api.fd_close(r3.fd);

  // proc_exit throws WasiExit
  assert.throws(() => h.api.proc_exit(42), (e) => e instanceof WasiExit && e.exitCode === 42);

  // memory.grow() invalidation safety
  h.memory.grow(2);
  const randPtr = h.alloc(32);
  assert.equal(h.api.random_get(randPtr, 32), WASI_ERRNO.SUCCESS);
  const clkPtr = h.alloc(8);
  assert.equal(h.api.clock_time_get(0, 0n, clkPtr), WASI_ERRNO.SUCCESS);
  assert.ok(h.u64(clkPtr) > 0n);
}

testNormalizePath();
testTraversalAndPreopenSandbox();
const bench = testO1LargeWritePerformance();
testZeroCopySharedArrayBufferReadOnly();
testFdAndPathOperations();
testSymlinksAndErrors();

console.log(JSON.stringify({ ok: true, tests: 6, writeBench: bench }));
