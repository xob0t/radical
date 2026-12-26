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
  WASI_EVENTTYPE,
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

  // Writing or truncating the opened RO fd must fail with ENOTCAPABLE (lacks write/set_size rights)
  assert.equal(h.writeFd(fd, new Uint8Array([1, 2, 3])).err, WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_filestat_set_size(fd, 0n), WASI_ERRNO.NOTCAPABLE);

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

function testRightsEnforcement() {
  // Regression test for Finding 1: every fd_* and path_* op enforces rightsBase & rightsInheriting -> NOTCAPABLE.
  const h = makeHarness();
  h.vfs.addFile('/rtest/file.txt', 'hello');
  h.vfs.addFile('/rtest/other.txt', 'world');
  h.vfs.mkdirp('/rtest/empty');
  h.vfs.addSymlink('/rtest/sym', 'file.txt');

  // 1a. FD_READ-only file descriptor cannot allocate, advise, sync, truncate, set_times, write, pwrite, pread, seek, tell, etc.
  const ro = h.openPath(3, 'rtest/file.txt', { rightsBase: WASI_RIGHTS.FD_READ });
  assert.equal(ro.err, WASI_ERRNO.SUCCESS);
  const out8 = h.alloc(8);
  const out64 = h.alloc(64);
  const iov = h.alloc(8);
  const buf = h.alloc(8);
  const nw = h.alloc(4);
  new DataView(h.memory.buffer).setUint32(iov, buf, true);
  new DataView(h.memory.buffer).setUint32(iov + 4, 4, true);

  assert.equal(h.api.fd_allocate(ro.fd, 0n, 4096n), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.vfs.stat('/rtest/file.txt').size, 5, 'fd_allocate mutated file without FD_ALLOCATE');
  assert.equal(h.api.fd_advise(ro.fd, 0n, 5n, 0), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_datasync(ro.fd), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_sync(ro.fd), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_fdstat_set_flags(ro.fd, WASI_FDFLAGS.APPEND), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_filestat_get(ro.fd, out64), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_filestat_set_size(ro.fd, 1n), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_filestat_set_times(ro.fd, 0n, 0n, 2), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_write(ro.fd, iov, 1, nw), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_pwrite(ro.fd, iov, 1, 0n, nw), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_pread(ro.fd, iov, 1, 0n, nw), WASI_ERRNO.NOTCAPABLE); // lacks FD_SEEK
  assert.equal(h.api.fd_seek(ro.fd, 1n, WASI_WHENCE.SET, out8), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_tell(ro.fd, out8), WASI_ERRNO.NOTCAPABLE);
  // fd_read succeeds because FD_READ is present
  assert.equal(h.api.fd_read(ro.fd, iov, 1, nw), WASI_ERRNO.SUCCESS);
  assert.equal(h.u32(nw), 4);
  h.api.fd_close(ro.fd);

  // 1b. FD_WRITE-only file descriptor cannot read
  const wo = h.openPath(3, 'rtest/file.txt', { rightsBase: WASI_RIGHTS.FD_WRITE });
  assert.equal(wo.err, WASI_ERRNO.SUCCESS);
  assert.equal(h.api.fd_read(wo.fd, iov, 1, nw), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.fd_pwrite(wo.fd, iov, 1, 0n, nw), WASI_ERRNO.NOTCAPABLE); // lacks FD_SEEK
  h.api.fd_close(wo.fd);

  // 1c. Directory fd with rights dropped via fd_fdstat_set_rights
  const dirOpen = h.openPath(3, 'rtest', { oflags: WASI_OFLAGS.DIRECTORY });
  assert.equal(dirOpen.err, WASI_ERRNO.SUCCESS);
  // Drop all base rights and restrict inheriting rights to FD_READ only
  assert.equal(h.api.fd_fdstat_set_rights(dirOpen.fd, 0n, WASI_RIGHTS.FD_READ), WASI_ERRNO.SUCCESS);
  const [pFile, lFile] = h.writeStr('file.txt');
  const [pNew, lNew] = h.writeStr('newfile.txt');
  const [pNewDir, lNewDir] = h.writeStr('newdir');
  const [pEmpty, lEmpty] = h.writeStr('empty');
  const [pSym, lSym] = h.writeStr('sym');
  const [pLink, lLink] = h.writeStr('hardlink');
  const [pNewSym, lNewSym] = h.writeStr('newsym');
  const fdOut = h.alloc(4);
  const rdBuf = h.alloc(64);
  const rdUsed = h.alloc(4);

  assert.equal(h.api.fd_readdir(dirOpen.fd, rdBuf, 64, 0n, rdUsed), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.path_open(dirOpen.fd, 0, pFile, lFile, 0, WASI_RIGHTS.FD_READ, 0n, 0, fdOut), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.path_create_directory(dirOpen.fd, pNewDir, lNewDir), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.path_filestat_get(dirOpen.fd, 0, pFile, lFile, out64), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.path_filestat_set_times(dirOpen.fd, 0, pFile, lFile, 0n, 0n, 2), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.path_link(dirOpen.fd, 0, pFile, lFile, dirOpen.fd, pLink, lLink), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.path_readlink(dirOpen.fd, pSym, lSym, rdBuf, 64, rdUsed), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.path_remove_directory(dirOpen.fd, pEmpty, lEmpty), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.path_rename(dirOpen.fd, pFile, lFile, dirOpen.fd, pNew, lNew), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.path_symlink(pFile, lFile, dirOpen.fd, pNewSym, lNewSym), WASI_ERRNO.NOTCAPABLE);
  assert.equal(h.api.path_unlink_file(dirOpen.fd, pFile, lFile), WASI_ERRNO.NOTCAPABLE);
  assert.ok(h.vfs.stat('/rtest/file.txt') !== null);
  assert.ok(h.vfs.stat('/rtest/empty') !== null);
  assert.equal(h.vfs.stat('/rtest/newdir'), null);
  h.api.fd_close(dirOpen.fd);

  // 1d. path_open enforces PATH_CREATE_FILE, PATH_FILESTAT_SET_SIZE, and rightsInheriting
  const dirRO = h.openPath(3, 'rtest', {
    oflags: WASI_OFLAGS.DIRECTORY,
    rightsBase: WASI_RIGHTS.PATH_OPEN,
    rightsInheriting: WASI_RIGHTS.FD_READ,
  });
  assert.equal(dirRO.err, WASI_ERRNO.SUCCESS);
  assert.equal(
    h.api.path_open(dirRO.fd, 0, pNew, lNew, WASI_OFLAGS.CREAT, WASI_RIGHTS.FD_READ, 0n, 0, fdOut),
    WASI_ERRNO.NOTCAPABLE,
  );
  assert.equal(h.vfs.stat('/rtest/newfile.txt'), null, 'CREAT created file without PATH_CREATE_FILE');
  assert.equal(
    h.api.path_open(dirRO.fd, 0, pFile, lFile, WASI_OFLAGS.TRUNC, WASI_RIGHTS.FD_READ, 0n, 0, fdOut),
    WASI_ERRNO.NOTCAPABLE,
  );
  assert.equal(h.vfs.stat('/rtest/file.txt').size, 5, 'TRUNC truncated file without PATH_FILESTAT_SET_SIZE');
  // Requesting FD_WRITE when dirRO.rightsInheriting only allows FD_READ -> NOTCAPABLE
  assert.equal(
    h.api.path_open(dirRO.fd, 0, pFile, lFile, 0, WASI_RIGHTS.FD_WRITE, 0n, 0, fdOut),
    WASI_ERRNO.NOTCAPABLE,
  );
  // Requesting FD_READ succeeds
  assert.equal(
    h.api.path_open(dirRO.fd, 0, pFile, lFile, 0, WASI_RIGHTS.FD_READ, 0n, 0, fdOut),
    WASI_ERRNO.SUCCESS,
  );
  h.api.fd_close(h.u32(fdOut));
  h.api.fd_close(dirRO.fd);
}

function testInvalidWasmMemoryRanges() {
  // Regression test for Finding 2: out-of-range / negative / wrapping pointers return FAULT with zero partial mutation.
  const h = makeHarness({ args: ['a', 'b'], env: { K: 'V' }, stdin: 'abcdef' });
  const memLen = h.memory.buffer.byteLength;
  h.vfs.addFile('/mem.bin', '0123456789');

  const f = h.openPath(3, 'mem.bin', {
    rightsBase: WASI_RIGHTS.FD_READ | WASI_RIGHTS.FD_WRITE | WASI_RIGHTS.FD_SEEK | WASI_RIGHTS.FD_TELL | WASI_RIGHTS.FD_FILESTAT_GET,
  });
  assert.equal(f.err, WASI_ERRNO.SUCCESS);

  // Out-of-bounds result pointers and negative signed i32 pointers (-1 -> 0xFFFFFFFF)
  assert.equal(h.api.args_sizes_get(-1, 1024), WASI_ERRNO.FAULT);
  assert.equal(h.api.args_get(memLen - 2, 1024), WASI_ERRNO.FAULT);
  assert.equal(h.api.environ_sizes_get(1024, memLen), WASI_ERRNO.FAULT);
  assert.equal(h.api.environ_get(1024, memLen - 1), WASI_ERRNO.FAULT);
  assert.equal(h.api.clock_res_get(0, memLen - 4), WASI_ERRNO.FAULT);
  assert.equal(h.api.clock_time_get(0, 0n, -8), WASI_ERRNO.FAULT);
  assert.equal(h.api.fd_fdstat_get(f.fd, memLen - 8), WASI_ERRNO.FAULT);
  assert.equal(h.api.fd_filestat_get(f.fd, memLen - 32), WASI_ERRNO.FAULT);
  assert.equal(h.api.fd_prestat_get(3, memLen - 4), WASI_ERRNO.FAULT);
  assert.equal(h.api.fd_prestat_dir_name(3, memLen - 1, 4), WASI_ERRNO.FAULT);
  assert.equal(h.api.fd_seek(f.fd, 5n, WASI_WHENCE.SET, memLen - 4), WASI_ERRNO.FAULT);
  // Seek must NOT have mutated file offset on FAULT!
  const tellPtr = h.alloc(8);
  assert.equal(h.api.fd_tell(f.fd, tellPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(tellPtr), 0n);
  assert.equal(h.api.fd_tell(f.fd, memLen - 4), WASI_ERRNO.FAULT);
  assert.equal(h.api.random_get(memLen - 4, 8), WASI_ERRNO.FAULT);
  assert.equal(h.api.poll_oneoff(memLen - 16, 1024, 1, 1080), WASI_ERRNO.FAULT);

  // Two-iovec fd_write where iovec 0 is valid and iovec 1 is out-of-bounds -> FAULT with ZERO partial write
  const validBuf = h.alloc(4);
  new Uint8Array(h.memory.buffer, validBuf, 4).set(enc.encode('XXXX'));
  const iovs2 = h.alloc(16);
  const dv = new DataView(h.memory.buffer);
  dv.setUint32(iovs2 + 0, validBuf, true);
  dv.setUint32(iovs2 + 4, 4, true);
  dv.setUint32(iovs2 + 8, memLen - 2, true);
  dv.setUint32(iovs2 + 12, 8, true); // runs past memLen
  const nwPtr = h.alloc(4);
  assert.equal(h.api.fd_write(f.fd, iovs2, 2, nwPtr), WASI_ERRNO.FAULT);
  assert.equal(dec.decode(h.vfs.readFile('/mem.bin')), '0123456789', 'partial write occurred on FAULT');
  assert.equal(h.api.fd_tell(f.fd, tellPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(tellPtr), 0n, 'fd offset moved on FAULT');

  // Same for fd_read: iovec 0 valid, iovec 1 wraps 32-bit (0xFFFFFFFC + 8) -> FAULT, zero read/pos change
  dv.setUint32(iovs2 + 8, 0xFFFFFFFC, true);
  dv.setUint32(iovs2 + 12, 8, true);
  new Uint8Array(h.memory.buffer, validBuf, 4).fill(0xEE);
  assert.equal(h.api.fd_read(f.fd, iovs2, 2, nwPtr), WASI_ERRNO.FAULT);
  assert.deepEqual(new Uint8Array(h.memory.buffer, validBuf, 4), new Uint8Array([0xEE, 0xEE, 0xEE, 0xEE]));
  assert.equal(h.api.fd_tell(f.fd, tellPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(tellPtr), 0n);

  // path_open with CREAT + TRUNC and out-of-bounds openedFdPtr -> FAULT with zero file creation or truncation
  const [newP, newL] = h.writeStr('should_not_exist.txt');
  assert.equal(
    h.api.path_open(3, 0, newP, newL, WASI_OFLAGS.CREAT, WASI_RIGHTS.FD_WRITE, 0n, 0, memLen - 2),
    WASI_ERRNO.FAULT,
  );
  assert.equal(h.vfs.stat('/should_not_exist.txt'), null);
  const [exP, exL] = h.writeStr('mem.bin');
  assert.equal(
    h.api.path_open(3, 0, exP, exL, WASI_OFLAGS.TRUNC, WASI_RIGHTS.FD_WRITE, 0n, 0, -4),
    WASI_ERRNO.FAULT,
  );
  assert.equal(h.vfs.stat('/mem.bin').size, 10);

  // path_create_directory with out-of-range pathPtr -> FAULT
  assert.equal(h.api.path_create_directory(3, memLen - 2, 10), WASI_ERRNO.FAULT);
  assert.equal(h.api.fd_readdir(3, memLen - 4, 16, 0n, nwPtr), WASI_ERRNO.FAULT);
  h.api.fd_close(f.fd);
}

function test64BitOffsetsAndFileSizeCeilings() {
  // Regression test for Finding 3: exact BigInt 64-bit offsets, maxFileSize ceiling (FBIG), and RangeError -> NOMEM.
  const h = makeHarness({ maxFileSize: 65536 });
  const { err, fd } = h.openPath(3, 'big.bin', { oflags: WASI_OFLAGS.CREAT | WASI_OFLAGS.TRUNC });
  assert.equal(err, WASI_ERRNO.SUCCESS);
  assert.equal(h.writeFd(fd, enc.encode('ABCD')).err, WASI_ERRNO.SUCCESS);

  // Exact 64-bit offset above Number.MAX_SAFE_INTEGER (2^53 + 1 = 9007199254740993n)
  const oddBig = 9007199254740993n;
  const offPtr = h.alloc(8);
  assert.equal(h.api.fd_seek(fd, oddBig, WASI_WHENCE.SET, offPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(offPtr), oddBig, 'fd_seek lost 64-bit precision');
  assert.equal(h.api.fd_tell(fd, offPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(offPtr), oddBig, 'fd_tell lost 64-bit precision');

  // Relative +1n and -1n arithmetic at > 2^53 stays exact
  assert.equal(h.api.fd_seek(fd, 1n, WASI_WHENCE.CUR, offPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(offPtr), oddBig + 1n);
  assert.equal(h.api.fd_seek(fd, -1n, WASI_WHENCE.CUR, offPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u64(offPtr), oddBig);

  // fd_read and fd_pread at oddBig return 0 bytes cleanly (EOF), no crash
  const rd = h.readFd(fd, 16);
  assert.equal(rd.err, WASI_ERRNO.SUCCESS);
  assert.equal(rd.nread, 0);
  const preadBuf = h.alloc(16);
  const iov = h.alloc(8);
  const nr = h.alloc(4);
  new DataView(h.memory.buffer).setUint32(iov, preadBuf, true);
  new DataView(h.memory.buffer).setUint32(iov + 4, 16, true);
  assert.equal(h.api.fd_pread(fd, iov, 1, oddBig, nr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u32(nr), 0);

  // fd_write at oddBig, fd_pwrite at oddBig, fd_allocate / fd_filestat_set_size past maxFileSize -> FBIG (no mutation)
  assert.equal(h.writeFd(fd, enc.encode('Z')).err, WASI_ERRNO.FBIG);
  assert.equal(h.api.fd_pwrite(fd, iov, 1, oddBig, nr), WASI_ERRNO.FBIG);
  assert.equal(h.api.fd_allocate(fd, oddBig, 1n), WASI_ERRNO.FBIG);
  assert.equal(h.api.fd_allocate(fd, 0n, 65537n), WASI_ERRNO.FBIG);
  assert.equal(h.api.fd_filestat_set_size(fd, 65537n), WASI_ERRNO.FBIG);
  assert.equal(h.api.fd_filestat_set_size(fd, oddBig), WASI_ERRNO.FBIG);
  assert.equal(h.vfs.stat('/big.bin').size, 4, 'oversized ops mutated file size');

  // Growing right up to maxFileSize succeeds and capacity is bounded to maxFileSize (never overshoots)
  assert.equal(h.api.fd_allocate(fd, 0n, 60000n), WASI_ERRNO.SUCCESS);
  assert.equal(h.vfs.stat('/big.bin').size, 60000);
  assert.ok(h.vfs.stat('/big.bin').capacity <= 65536);
  h.api.fd_close(fd);

  // RangeError allocation failure translates cleanly to WASI_ERRNO.NOMEM (no uncaught exception)
  const hUnbounded = makeHarness({ maxFileSize: Number.MAX_SAFE_INTEGER });
  const bigF = hUnbounded.openPath(3, 'oom.bin', { oflags: WASI_OFLAGS.CREAT | WASI_OFLAGS.TRUNC });
  assert.equal(bigF.err, WASI_ERRNO.SUCCESS);
  assert.equal(hUnbounded.api.fd_filestat_set_size(bigF.fd, BigInt(Number.MAX_SAFE_INTEGER)), WASI_ERRNO.NOMEM);
  assert.equal(hUnbounded.vfs.stat('/oom.bin').size, 0);
  hUnbounded.api.fd_close(bigF.fd);
}

function testDirectoryRenameCyclesAndSymlinkTrailingSlash() {
  // Regression test for Finding 6: reject directory rename into self/descendant & preserve symlink trailing-slash semantics.
  const h = makeHarness();
  h.vfs.addFile('/tree/sub/deep/leaf.txt', 'precious');
  h.vfs.mkdirp('/target_dir');
  h.vfs.addSymlink('/sym_dir', 'target_dir');
  h.vfs.addFile('/target_file.txt', 'keep-me');
  h.vfs.addSymlink('/sym_file', 'target_file.txt');

  // 6a. Renaming directory into itself or any descendant must return INVAL and preserve subtree
  const [pTree, lTree] = h.writeStr('tree');
  const [pSelfChild, lSelfChild] = h.writeStr('tree/moved');
  const [pDescendant, lDescendant] = h.writeStr('tree/sub/deep/moved');
  assert.equal(h.api.path_rename(3, pTree, lTree, 3, pSelfChild, lSelfChild), WASI_ERRNO.INVAL);
  assert.equal(h.api.path_rename(3, pTree, lTree, 3, pDescendant, lDescendant), WASI_ERRNO.INVAL);
  assert.equal(dec.decode(h.vfs.readFile('/tree/sub/deep/leaf.txt')), 'precious');

  // 6b. Destructive ops with trailing slash on symlink MUST NOT follow symlink to target_dir / target_file
  const [pSymDirSlash, lSymDirSlash] = h.writeStr('sym_dir/');
  const [pSymFileSlash, lSymFileSlash] = h.writeStr('sym_file/');
  const [pMoved, lMoved] = h.writeStr('moved_entry');
  assert.equal(h.api.path_remove_directory(3, pSymDirSlash, lSymDirSlash), WASI_ERRNO.NOTDIR);
  assert.ok(h.vfs.stat('/target_dir') !== null, 'path_remove_directory("sym_dir/") deleted target directory!');
  assert.ok(h.vfs.stat('/sym_dir', { followSymlinks: false }) !== null);

  assert.equal(h.api.path_unlink_file(3, pSymDirSlash, lSymDirSlash), WASI_ERRNO.NOTDIR);
  assert.ok(h.vfs.stat('/target_dir') !== null);
  assert.ok(h.vfs.stat('/sym_dir', { followSymlinks: false }) !== null);

  assert.equal(h.api.path_rename(3, pSymDirSlash, lSymDirSlash, 3, pMoved, lMoved), WASI_ERRNO.NOTDIR);
  assert.ok(h.vfs.stat('/target_dir') !== null);
  assert.equal(h.vfs.stat('/moved_entry'), null);

  assert.equal(h.api.path_unlink_file(3, pSymFileSlash, lSymFileSlash), WASI_ERRNO.NOTDIR);
  assert.equal(dec.decode(h.vfs.readFile('/target_file.txt')), 'keep-me');
  assert.equal(h.api.path_rename(3, pSymFileSlash, lSymFileSlash, 3, pMoved, lMoved), WASI_ERRNO.NOTDIR);

  // Unlinking symlink WITHOUT trailing slash removes only the symlink, leaving target intact
  const [pSymDir, lSymDir] = h.writeStr('sym_dir');
  assert.equal(h.api.path_unlink_file(3, pSymDir, lSymDir), WASI_ERRNO.SUCCESS);
  assert.equal(h.vfs.stat('/sym_dir', { followSymlinks: false }), null);
  assert.ok(h.vfs.stat('/target_dir') !== null);

  // 6c. Symlink whose target ends with '/' must preserve directory requirement (NOTDIR on non-directory)
  h.vfs.addSymlink('/link_file_slash', 'target_file.txt/');
  h.vfs.addSymlink('/link_chain_to_slash', 'link_file_slash');
  h.vfs.addSymlink('/link_slash_to_plain', 'sym_file/');
  h.vfs.addSymlink('/link_missing_slash', 'does_not_exist/');
  h.vfs.addFile('/target_dir/inside.txt', 'dir-child');
  h.vfs.addSymlink('/link_dir_slash', 'target_dir/');

  // Opening link -> f/ with TRUNC must return NOTDIR and leave f completely untouched
  assert.equal(
    h.openPath(3, 'link_file_slash', {
      oflags: WASI_OFLAGS.TRUNC,
      rightsBase: WASI_RIGHTS.FD_WRITE | WASI_RIGHTS.FD_READ,
    }).err,
    WASI_ERRNO.NOTDIR,
  );
  assert.equal(dec.decode(h.vfs.readFile('/target_file.txt')), 'keep-me');

  // Chained link2 -> link -> f/ with TRUNC must also return NOTDIR and leave f untouched
  assert.equal(
    h.openPath(3, 'link_chain_to_slash', {
      oflags: WASI_OFLAGS.TRUNC,
      rightsBase: WASI_RIGHTS.FD_WRITE | WASI_RIGHTS.FD_READ,
    }).err,
    WASI_ERRNO.NOTDIR,
  );
  assert.equal(dec.decode(h.vfs.readFile('/target_file.txt')), 'keep-me');

  // Reverse chain link3 -> link_plain/ where link_plain -> f must also return NOTDIR
  assert.equal(
    h.openPath(3, 'link_slash_to_plain', {
      oflags: WASI_OFLAGS.TRUNC,
      rightsBase: WASI_RIGHTS.FD_WRITE | WASI_RIGHTS.FD_READ,
    }).err,
    WASI_ERRNO.NOTDIR,
  );
  assert.equal(dec.decode(h.vfs.readFile('/target_file.txt')), 'keep-me');

  // path_filestat_get following link -> f/ must return NOTDIR
  const [pLfs, lLfs] = h.writeStr('link_file_slash');
  const stBuf = h.alloc(64);
  assert.equal(h.api.path_filestat_get(3, WASI_LOOKUPFLAGS.SYMLINK_FOLLOW, pLfs, lLfs, stBuf), WASI_ERRNO.NOTDIR);

  // CREAT through link -> missing/ must NOT create a regular file
  assert.equal(
    h.openPath(3, 'link_missing_slash', {
      oflags: WASI_OFLAGS.CREAT | WASI_OFLAGS.TRUNC,
      rightsBase: WASI_RIGHTS.FD_WRITE,
    }).err,
    WASI_ERRNO.NOENT,
  );
  assert.equal(h.vfs.stat('/does_not_exist'), null);

  // Symlink target ending in '/' that points to an actual directory succeeds both as dir and intermediate component
  const dirViaLink = h.openPath(3, 'link_dir_slash', { rightsBase: WASI_RIGHTS.FD_READDIR });
  assert.equal(dirViaLink.err, WASI_ERRNO.SUCCESS);
  h.api.fd_close(dirViaLink.fd);
  const childViaLink = h.openPath(3, 'link_dir_slash/inside.txt', { rightsBase: WASI_RIGHTS.FD_READ });
  assert.equal(childViaLink.err, WASI_ERRNO.SUCCESS);
  assert.equal(dec.decode(h.readFd(childViaLink.fd, 32).data), 'dir-child');
  h.api.fd_close(childViaLink.fd);
}

function testPollOneoffPerEventValidation() {
  const h = makeHarness({ stdin: 'abc' });
  h.vfs.addFile('/poll.txt', 'hello-poll');

  // Open readable+pollable fd, writable+pollable fd, read-without-poll fd, and zero-rights fd
  const rdFd = h.openPath(3, 'poll.txt', {
    rightsBase: WASI_RIGHTS.FD_READ | WASI_RIGHTS.POLL_FD_READWRITE,
  });
  assert.equal(rdFd.err, WASI_ERRNO.SUCCESS);

  const wrFd = h.openPath(3, 'poll.txt', {
    rightsBase: WASI_RIGHTS.FD_WRITE | WASI_RIGHTS.POLL_FD_READWRITE,
  });
  assert.equal(wrFd.err, WASI_ERRNO.SUCCESS);

  const noPollFd = h.openPath(3, 'poll.txt', {
    rightsBase: WASI_RIGHTS.FD_READ | WASI_RIGHTS.FD_WRITE,
  });
  assert.equal(noPollFd.err, WASI_ERRNO.SUCCESS);

  const zeroFd = h.openPath(3, 'poll.txt', {
    rightsBase: WASI_RIGHTS.FD_READ | WASI_RIGHTS.FD_WRITE | WASI_RIGHTS.POLL_FD_READWRITE,
  });
  assert.equal(zeroFd.err, WASI_ERRNO.SUCCESS);
  assert.equal(h.api.fd_fdstat_set_rights(zeroFd.fd, 0n, 0n), WASI_ERRNO.SUCCESS);

  const subs = [
    { userdata: 101n, tag: WASI_EVENTTYPE.FD_READ, val: 9999 },         // nonexistent -> BADF
    { userdata: 102n, tag: WASI_EVENTTYPE.FD_WRITE, val: 9999 },        // nonexistent -> BADF
    { userdata: 103n, tag: WASI_EVENTTYPE.FD_READ, val: zeroFd.fd },    // zero rights -> NOTCAPABLE
    { userdata: 104n, tag: WASI_EVENTTYPE.FD_WRITE, val: zeroFd.fd },   // zero rights -> NOTCAPABLE
    { userdata: 105n, tag: WASI_EVENTTYPE.FD_READ, val: noPollFd.fd },  // missing POLL_FD_READWRITE -> NOTCAPABLE
    { userdata: 106n, tag: WASI_EVENTTYPE.FD_WRITE, val: rdFd.fd },     // missing FD_WRITE -> NOTCAPABLE
    { userdata: 107n, tag: WASI_EVENTTYPE.FD_READ, val: wrFd.fd },      // missing FD_READ -> NOTCAPABLE
    { userdata: 108n, tag: WASI_EVENTTYPE.FD_READ, val: rdFd.fd },      // valid readable -> SUCCESS
    { userdata: 109n, tag: WASI_EVENTTYPE.FD_WRITE, val: wrFd.fd },     // valid writable -> SUCCESS
    { userdata: 110n, tag: WASI_EVENTTYPE.CLOCK, val: 1 },              // valid monotonic clock -> SUCCESS
  ];

  const inPtr = h.alloc(subs.length * 48);
  const outPtr = h.alloc(subs.length * 32);
  const neventsPtr = h.alloc(4);
  const dv = new DataView(h.memory.buffer);
  for (let i = 0; i < subs.length; i++) {
    const base = inPtr + i * 48;
    new Uint8Array(h.memory.buffer, base, 48).fill(0);
    dv.setBigUint64(base + 0, subs[i].userdata, true);
    dv.setUint8(base + 8, subs[i].tag);
    dv.setUint32(base + 16, subs[i].val, true);
  }

  assert.equal(h.api.poll_oneoff(inPtr, outPtr, subs.length, neventsPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u32(neventsPtr), subs.length);

  const expectedErrnos = [
    WASI_ERRNO.BADF,
    WASI_ERRNO.BADF,
    WASI_ERRNO.NOTCAPABLE,
    WASI_ERRNO.NOTCAPABLE,
    WASI_ERRNO.NOTCAPABLE,
    WASI_ERRNO.NOTCAPABLE,
    WASI_ERRNO.NOTCAPABLE,
    WASI_ERRNO.SUCCESS,
    WASI_ERRNO.SUCCESS,
    WASI_ERRNO.SUCCESS,
  ];
  for (let i = 0; i < subs.length; i++) {
    const ev = outPtr + i * 32;
    assert.equal(dv.getBigUint64(ev + 0, true), subs[i].userdata, `event ${i} userdata mismatch`);
    assert.equal(dv.getUint16(ev + 8, true), expectedErrnos[i], `event ${i} errno mismatch`);
    assert.equal(dv.getUint8(ev + 10), subs[i].tag, `event ${i} tag mismatch`);
  }
  // Valid FD_READ event reports remaining readable bytes
  assert.equal(dv.getBigUint64(outPtr + 7 * 32 + 16, true), 10n);

  // Invalid eventtype tag returns top-level INVAL
  const badSubPtr = h.alloc(48);
  new Uint8Array(h.memory.buffer, badSubPtr, 48).fill(0);
  dv.setUint8(badSubPtr + 8, 99);
  assert.equal(h.api.poll_oneoff(badSubPtr, outPtr, 1, neventsPtr), WASI_ERRNO.INVAL);

  h.api.fd_close(rdFd.fd);
  h.api.fd_close(wrFd.fd);
  h.api.fd_close(noPollFd.fd);
  h.api.fd_close(zeroFd.fd);
}

function testMemoryGrowInStdioCallbacksAndSocketsAndRoot() {
  // Regression tests for Findings 9, 10, 11.
  const outChunks = [];
  const errChunks = [];
  let memRef = null;
  const h = makeHarness({
    onStdout: (chunk) => {
      outChunks.push(dec.decode(chunk));
      memRef.grow(1); // detaches previous ArrayBuffer during callback!
    },
    onStderr: (chunk) => {
      errChunks.push(dec.decode(chunk));
      memRef.grow(1);
    },
  });
  memRef = h.memory;

  // Finding 9: multi-iovec fd_write to stdout & stderr while callbacks call memory.grow()
  const p1 = h.alloc(5);
  const p2 = h.alloc(6);
  new Uint8Array(h.memory.buffer, p1, 5).set(enc.encode('hello'));
  new Uint8Array(h.memory.buffer, p2, 6).set(enc.encode(' world'));
  const iovs = h.alloc(16);
  const dv = new DataView(h.memory.buffer);
  dv.setUint32(iovs + 0, p1, true);
  dv.setUint32(iovs + 4, 5, true);
  dv.setUint32(iovs + 8, p2, true);
  dv.setUint32(iovs + 12, 6, true);
  const nwPtr = h.alloc(4);

  assert.equal(h.api.fd_write(1, iovs, 2, nwPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u32(nwPtr), 11);
  assert.deepEqual(outChunks, ['hello', ' world']);
  assert.equal(h.vfs.getStdoutText(), 'hello world');

  assert.equal(h.api.fd_write(2, iovs, 2, nwPtr), WASI_ERRNO.SUCCESS);
  assert.equal(h.u32(nwPtr), 11);
  assert.deepEqual(errChunks, ['hello', ' world']);
  assert.equal(h.vfs.getStderrText(), 'hello world');

  // Finding 10: socket stubs return WASI_ERRNO.NOSYS (52), never undefined
  assert.equal(WASI_ERRNO.NOSYS, 52);
  assert.equal(h.api.sock_accept(), WASI_ERRNO.NOSYS);
  assert.equal(h.api.sock_recv(), WASI_ERRNO.NOSYS);
  assert.equal(h.api.sock_send(), WASI_ERRNO.NOSYS);
  assert.equal(h.api.sock_shutdown(), WASI_ERRNO.NOSYS);

  // Finding 11: host root inspection stat('/') and default listDir() / listDir('/')
  h.vfs.addFile('/top.txt', 'root-file');
  h.vfs.mkdirp('/dir_a');
  const rootStat = h.vfs.stat('/');
  assert.ok(rootStat !== null, 'stat("/") returned null');
  assert.strictEqual(rootStat, h.vfs.root);
  assert.equal(rootStat.type, WASI_FILETYPE.DIRECTORY);
  assert.strictEqual(h.vfs.stat('///'), h.vfs.root);
  assert.deepEqual(h.vfs.listDir().sort(), ['dir_a', 'top.txt']);
  assert.deepEqual(h.vfs.listDir('/').sort(), ['dir_a', 'top.txt']);
}

testNormalizePath();
testTraversalAndPreopenSandbox();
const bench = testO1LargeWritePerformance();
testZeroCopySharedArrayBufferReadOnly();
testFdAndPathOperations();
testSymlinksAndErrors();
testRightsEnforcement();
testInvalidWasmMemoryRanges();
test64BitOffsetsAndFileSizeCeilings();
testDirectoryRenameCyclesAndSymlinkTrailingSlash();
testPollOneoffPerEventValidation();
testMemoryGrowInStdioCallbacksAndSocketsAndRoot();

console.log(JSON.stringify({ ok: true, tests: 12, writeBench: bench }));
