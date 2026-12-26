// Clean-room MIT in-memory WASI Preview 1 (wasi_snapshot_preview1) virtual filesystem.
// Engineered for running clang.wasm, lld.wasm, and vita-elf-create.wasm in Browser, Web Worker, and Node.js:
//   - O(1)-amortized growing writable file buffers (exponential capacity doubling; avoids O(N^2) reallocs on
//     large outputs such as 58 MiB precompiled headers).
//   - Proper POSIX/WASI path normalization ('.' and '..' traversal, redundant slashes, symlink resolution,
//     preopen root sandboxing).
//   - Zero-copy read-only views over SharedArrayBuffer / Uint8Array so large read-only inputs (PCH, SDK objects)
//     can be shared across Web Workers without copying.
'use strict';

const encoder = new TextEncoder();
const decoder = new TextDecoder('utf-8');

export const WASI_ERRNO = Object.freeze({
  SUCCESS: 0,
  ACCES: 2,
  AGAIN: 6,
  BADF: 8,
  EXIST: 20,
  FAULT: 21,
  FBIG: 22,
  INVAL: 28,
  IO: 29,
  ISDIR: 31,
  LOOP: 32,
  MFILE: 33,
  NAMETOOLONG: 37,
  NOENT: 44,
  NOMEM: 48,
  NOSYS: 52,
  NOTDIR: 54,
  NOTEMPTY: 55,
  PERM: 63,
  ROFS: 69,
  SPIPE: 70,
  NOTCAPABLE: 76,
});

export const WASI_FILETYPE = Object.freeze({
  UNKNOWN: 0,
  BLOCK_DEVICE: 1,
  CHARACTER_DEVICE: 2,
  DIRECTORY: 3,
  REGULAR_FILE: 4,
  SOCKET_DGRAM: 5,
  SOCKET_STREAM: 6,
  SYMBOLIC_LINK: 7,
});

export const WASI_OFLAGS = Object.freeze({
  CREAT: 1 << 0,
  DIRECTORY: 1 << 1,
  EXCL: 1 << 2,
  TRUNC: 1 << 3,
});

export const WASI_FDFLAGS = Object.freeze({
  APPEND: 1 << 0,
  DSYNC: 1 << 1,
  NONBLOCK: 1 << 2,
  RSYNC: 1 << 3,
  SYNC: 1 << 4,
});

export const WASI_LOOKUPFLAGS = Object.freeze({
  SYMLINK_FOLLOW: 1 << 0,
});

export const WASI_WHENCE = Object.freeze({
  SET: 0,
  CUR: 1,
  END: 2,
});

export const WASI_EVENTTYPE = Object.freeze({
  CLOCK: 0,
  FD_READ: 1,
  FD_WRITE: 2,
});

export const WASI_RIGHTS = Object.freeze({
  FD_DATASYNC: 1n << 0n,
  FD_READ: 1n << 1n,
  FD_SEEK: 1n << 2n,
  FD_FDSTAT_SET_FLAGS: 1n << 3n,
  FD_SYNC: 1n << 4n,
  FD_TELL: 1n << 5n,
  FD_WRITE: 1n << 6n,
  FD_ADVISE: 1n << 7n,
  FD_ALLOCATE: 1n << 8n,
  PATH_CREATE_DIRECTORY: 1n << 9n,
  PATH_CREATE_FILE: 1n << 10n,
  PATH_LINK_SOURCE: 1n << 11n,
  PATH_LINK_TARGET: 1n << 12n,
  PATH_OPEN: 1n << 13n,
  FD_READDIR: 1n << 14n,
  PATH_READLINK: 1n << 15n,
  PATH_RENAME_SOURCE: 1n << 16n,
  PATH_RENAME_TARGET: 1n << 17n,
  PATH_FILESTAT_GET: 1n << 18n,
  PATH_FILESTAT_SET_SIZE: 1n << 19n,
  PATH_FILESTAT_SET_TIMES: 1n << 20n,
  FD_FILESTAT_GET: 1n << 21n,
  FD_FILESTAT_SET_SIZE: 1n << 22n,
  FD_FILESTAT_SET_TIMES: 1n << 23n,
  PATH_SYMLINK: 1n << 24n,
  PATH_REMOVE_DIRECTORY: 1n << 25n,
  PATH_UNLINK_FILE: 1n << 26n,
  POLL_FD_READWRITE: 1n << 27n,
  SOCK_SHUTDOWN: 1n << 28n,
});

const ALL_FILE_RIGHTS =
  WASI_RIGHTS.FD_DATASYNC |
  WASI_RIGHTS.FD_READ |
  WASI_RIGHTS.FD_SEEK |
  WASI_RIGHTS.FD_FDSTAT_SET_FLAGS |
  WASI_RIGHTS.FD_SYNC |
  WASI_RIGHTS.FD_TELL |
  WASI_RIGHTS.FD_WRITE |
  WASI_RIGHTS.FD_ADVISE |
  WASI_RIGHTS.FD_ALLOCATE |
  WASI_RIGHTS.FD_FILESTAT_GET |
  WASI_RIGHTS.FD_FILESTAT_SET_SIZE |
  WASI_RIGHTS.FD_FILESTAT_SET_TIMES |
  WASI_RIGHTS.POLL_FD_READWRITE;

const READONLY_FILE_RIGHTS =
  WASI_RIGHTS.FD_READ |
  WASI_RIGHTS.FD_SEEK |
  WASI_RIGHTS.FD_TELL |
  WASI_RIGHTS.FD_ADVISE |
  WASI_RIGHTS.FD_FILESTAT_GET |
  WASI_RIGHTS.POLL_FD_READWRITE;

const ALL_DIR_RIGHTS = (1n << 29n) - 1n;

const MAX_SYMLINK_DEPTH = 40;
const INITIAL_CAPACITY = 4096;
const MAX_U64 = 0xFFFFFFFFFFFFFFFFn;
const DEFAULT_MAX_FILE_SIZE = 512 * 1024 * 1024; // 512 MiB default ceiling

function toBigIntU64(val) {
  let b;
  if (typeof val === 'bigint') {
    b = val;
  } else if (typeof val === 'number') {
    if (!Number.isSafeInteger(val)) return null;
    b = BigInt(val);
  } else {
    return null;
  }
  if (b < 0n || b > MAX_U64) return null;
  return b;
}

function toBigIntI64(val) {
  if (typeof val === 'bigint') {
    return BigInt.asIntN(64, val);
  }
  if (typeof val === 'number' && Number.isSafeInteger(val)) {
    return BigInt.asIntN(64, BigInt(val));
  }
  return null;
}

function toBigIntRights(val) {
  if (typeof val === 'bigint') return val & MAX_U64;
  if (typeof val === 'number' && Number.isSafeInteger(val) && val >= 0) return BigInt(val);
  return null;
}

export class WasiExit extends Error {
  constructor(exitCode) {
    super(`WASI proc_exit(${exitCode})`);
    this.name = 'WasiExit';
    this.exitCode = exitCode >>> 0;
  }
}

function nowNs() {
  return BigInt(Date.now()) * 1000000n;
}

function toUint8View(data) {
  if (data === null || data === undefined) return new Uint8Array(0);
  if (typeof data === 'string') return encoder.encode(data);
  if (data instanceof Uint8Array) return data;
  if (ArrayBuffer.isView(data)) {
    return new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
  }
  if (data instanceof ArrayBuffer || (typeof SharedArrayBuffer !== 'undefined' && data instanceof SharedArrayBuffer)) {
    return new Uint8Array(data);
  }
  throw new TypeError('expected Uint8Array, ArrayBuffer, SharedArrayBuffer, or string');
}

// ---------------------------------------------------------------------------------------------------------------
// VFS Nodes

export class VfsFile {
  constructor(ino, data = null, { readOnly = false, maxFileSize = DEFAULT_MAX_FILE_SIZE } = {}) {
    if (!Number.isSafeInteger(maxFileSize) || maxFileSize < 0) {
      throw new RangeError(`invalid maxFileSize: ${maxFileSize}`);
    }
    this.type = WASI_FILETYPE.REGULAR_FILE;
    this.ino = BigInt(ino);
    this.readOnly = Boolean(readOnly);
    this.maxFileSize = maxFileSize;
    const t = nowNs();
    this.atim = t;
    this.mtim = t;
    this.ctim = t;
    this.nlink = 1n;

    if (this.readOnly) {
      // Zero-copy view over caller's Uint8Array / ArrayBuffer / SharedArrayBuffer.
      const view = toUint8View(data);
      this.buf = view;
      this.size = view.byteLength;
      this.capacity = view.byteLength;
      if (this.size > this.maxFileSize) this.maxFileSize = this.size;
    } else if (data !== null && data !== undefined) {
      const view = toUint8View(data);
      if (view.byteLength > this.maxFileSize) {
        throw new RangeError(`initial file size (${view.byteLength}) exceeds maxFileSize (${this.maxFileSize})`);
      }
      const cap = Math.min(this.maxFileSize, Math.max(INITIAL_CAPACITY, view.byteLength));
      this.buf = new Uint8Array(cap);
      this.buf.set(view, 0);
      this.size = view.byteLength;
      this.capacity = cap;
    } else {
      this.buf = new Uint8Array(0);
      this.size = 0;
      this.capacity = 0;
    }
  }

  _ensureCapacity(needed) {
    if (needed <= this.capacity) return WASI_ERRNO.SUCCESS;
    if (needed > this.maxFileSize) return WASI_ERRNO.FBIG;
    let newCap = this.capacity > 0 ? this.capacity : INITIAL_CAPACITY;
    if (newCap > this.maxFileSize) newCap = this.maxFileSize;
    while (newCap < needed) {
      const doubled = newCap * 2;
      if (doubled > this.maxFileSize || !Number.isSafeInteger(doubled)) {
        newCap = this.maxFileSize;
        break;
      }
      newCap = doubled;
    }
    if (newCap < needed) return WASI_ERRNO.FBIG;
    let next;
    try {
      next = new Uint8Array(newCap);
    } catch (err) {
      if (!(err instanceof RangeError)) throw err;
      if (newCap > needed) {
        try {
          next = new Uint8Array(needed);
          newCap = needed;
        } catch (err2) {
          if (err2 instanceof RangeError) return WASI_ERRNO.NOMEM;
          throw err2;
        }
      } else {
        return WASI_ERRNO.NOMEM;
      }
    }
    if (this.size > 0) {
      next.set(this.buf.subarray(0, this.size), 0);
    }
    this.buf = next;
    this.capacity = newCap;
    return WASI_ERRNO.SUCCESS;
  }

  writeAt(offset, src) {
    if (this.readOnly) return WASI_ERRNO.ACCES;
    const offBig = toBigIntU64(offset);
    if (offBig === null) return WASI_ERRNO.INVAL;
    if (src.byteLength === 0) return WASI_ERRNO.SUCCESS;
    const endBig = offBig + BigInt(src.byteLength);
    if (endBig > BigInt(this.maxFileSize)) return WASI_ERRNO.FBIG;
    const off = Number(offBig);
    const end = Number(endBig);
    if (end > this.capacity) {
      const capErr = this._ensureCapacity(end);
      if (capErr !== WASI_ERRNO.SUCCESS) return capErr;
    }
    if (off > this.size) {
      this.buf.fill(0, this.size, off);
    }
    this.buf.set(src, off);
    if (end > this.size) {
      this.size = end;
    }
    this.mtim = nowNs();
    return WASI_ERRNO.SUCCESS;
  }

  truncate(newSize) {
    if (this.readOnly) return WASI_ERRNO.ACCES;
    const szBig = toBigIntU64(newSize);
    if (szBig === null) return WASI_ERRNO.INVAL;
    if (szBig > BigInt(this.maxFileSize)) return WASI_ERRNO.FBIG;
    const sz = Number(szBig);
    if (sz > this.size) {
      if (sz > this.capacity) {
        const capErr = this._ensureCapacity(sz);
        if (capErr !== WASI_ERRNO.SUCCESS) return capErr;
      }
      this.buf.fill(0, this.size, sz);
    }
    this.size = sz;
    this.mtim = nowNs();
    return WASI_ERRNO.SUCCESS;
  }

  readAt(offset, dst) {
    const offBig = toBigIntU64(offset);
    if (offBig === null || offBig >= BigInt(this.size) || dst.byteLength === 0) return 0;
    const off = Number(offBig);
    const avail = Math.min(dst.byteLength, this.size - off);
    dst.set(this.buf.subarray(off, off + avail), 0);
    return avail;
  }

  // Zero-copy view of the file's logical byte contents.
  getBytes() {
    return this.buf.subarray(0, this.size);
  }
}

export class VfsDir {
  constructor(ino, parent = null) {
    this.type = WASI_FILETYPE.DIRECTORY;
    this.ino = BigInt(ino);
    this.parent = parent || this;
    this.entries = new Map();
    const t = nowNs();
    this.atim = t;
    this.mtim = t;
    this.ctim = t;
    this.nlink = 2n;
  }
}

export class VfsSymlink {
  constructor(ino, target) {
    this.type = WASI_FILETYPE.SYMBOLIC_LINK;
    this.ino = BigInt(ino);
    this.target = String(target);
    this.targetBytes = encoder.encode(this.target);
    const t = nowNs();
    this.atim = t;
    this.mtim = t;
    this.ctim = t;
    this.nlink = 1n;
  }

  get size() {
    return this.targetBytes.byteLength;
  }
}

// ---------------------------------------------------------------------------------------------------------------
// Path normalization helper (pure lexical normalization)

/**
 * Normalizes a POSIX-style path, resolving '.' and '..' components and collapsing redundant '/'.
 * If `sandboxRoot` is true and a relative path attempts to traverse above its starting directory,
 * returns `null` (so callers can signal ENOTCAPABLE).
 */
export function normalizePath(path, { sandboxRoot = false } = {}) {
  if (typeof path !== 'string') return null;
  const isAbs = path.startsWith('/');
  const trailingSlash = path.length > 1 && path.endsWith('/');
  const rawParts = path.split('/');
  const stack = [];
  for (let i = 0; i < rawParts.length; i++) {
    const part = rawParts[i];
    if (part === '' || part === '.') continue;
    if (part === '..') {
      if (stack.length > 0 && stack[stack.length - 1] !== '..') {
        stack.pop();
      } else if (isAbs) {
        if (sandboxRoot) return null;
        // At '/', '..' stays at '/' in POSIX unless strict sandbox rejects it.
      } else if (sandboxRoot) {
        return null;
      } else {
        stack.push('..');
      }
    } else {
      stack.push(part);
    }
  }
  const joined = stack.join('/');
  let result;
  if (isAbs) {
    result = '/' + joined;
  } else {
    result = joined || '.';
  }
  if (trailingSlash && result !== '/' && !result.endsWith('/')) {
    result += '/';
  }
  return result;
}

// ---------------------------------------------------------------------------------------------------------------
// Growing byte sink for stdout / stderr capture

class GrowingSink {
  constructor() {
    this.buf = new Uint8Array(0);
    this.size = 0;
    this.capacity = 0;
  }

  append(bytes) {
    if (bytes.byteLength === 0) return;
    const need = this.size + bytes.byteLength;
    if (need > this.capacity) {
      let cap = this.capacity > 0 ? this.capacity : INITIAL_CAPACITY;
      while (cap < need) cap *= 2;
      const next = new Uint8Array(cap);
      if (this.size > 0) next.set(this.buf.subarray(0, this.size), 0);
      this.buf = next;
      this.capacity = cap;
    }
    this.buf.set(bytes, this.size);
    this.size = need;
  }

  getBytes() {
    return this.buf.subarray(0, this.size);
  }

  getText() {
    return decoder.decode(this.getBytes());
  }
}

// ---------------------------------------------------------------------------------------------------------------
// WasiVfs

export class WasiVfs {
  constructor(options = {}) {
    this._nextIno = 1;
    this.root = new VfsDir(this._nextIno++, null);
    this.root.parent = this.root;

    const maxFileSize = options.maxFileSize === undefined ? DEFAULT_MAX_FILE_SIZE : options.maxFileSize;
    if (!Number.isSafeInteger(maxFileSize) || maxFileSize < 0) {
      throw new RangeError(`WasiVfs: invalid maxFileSize (${maxFileSize})`);
    }
    this.maxFileSize = maxFileSize;

    this.args = Array.isArray(options.args) ? options.args.map(String) : [];
    this.env = [];
    if (options.env) {
      if (Array.isArray(options.env)) {
        this.env = options.env.map(String);
      } else {
        for (const [k, v] of Object.entries(options.env)) {
          this.env.push(`${k}=${v}`);
        }
      }
    }

    this._stdinBytes = toUint8View(options.stdin || null);
    this._stdinPos = 0;
    this._stdoutSink = new GrowingSink();
    this._stderrSink = new GrowingSink();
    this._onStdout = typeof options.onStdout === 'function' ? options.onStdout : null;
    this._onStderr = typeof options.onStderr === 'function' ? options.onStderr : null;

    this._memory = options.memory || null;
    this._cachedBuf = null;
    this._cachedU8 = null;
    this._cachedDV = null;

    // File descriptor table: 0=stdin, 1=stdout, 2=stderr, 3+=preopens and open handles.
    this._fds = new Map();
    this._fds.set(0, {
      kind: 'stdin',
      filetype: WASI_FILETYPE.CHARACTER_DEVICE,
      flags: 0,
      rightsBase:
        WASI_RIGHTS.FD_READ |
        WASI_RIGHTS.FD_FDSTAT_SET_FLAGS |
        WASI_RIGHTS.FD_FILESTAT_GET |
        WASI_RIGHTS.POLL_FD_READWRITE,
      rightsInheriting: 0n,
    });
    this._fds.set(1, {
      kind: 'stdout',
      filetype: WASI_FILETYPE.CHARACTER_DEVICE,
      flags: 0,
      rightsBase:
        WASI_RIGHTS.FD_WRITE |
        WASI_RIGHTS.FD_FDSTAT_SET_FLAGS |
        WASI_RIGHTS.FD_FILESTAT_GET |
        WASI_RIGHTS.POLL_FD_READWRITE,
      rightsInheriting: 0n,
    });
    this._fds.set(2, {
      kind: 'stderr',
      filetype: WASI_FILETYPE.CHARACTER_DEVICE,
      flags: 0,
      rightsBase:
        WASI_RIGHTS.FD_WRITE |
        WASI_RIGHTS.FD_FDSTAT_SET_FLAGS |
        WASI_RIGHTS.FD_FILESTAT_GET |
        WASI_RIGHTS.POLL_FD_READWRITE,
      rightsInheriting: 0n,
    });
    this._nextFd = 3;

    // Preopen directories: default is ['/'] -> root.
    const preopens = options.preopens || { '/': '/' };
    for (const [guestPath, vfsPath] of Object.entries(preopens)) {
      const dir = this.mkdirp(vfsPath);
      this._fds.set(this._nextFd++, {
        kind: 'dir',
        node: dir,
        preopenPath: guestPath,
        preopenBytes: encoder.encode(guestPath),
        filetype: WASI_FILETYPE.DIRECTORY,
        flags: 0,
        rightsBase: ALL_DIR_RIGHTS,
        rightsInheriting: ALL_DIR_RIGHTS,
      });
    }
  }

  setMemory(memory) {
    this._memory = memory;
    this._cachedBuf = null;
    this._cachedU8 = null;
    this._cachedDV = null;
  }

  _mem() {
    if (!this._memory) throw new Error('WasiVfs: WebAssembly.Memory not bound (call setMemory or run)');
    const buf = this._memory.buffer;
    if (buf !== this._cachedBuf) {
      this._cachedBuf = buf;
      this._cachedU8 = new Uint8Array(buf);
      this._cachedDV = new DataView(buf);
    }
    return { u8: this._cachedU8, dv: this._cachedDV };
  }

  getStdoutBytes() {
    return this._stdoutSink.getBytes();
  }

  getStdoutText() {
    return this._stdoutSink.getText();
  }

  getStderrBytes() {
    return this._stderrSink.getBytes();
  }

  getStderrText() {
    return this._stderrSink.getText();
  }

  // -------------------------------------------------------------------------------------------------------------
  // Host-side VFS population & inspection API

  _splitAbsPath(path) {
    const norm = normalizePath(path.startsWith('/') ? path : '/' + path);
    if (norm === '/') return [];
    const stripped = norm.endsWith('/') ? norm.slice(1, -1) : norm.slice(1);
    return stripped ? stripped.split('/') : [];
  }

  mkdirp(path) {
    const parts = this._splitAbsPath(path);
    let cur = this.root;
    for (let i = 0; i < parts.length; i++) {
      const name = parts[i];
      let child = cur.entries.get(name);
      if (!child) {
        child = new VfsDir(this._nextIno++, cur);
        cur.entries.set(name, child);
        cur.nlink++;
      } else if (child.type !== WASI_FILETYPE.DIRECTORY) {
        throw new Error(`WasiVfs.mkdirp: ${path} component '${name}' is not a directory`);
      }
      cur = child;
    }
    return cur;
  }

  /**
   * Adds a writable file (copies initial data into a growing buffer).
   */
  addFile(path, data = new Uint8Array(0), options = {}) {
    const parts = this._splitAbsPath(path);
    if (parts.length === 0) throw new Error('WasiVfs.addFile: cannot overwrite root directory');
    const name = parts.pop();
    const dir = this.mkdirp('/' + parts.join('/'));
    const existing = dir.entries.get(name);
    if (existing && existing.type === WASI_FILETYPE.DIRECTORY) {
      throw new Error(`WasiVfs.addFile: ${path} is a directory`);
    }
    const file = new VfsFile(this._nextIno++, data, {
      readOnly: Boolean(options.readOnly),
      maxFileSize: this.maxFileSize,
    });
    dir.entries.set(name, file);
    dir.mtim = nowNs();
    return file;
  }

  /**
   * Adds a zero-copy read-only file backed directly by a Uint8Array, ArrayBuffer, or SharedArrayBuffer.
   */
  addReadOnlyFile(path, bufferOrView) {
    return this.addFile(path, bufferOrView, { readOnly: true });
  }

  addSymlink(path, target) {
    const parts = this._splitAbsPath(path);
    if (parts.length === 0) throw new Error('WasiVfs.addSymlink: invalid root symlink');
    const name = parts.pop();
    const dir = this.mkdirp('/' + parts.join('/'));
    const link = new VfsSymlink(this._nextIno++, target);
    dir.entries.set(name, link);
    dir.mtim = nowNs();
    return link;
  }

  stat(path, { followSymlinks = true } = {}) {
    if (typeof path !== 'string' || path.length === 0) return null;
    const res = this._resolvePath(this.root, path, {
      followFinalSymlink: followSymlinks,
      sandboxRoot: this.root,
    });
    return res.errno === WASI_ERRNO.SUCCESS ? res.node : null;
  }

  readFile(path) {
    const node = this.stat(path, { followSymlinks: true });
    if (!node || node.type !== WASI_FILETYPE.REGULAR_FILE) return null;
    return node.getBytes();
  }

  listDir(path = '/') {
    const node = this.stat(path, { followSymlinks: true });
    if (!node || node.type !== WASI_FILETYPE.DIRECTORY) return null;
    return [...node.entries.keys()];
  }

  // -------------------------------------------------------------------------------------------------------------
  // Path resolution with '.', '..', symlinks, and preopen root sandboxing

  /**
   * Resolves `relPath` starting from `baseDir`, confined within `sandboxRoot`.
   * Returns:
   *   { errno, node, parent, name, trailingSlash }
   * When `wantParent` is true and the final component does not exist, returns
   *   { errno: SUCCESS, node: null, parent, name, trailingSlash }
   * if `parent` exists and is a directory.
   */
  _resolvePath(baseDir, rawPath, {
    followFinalSymlink = true,
    followFinalSymlinkOnTrailingSlash = true,
    wantParent = false,
    sandboxRoot = baseDir,
  } = {}) {
    if (rawPath.includes('\0')) {
      return { errno: WASI_ERRNO.INVAL };
    }
    if (rawPath.length === 0) {
      return { errno: WASI_ERRNO.NOENT };
    }
    // WASI Preview 1 forbids absolute paths in path_* relative to a dirfd, except when rawPath starts with '/'
    // from a preopened root '/' (some WASI runtimes strip leading '/'; strict WASI forbids it if sandboxRoot !== root).
    let path = rawPath;
    if (path.startsWith('/')) {
      if (sandboxRoot !== this.root) {
        return { errno: WASI_ERRNO.NOTCAPABLE };
      }
      path = path.replace(/^\/+/, '');
      baseDir = this.root;
    }

    let mustBeDir = rawPath.endsWith('/');
    let cur = baseDir;
    // Track ancestor chain within sandboxRoot so '..' never escapes sandboxRoot.
    const trail = [baseDir];
    const queue = path.split('/').filter((p) => p.length > 0);
    let symlinksFollowed = 0;

    if (queue.length === 0) {
      return { errno: WASI_ERRNO.SUCCESS, node: cur, parent: cur.parent, name: '', trailingSlash: mustBeDir };
    }

    let qi = 0;
    while (qi < queue.length) {
      const seg = queue[qi++];
      const isLast = qi === queue.length;

      if (seg === '.') {
        if (cur.type !== WASI_FILETYPE.DIRECTORY) return { errno: WASI_ERRNO.NOTDIR };
        continue;
      }
      if (seg === '..') {
        if (cur.type !== WASI_FILETYPE.DIRECTORY) return { errno: WASI_ERRNO.NOTDIR };
        if (trail.length > 1) {
          trail.pop();
          cur = trail[trail.length - 1];
        } else if (cur === this.root && sandboxRoot === this.root) {
          // POSIX root: '/..' stays at '/'.
          cur = this.root;
        } else {
          return { errno: WASI_ERRNO.NOTCAPABLE };
        }
        continue;
      }

      if (cur.type !== WASI_FILETYPE.DIRECTORY) {
        return { errno: WASI_ERRNO.NOTDIR };
      }

      const next = cur.entries.get(seg);
      if (!next) {
        if (isLast && wantParent) {
          return { errno: WASI_ERRNO.SUCCESS, node: null, parent: cur, name: seg, trailingSlash: mustBeDir };
        }
        return { errno: WASI_ERRNO.NOENT };
      }

      const mustFollow =
        next.type === WASI_FILETYPE.SYMBOLIC_LINK &&
        (!isLast || followFinalSymlink || (mustBeDir && followFinalSymlinkOnTrailingSlash));
      if (mustFollow) {
        symlinksFollowed++;
        if (symlinksFollowed > MAX_SYMLINK_DEPTH) {
          return { errno: WASI_ERRNO.LOOP };
        }
        let target = next.target;
        const targetTrailingSlash = target.endsWith('/');
        const remaining = queue.slice(qi);
        if (remaining.length === 0 && targetTrailingSlash) {
          mustBeDir = true;
        }
        if (target.startsWith('/')) {
          if (sandboxRoot !== this.root) {
            return { errno: WASI_ERRNO.NOTCAPABLE };
          }
          cur = this.root;
          trail.length = 0;
          trail.push(this.root);
          target = target.replace(/^\/+/, '');
        }
        const targetParts = target.split('/').filter((p) => p.length > 0);
        queue.length = 0;
        for (let k = 0; k < targetParts.length; k++) queue.push(targetParts[k]);
        for (let k = 0; k < remaining.length; k++) queue.push(remaining[k]);
        qi = 0;
        if (queue.length === 0) {
          if (mustBeDir && cur.type !== WASI_FILETYPE.DIRECTORY) {
            return { errno: WASI_ERRNO.NOTDIR };
          }
          return { errno: WASI_ERRNO.SUCCESS, node: cur, parent: cur.parent, name: '', trailingSlash: mustBeDir };
        }
        continue;
      }

      if (isLast) {
        if (mustBeDir && next.type !== WASI_FILETYPE.DIRECTORY) {
          return { errno: WASI_ERRNO.NOTDIR };
        }
        return { errno: WASI_ERRNO.SUCCESS, node: next, parent: cur, name: seg, trailingSlash: mustBeDir };
      }

      if (next.type !== WASI_FILETYPE.DIRECTORY) {
        return { errno: WASI_ERRNO.NOTDIR };
      }
      cur = next;
      trail.push(cur);
    }

    return { errno: WASI_ERRNO.SUCCESS, node: cur, parent: cur.parent, name: '', trailingSlash: mustBeDir };
  }

  _writeFilestat(dv, ptr, node) {
    dv.setBigUint64(ptr + 0, 1n, true); // dev
    dv.setBigUint64(ptr + 8, node.ino, true); // ino
    dv.setUint8(ptr + 16, node.type);
    dv.setUint8(ptr + 17, 0);
    dv.setUint16(ptr + 18, 0, true);
    dv.setUint32(ptr + 20, 0, true);
    dv.setBigUint64(ptr + 24, node.nlink || 1n, true);
    const sz = node.type === WASI_FILETYPE.DIRECTORY ? 0n : BigInt(node.size || 0);
    dv.setBigUint64(ptr + 32, sz, true);
    dv.setBigUint64(ptr + 40, node.atim || 0n, true);
    dv.setBigUint64(ptr + 48, node.mtim || 0n, true);
    dv.setBigUint64(ptr + 56, node.ctim || 0n, true);
  }

  _allocFd(entry) {
    let fd = 3;
    while (this._fds.has(fd)) fd++;
    this._fds.set(fd, entry);
    return fd;
  }

  _checkRange(ptr, len, memLen) {
    const p = ptr >>> 0;
    const l = len >>> 0;
    const end = p + l;
    return end <= memLen && end >= p;
  }

  _checkRangeBytes(ptr, byteLen, memLen) {
    const p = ptr >>> 0;
    const end = p + byteLen;
    return byteLen >= 0 && Number.isSafeInteger(end) && end <= memLen && end >= p;
  }

  _readGuestString(u8, ptr, len) {
    const p = ptr >>> 0;
    const l = len >>> 0;
    if (!this._checkRange(p, l, u8.byteLength)) return null;
    // Copy slice if SharedArrayBuffer (TextDecoder.decode rejects SAB views in browsers).
    const view = u8.subarray(p, p + l);
    if (typeof SharedArrayBuffer !== 'undefined' && view.buffer instanceof SharedArrayBuffer) {
      return decoder.decode(new Uint8Array(view));
    }
    return decoder.decode(view);
  }

  _readIovs(u8, dv, iovsPtr, iovsLen) {
    const p = iovsPtr >>> 0;
    const count = iovsLen >>> 0;
    if (!this._checkRangeBytes(p, count * 8, u8.byteLength)) return null;
    const iovs = new Array(count);
    for (let i = 0; i < count; i++) {
      const bufPtr = dv.getUint32(p + i * 8, true);
      const bufLen = dv.getUint32(p + i * 8 + 4, true);
      if (!this._checkRange(bufPtr, bufLen, u8.byteLength)) return null;
      iovs[i] = { ptr: bufPtr, len: bufLen };
    }
    return iovs;
  }

  _hasRights(entry, required) {
    return (entry.rightsBase & required) === required;
  }

  _isAncestorOrSelf(ancestor, node) {
    let cur = node;
    for (;;) {
      if (cur === ancestor) return true;
      if (!cur || !cur.parent || cur.parent === cur) return false;
      cur = cur.parent;
    }
  }

  _getDirEntry(fd) {
    const entry = this._fds.get(fd >>> 0);
    if (!entry) return { errno: WASI_ERRNO.BADF };
    if (entry.kind !== 'dir') return { errno: WASI_ERRNO.NOTDIR };
    return { errno: WASI_ERRNO.SUCCESS, entry };
  }

  // -------------------------------------------------------------------------------------------------------------
  // WASI Preview 1 import object (`wasi_snapshot_preview1`)

  getImports() {
    const self = this;

    const wasi = {
      args_sizes_get(argcPtr, argvBufSizePtr) {
        const { u8, dv } = self._mem();
        const ap = argcPtr >>> 0;
        const bp = argvBufSizePtr >>> 0;
        if (!self._checkRange(ap, 4, u8.byteLength) || !self._checkRange(bp, 4, u8.byteLength)) {
          return WASI_ERRNO.FAULT;
        }
        let total = 0;
        for (let i = 0; i < self.args.length; i++) {
          total += encoder.encode(self.args[i]).byteLength + 1;
        }
        dv.setUint32(ap, self.args.length, true);
        dv.setUint32(bp, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      args_get(argvPtr, argvBufPtr) {
        const { u8, dv } = self._mem();
        const ap = argvPtr >>> 0;
        const bp = argvBufPtr >>> 0;
        const encoded = new Array(self.args.length);
        let totalBuf = 0;
        for (let i = 0; i < self.args.length; i++) {
          encoded[i] = encoder.encode(self.args[i]);
          totalBuf += encoded[i].byteLength + 1;
        }
        if (
          !self._checkRangeBytes(ap, self.args.length * 4, u8.byteLength) ||
          !self._checkRangeBytes(bp, totalBuf, u8.byteLength)
        ) {
          return WASI_ERRNO.FAULT;
        }
        let bufOff = bp;
        for (let i = 0; i < encoded.length; i++) {
          dv.setUint32(ap + i * 4, bufOff, true);
          const bytes = encoded[i];
          u8.set(bytes, bufOff);
          u8[bufOff + bytes.byteLength] = 0;
          bufOff += bytes.byteLength + 1;
        }
        return WASI_ERRNO.SUCCESS;
      },

      environ_sizes_get(countPtr, bufSizePtr) {
        const { u8, dv } = self._mem();
        const cp = countPtr >>> 0;
        const bp = bufSizePtr >>> 0;
        if (!self._checkRange(cp, 4, u8.byteLength) || !self._checkRange(bp, 4, u8.byteLength)) {
          return WASI_ERRNO.FAULT;
        }
        let total = 0;
        for (let i = 0; i < self.env.length; i++) {
          total += encoder.encode(self.env[i]).byteLength + 1;
        }
        dv.setUint32(cp, self.env.length, true);
        dv.setUint32(bp, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      environ_get(environPtr, environBufPtr) {
        const { u8, dv } = self._mem();
        const ep = environPtr >>> 0;
        const bp = environBufPtr >>> 0;
        const encoded = new Array(self.env.length);
        let totalBuf = 0;
        for (let i = 0; i < self.env.length; i++) {
          encoded[i] = encoder.encode(self.env[i]);
          totalBuf += encoded[i].byteLength + 1;
        }
        if (
          !self._checkRangeBytes(ep, self.env.length * 4, u8.byteLength) ||
          !self._checkRangeBytes(bp, totalBuf, u8.byteLength)
        ) {
          return WASI_ERRNO.FAULT;
        }
        let bufOff = bp;
        for (let i = 0; i < encoded.length; i++) {
          dv.setUint32(ep + i * 4, bufOff, true);
          const bytes = encoded[i];
          u8.set(bytes, bufOff);
          u8[bufOff + bytes.byteLength] = 0;
          bufOff += bytes.byteLength + 1;
        }
        return WASI_ERRNO.SUCCESS;
      },

      clock_res_get(clockId, resPtr) {
        const { u8, dv } = self._mem();
        const cid = clockId >>> 0;
        const rp = resPtr >>> 0;
        if (!self._checkRange(rp, 8, u8.byteLength)) return WASI_ERRNO.FAULT;
        if (cid === 0 || cid === 1 || cid === 2 || cid === 3) {
          dv.setBigUint64(rp, 1000000n, true);
          return WASI_ERRNO.SUCCESS;
        }
        return WASI_ERRNO.INVAL;
      },

      clock_time_get(clockId, _precision, timePtr) {
        const { u8, dv } = self._mem();
        const cid = clockId >>> 0;
        const tp = timePtr >>> 0;
        if (!self._checkRange(tp, 8, u8.byteLength)) return WASI_ERRNO.FAULT;
        if (cid === 0) {
          dv.setBigUint64(tp, nowNs(), true);
          return WASI_ERRNO.SUCCESS;
        }
        if (cid === 1 || cid === 2 || cid === 3) {
          const ms = typeof performance !== 'undefined' && performance.now ? performance.now() : Date.now();
          dv.setBigUint64(tp, BigInt(Math.floor(ms * 1e6)), true);
          return WASI_ERRNO.SUCCESS;
        }
        return WASI_ERRNO.INVAL;
      },

      fd_advise(fd, offset, len, advice) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_ADVISE)) return WASI_ERRNO.NOTCAPABLE;
        const offBig = toBigIntU64(offset);
        const lenBig = toBigIntU64(len);
        const adv = advice >>> 0;
        if (offBig === null || lenBig === null || adv > 5) return WASI_ERRNO.INVAL;
        return WASI_ERRNO.SUCCESS;
      },

      fd_allocate(fd, offset, len) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_ALLOCATE)) return WASI_ERRNO.NOTCAPABLE;
        if (entry.kind !== 'file') return WASI_ERRNO.BADF;
        if (entry.node.readOnly) return WASI_ERRNO.ACCES;
        const offBig = toBigIntU64(offset);
        const lenBig = toBigIntU64(len);
        if (offBig === null || lenBig === null) return WASI_ERRNO.INVAL;
        const endBig = offBig + lenBig;
        if (endBig > BigInt(entry.node.maxFileSize)) return WASI_ERRNO.FBIG;
        if (endBig > BigInt(entry.node.size)) {
          return entry.node.truncate(endBig);
        }
        return WASI_ERRNO.SUCCESS;
      },

      fd_close(fd) {
        const f = fd >>> 0;
        if (!self._fds.has(f)) return WASI_ERRNO.BADF;
        self._fds.delete(f);
        return WASI_ERRNO.SUCCESS;
      },

      fd_datasync(fd) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_DATASYNC)) return WASI_ERRNO.NOTCAPABLE;
        return WASI_ERRNO.SUCCESS;
      },

      fd_sync(fd) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_SYNC)) return WASI_ERRNO.NOTCAPABLE;
        return WASI_ERRNO.SUCCESS;
      },

      fd_fdstat_get(fd, statPtr) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        const { u8, dv } = self._mem();
        const sp = statPtr >>> 0;
        if (!self._checkRange(sp, 24, u8.byteLength)) return WASI_ERRNO.FAULT;
        dv.setUint8(sp + 0, entry.filetype);
        dv.setUint8(sp + 1, 0);
        dv.setUint16(sp + 2, entry.flags & 0xFFFF, true);
        dv.setUint32(sp + 4, 0, true);
        dv.setBigUint64(sp + 8, entry.rightsBase, true);
        dv.setBigUint64(sp + 16, entry.rightsInheriting, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_fdstat_set_flags(fd, flags) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_FDSTAT_SET_FLAGS)) return WASI_ERRNO.NOTCAPABLE;
        entry.flags = flags & 0xFFFF;
        return WASI_ERRNO.SUCCESS;
      },

      fd_fdstat_set_rights(fd, fsRightsBase, fsRightsInheriting) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        const base = toBigIntRights(fsRightsBase);
        const inh = toBigIntRights(fsRightsInheriting);
        if (base === null || inh === null) return WASI_ERRNO.INVAL;
        if ((base & ~entry.rightsBase) !== 0n || (inh & ~entry.rightsInheriting) !== 0n) {
          return WASI_ERRNO.NOTCAPABLE;
        }
        entry.rightsBase = base;
        entry.rightsInheriting = inh;
        return WASI_ERRNO.SUCCESS;
      },

      fd_filestat_get(fd, statPtr) {
        const f = fd >>> 0;
        const entry = self._fds.get(f);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_FILESTAT_GET)) return WASI_ERRNO.NOTCAPABLE;
        const { u8, dv } = self._mem();
        const sp = statPtr >>> 0;
        if (!self._checkRange(sp, 64, u8.byteLength)) return WASI_ERRNO.FAULT;
        if (entry.kind === 'stdin' || entry.kind === 'stdout' || entry.kind === 'stderr') {
          dv.setBigUint64(sp + 0, 0n, true);
          dv.setBigUint64(sp + 8, BigInt(f), true);
          dv.setUint8(sp + 16, WASI_FILETYPE.CHARACTER_DEVICE);
          dv.setUint8(sp + 17, 0);
          dv.setUint16(sp + 18, 0, true);
          dv.setUint32(sp + 20, 0, true);
          dv.setBigUint64(sp + 24, 1n, true);
          dv.setBigUint64(sp + 32, 0n, true);
          dv.setBigUint64(sp + 40, 0n, true);
          dv.setBigUint64(sp + 48, 0n, true);
          dv.setBigUint64(sp + 56, 0n, true);
          return WASI_ERRNO.SUCCESS;
        }
        self._writeFilestat(dv, sp, entry.node);
        return WASI_ERRNO.SUCCESS;
      },

      fd_filestat_set_size(fd, size) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_FILESTAT_SET_SIZE)) return WASI_ERRNO.NOTCAPABLE;
        if (entry.kind === 'dir') return WASI_ERRNO.ISDIR;
        if (entry.kind !== 'file') return WASI_ERRNO.BADF;
        const szBig = toBigIntU64(size);
        if (szBig === null) return WASI_ERRNO.INVAL;
        return entry.node.truncate(szBig);
      },

      fd_filestat_set_times(fd, atim, mtim, fstFlags) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_FILESTAT_SET_TIMES)) return WASI_ERRNO.NOTCAPABLE;
        const fl = fstFlags >>> 0;
        if (((fl & 1) && (fl & 2)) || ((fl & 4) && (fl & 8))) return WASI_ERRNO.INVAL;
        const aBig = (fl & 1) ? toBigIntU64(atim) : 0n;
        const mBig = (fl & 4) ? toBigIntU64(mtim) : 0n;
        if (aBig === null || mBig === null) return WASI_ERRNO.INVAL;
        if (entry.node) {
          const now = nowNs();
          if (fl & 1) entry.node.atim = aBig;
          if (fl & 2) entry.node.atim = now;
          if (fl & 4) entry.node.mtim = mBig;
          if (fl & 8) entry.node.mtim = now;
        }
        return WASI_ERRNO.SUCCESS;
      },

      fd_prestat_get(fd, prestatPtr) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry || entry.preopenPath === undefined) return WASI_ERRNO.BADF;
        const { u8, dv } = self._mem();
        const pp = prestatPtr >>> 0;
        if (!self._checkRange(pp, 8, u8.byteLength)) return WASI_ERRNO.FAULT;
        dv.setUint8(pp + 0, 0); // PREOPENTYPE_DIR
        dv.setUint8(pp + 1, 0);
        dv.setUint16(pp + 2, 0, true);
        dv.setUint32(pp + 4, entry.preopenBytes.byteLength, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_prestat_dir_name(fd, pathPtr, pathLen) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry || entry.preopenPath === undefined) return WASI_ERRNO.BADF;
        const { u8 } = self._mem();
        const pp = pathPtr >>> 0;
        const pl = pathLen >>> 0;
        if (!self._checkRange(pp, pl, u8.byteLength)) return WASI_ERRNO.FAULT;
        if (pl < entry.preopenBytes.byteLength) return WASI_ERRNO.NAMETOOLONG;
        u8.set(entry.preopenBytes, pp);
        return WASI_ERRNO.SUCCESS;
      },

      fd_read(fd, iovsPtr, iovsLen, nreadPtr) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_READ)) return WASI_ERRNO.NOTCAPABLE;
        if (entry.kind === 'dir') return WASI_ERRNO.ISDIR;
        if (entry.kind !== 'stdin' && entry.kind !== 'file') return WASI_ERRNO.BADF;
        const { u8, dv } = self._mem();
        const nrp = nreadPtr >>> 0;
        if (!self._checkRange(nrp, 4, u8.byteLength)) return WASI_ERRNO.FAULT;
        const iovs = self._readIovs(u8, dv, iovsPtr, iovsLen);
        if (!iovs) return WASI_ERRNO.FAULT;

        let total = 0;
        if (entry.kind === 'stdin') {
          for (let i = 0; i < iovs.length; i++) {
            const { ptr, len } = iovs[i];
            const avail = Math.min(len, self._stdinBytes.byteLength - self._stdinPos);
            if (avail > 0) {
              u8.set(self._stdinBytes.subarray(self._stdinPos, self._stdinPos + avail), ptr);
              self._stdinPos += avail;
              total += avail;
            }
            if (avail < len) break;
          }
          dv.setUint32(nrp, total, true);
          return WASI_ERRNO.SUCCESS;
        }

        for (let i = 0; i < iovs.length; i++) {
          const { ptr, len } = iovs[i];
          if (len === 0) continue;
          const n = entry.node.readAt(entry.pos, u8.subarray(ptr, ptr + len));
          entry.pos += BigInt(n);
          total += n;
          if (n < len) break;
        }
        dv.setUint32(nrp, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_pread(fd, iovsPtr, iovsLen, offset, nreadPtr) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_READ | WASI_RIGHTS.FD_SEEK)) return WASI_ERRNO.NOTCAPABLE;
        if (entry.kind === 'dir') return WASI_ERRNO.ISDIR;
        if (entry.kind !== 'file') return WASI_ERRNO.SPIPE;
        const offBig = toBigIntU64(offset);
        if (offBig === null) return WASI_ERRNO.INVAL;
        const { u8, dv } = self._mem();
        const nrp = nreadPtr >>> 0;
        if (!self._checkRange(nrp, 4, u8.byteLength)) return WASI_ERRNO.FAULT;
        const iovs = self._readIovs(u8, dv, iovsPtr, iovsLen);
        if (!iovs) return WASI_ERRNO.FAULT;

        let pos = offBig;
        let total = 0;
        for (let i = 0; i < iovs.length; i++) {
          const { ptr, len } = iovs[i];
          if (len === 0) continue;
          const n = entry.node.readAt(pos, u8.subarray(ptr, ptr + len));
          pos += BigInt(n);
          total += n;
          if (n < len) break;
        }
        dv.setUint32(nrp, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_write(fd, iovsPtr, iovsLen, nwrittenPtr) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_WRITE)) return WASI_ERRNO.NOTCAPABLE;
        if (entry.kind === 'dir') return WASI_ERRNO.ISDIR;
        if (entry.kind !== 'stdout' && entry.kind !== 'stderr' && entry.kind !== 'file') {
          return WASI_ERRNO.BADF;
        }
        if (entry.kind === 'file' && entry.node.readOnly) return WASI_ERRNO.ACCES;

        const { u8, dv } = self._mem();
        const nwp = nwrittenPtr >>> 0;
        if (!self._checkRange(nwp, 4, u8.byteLength)) return WASI_ERRNO.FAULT;
        const iovs = self._readIovs(u8, dv, iovsPtr, iovsLen);
        if (!iovs) return WASI_ERRNO.FAULT;

        let total = 0;
        if (entry.kind === 'stdout' || entry.kind === 'stderr') {
          const sink = entry.kind === 'stdout' ? self._stdoutSink : self._stderrSink;
          const cb = entry.kind === 'stdout' ? self._onStdout : self._onStderr;
          const cbChunks = cb ? [] : null;
          for (let i = 0; i < iovs.length; i++) {
            const { ptr, len } = iovs[i];
            if (len === 0) continue;
            const chunk = u8.subarray(ptr, ptr + len);
            sink.append(chunk);
            if (cbChunks) cbChunks.push(chunk.slice());
            total += len;
          }
          dv.setUint32(nwp, total, true);
          if (cbChunks) {
            for (let i = 0; i < cbChunks.length; i++) {
              cb(cbChunks[i]);
            }
          }
          return WASI_ERRNO.SUCCESS;
        }

        const startPos = (entry.flags & WASI_FDFLAGS.APPEND) !== 0 ? BigInt(entry.node.size) : entry.pos;
        let totalLenBig = 0n;
        for (let i = 0; i < iovs.length; i++) {
          totalLenBig += BigInt(iovs[i].len);
        }
        if (totalLenBig > 0n) {
          const endBig = startPos + totalLenBig;
          if (endBig > BigInt(entry.node.maxFileSize)) return WASI_ERRNO.FBIG;
          const capErr = entry.node._ensureCapacity(Number(endBig));
          if (capErr !== WASI_ERRNO.SUCCESS) return capErr;
        }

        let pos = startPos;
        for (let i = 0; i < iovs.length; i++) {
          const { ptr, len } = iovs[i];
          if (len === 0) continue;
          const err = entry.node.writeAt(pos, u8.subarray(ptr, ptr + len));
          if (err !== WASI_ERRNO.SUCCESS) return err;
          pos += BigInt(len);
          total += len;
        }
        entry.pos = pos;
        dv.setUint32(nwp, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_pwrite(fd, iovsPtr, iovsLen, offset, nwrittenPtr) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_WRITE | WASI_RIGHTS.FD_SEEK)) return WASI_ERRNO.NOTCAPABLE;
        if (entry.kind === 'dir') return WASI_ERRNO.ISDIR;
        if (entry.kind !== 'file') return WASI_ERRNO.SPIPE;
        if (entry.node.readOnly) return WASI_ERRNO.ACCES;
        const offBig = toBigIntU64(offset);
        if (offBig === null) return WASI_ERRNO.INVAL;

        const { u8, dv } = self._mem();
        const nwp = nwrittenPtr >>> 0;
        if (!self._checkRange(nwp, 4, u8.byteLength)) return WASI_ERRNO.FAULT;
        const iovs = self._readIovs(u8, dv, iovsPtr, iovsLen);
        if (!iovs) return WASI_ERRNO.FAULT;

        let totalLenBig = 0n;
        for (let i = 0; i < iovs.length; i++) {
          totalLenBig += BigInt(iovs[i].len);
        }
        if (totalLenBig > 0n) {
          const endBig = offBig + totalLenBig;
          if (endBig > BigInt(entry.node.maxFileSize)) return WASI_ERRNO.FBIG;
          const capErr = entry.node._ensureCapacity(Number(endBig));
          if (capErr !== WASI_ERRNO.SUCCESS) return capErr;
        }

        let pos = offBig;
        let total = 0;
        for (let i = 0; i < iovs.length; i++) {
          const { ptr, len } = iovs[i];
          if (len === 0) continue;
          const err = entry.node.writeAt(pos, u8.subarray(ptr, ptr + len));
          if (err !== WASI_ERRNO.SUCCESS) return err;
          pos += BigInt(len);
          total += len;
        }
        dv.setUint32(nwp, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_seek(fd, offset, whence, newoffsetPtr) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        const delta = toBigIntI64(offset);
        if (delta === null) return WASI_ERRNO.INVAL;
        const w = whence >>> 0;
        const required = (delta === 0n && w === WASI_WHENCE.CUR) ? WASI_RIGHTS.FD_TELL : WASI_RIGHTS.FD_SEEK;
        if (!self._hasRights(entry, required)) return WASI_ERRNO.NOTCAPABLE;
        if (entry.kind !== 'file') return WASI_ERRNO.SPIPE;
        const { u8, dv } = self._mem();
        const np = newoffsetPtr >>> 0;
        if (!self._checkRange(np, 8, u8.byteLength)) return WASI_ERRNO.FAULT;

        let next;
        if (w === WASI_WHENCE.SET) {
          next = delta;
        } else if (w === WASI_WHENCE.CUR) {
          next = entry.pos + delta;
        } else if (w === WASI_WHENCE.END) {
          next = BigInt(entry.node.size) + delta;
        } else {
          return WASI_ERRNO.INVAL;
        }
        if (next < 0n || next > MAX_U64) return WASI_ERRNO.INVAL;
        entry.pos = next;
        dv.setBigUint64(np, entry.pos, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_tell(fd, offsetPtr) {
        const entry = self._fds.get(fd >>> 0);
        if (!entry) return WASI_ERRNO.BADF;
        if (!self._hasRights(entry, WASI_RIGHTS.FD_TELL)) return WASI_ERRNO.NOTCAPABLE;
        if (entry.kind !== 'file') return WASI_ERRNO.SPIPE;
        const { u8, dv } = self._mem();
        const op = offsetPtr >>> 0;
        if (!self._checkRange(op, 8, u8.byteLength)) return WASI_ERRNO.FAULT;
        dv.setBigUint64(op, entry.pos, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_readdir(fd, bufPtr, bufLen, cookie, bufusedPtr) {
        const d = self._getDirEntry(fd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        if (!self._hasRights(d.entry, WASI_RIGHTS.FD_READDIR)) return WASI_ERRNO.NOTCAPABLE;
        const cookieBig = toBigIntU64(cookie);
        if (cookieBig === null) return WASI_ERRNO.INVAL;
        const { u8, dv } = self._mem();
        const bp = bufPtr >>> 0;
        const bl = bufLen >>> 0;
        const bup = bufusedPtr >>> 0;
        if (!self._checkRange(bp, bl, u8.byteLength) || !self._checkRange(bup, 4, u8.byteLength)) {
          return WASI_ERRNO.FAULT;
        }

        const dir = d.entry.node;
        // Build directory entry list: '.', '..', followed by child entries.
        const items = [
          { name: '.', node: dir },
          { name: '..', node: dir.parent },
        ];
        for (const [name, node] of dir.entries.entries()) {
          items.push({ name, node });
        }

        if (cookieBig >= BigInt(items.length)) {
          dv.setUint32(bup, 0, true);
          return WASI_ERRNO.SUCCESS;
        }

        const start = Number(cookieBig);
        let written = 0;
        const tmp = new Uint8Array(24);
        const tmpDv = new DataView(tmp.buffer);

        for (let idx = start; idx < items.length; idx++) {
          const { name, node } = items[idx];
          const nameBytes = encoder.encode(name);
          const recLen = 24 + nameBytes.byteLength;
          tmpDv.setBigUint64(0, BigInt(idx + 1), true); // d_next
          tmpDv.setBigUint64(8, node.ino, true); // d_ino
          tmpDv.setUint32(16, nameBytes.byteLength, true); // d_namlen
          tmpDv.setUint8(20, node.type); // d_type
          tmpDv.setUint8(21, 0);
          tmpDv.setUint16(22, 0, true);

          const avail = bl - written;
          if (avail <= 0) break;
          if (recLen <= avail) {
            u8.set(tmp, bp + written);
            u8.set(nameBytes, bp + written + 24);
            written += recLen;
          } else {
            // WASI Preview 1 truncation contract: fill remaining bytes up to bufLen so caller retries.
            const hdrCopy = Math.min(24, avail);
            u8.set(tmp.subarray(0, hdrCopy), bp + written);
            const nameCopy = avail - hdrCopy;
            if (nameCopy > 0) {
              u8.set(nameBytes.subarray(0, nameCopy), bp + written + hdrCopy);
            }
            written = bl;
            break;
          }
        }

        dv.setUint32(bup, written, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_renumber(from, to) {
        const f = from >>> 0;
        const t = to >>> 0;
        const entry = self._fds.get(f);
        if (!entry) return WASI_ERRNO.BADF;
        self._fds.delete(f);
        self._fds.set(t, entry);
        return WASI_ERRNO.SUCCESS;
      },

      path_open(dirfd, dirflags, pathPtr, pathLen, oflags, fsRightsBase, fsRightsInheriting, fdflags, openedFdPtr) {
        const d = self._getDirEntry(dirfd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;

        const dfl = dirflags >>> 0;
        const ofl = oflags >>> 0;
        const ffl = fdflags >>> 0;
        const reqBase = toBigIntRights(fsRightsBase);
        const reqInh = toBigIntRights(fsRightsInheriting);
        if (reqBase === null || reqInh === null) return WASI_ERRNO.INVAL;

        const followSymlink = (dfl & WASI_LOOKUPFLAGS.SYMLINK_FOLLOW) !== 0;
        const wantCreate = (ofl & WASI_OFLAGS.CREAT) !== 0;
        const wantDir = (ofl & WASI_OFLAGS.DIRECTORY) !== 0;
        const wantExcl = (ofl & WASI_OFLAGS.EXCL) !== 0;
        const wantTrunc = (ofl & WASI_OFLAGS.TRUNC) !== 0;

        let neededDirRights = WASI_RIGHTS.PATH_OPEN;
        if (wantCreate) neededDirRights |= WASI_RIGHTS.PATH_CREATE_FILE;
        if (wantTrunc) neededDirRights |= WASI_RIGHTS.PATH_FILESTAT_SET_SIZE;
        if (!self._hasRights(d.entry, neededDirRights)) return WASI_ERRNO.NOTCAPABLE;

        if ((ffl & WASI_FDFLAGS.DSYNC) !== 0 && (d.entry.rightsInheriting & WASI_RIGHTS.FD_DATASYNC) === 0n) {
          return WASI_ERRNO.NOTCAPABLE;
        }
        if (
          (ffl & (WASI_FDFLAGS.SYNC | WASI_FDFLAGS.RSYNC)) !== 0 &&
          (d.entry.rightsInheriting & WASI_RIGHTS.FD_SYNC) === 0n
        ) {
          return WASI_ERRNO.NOTCAPABLE;
        }

        const { u8, dv } = self._mem();
        const ofp = openedFdPtr >>> 0;
        if (!self._checkRange(ofp, 4, u8.byteLength)) return WASI_ERRNO.FAULT;
        const rawPath = self._readGuestString(u8, pathPtr, pathLen);
        if (rawPath === null) return WASI_ERRNO.FAULT;

        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: followSymlink && !wantExcl,
          wantParent: wantCreate,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;

        let node = res.node;
        if (node) {
          if (wantCreate && wantExcl) return WASI_ERRNO.EXIST;
          if (node.type === WASI_FILETYPE.SYMBOLIC_LINK) return WASI_ERRNO.LOOP;
          if (wantDir && node.type !== WASI_FILETYPE.DIRECTORY) return WASI_ERRNO.NOTDIR;
          if (node.type === WASI_FILETYPE.DIRECTORY) {
            if (wantTrunc) return WASI_ERRNO.ISDIR;
            if (!wantDir && (reqBase & WASI_RIGHTS.FD_WRITE) !== 0n && (reqBase & WASI_RIGHTS.FD_READDIR) === 0n) {
              return WASI_ERRNO.ISDIR;
            }
            const effBase = reqBase & ALL_DIR_RIGHTS;
            const effInh = reqInh & ALL_DIR_RIGHTS;
            if ((effBase & ~d.entry.rightsInheriting) !== 0n || (effInh & ~d.entry.rightsInheriting) !== 0n) {
              return WASI_ERRNO.NOTCAPABLE;
            }
            const fd = self._allocFd({
              kind: 'dir',
              node,
              filetype: WASI_FILETYPE.DIRECTORY,
              flags: ffl & 0xFFFF,
              rightsBase: effBase & d.entry.rightsInheriting,
              rightsInheriting: effInh & d.entry.rightsInheriting,
            });
            dv.setUint32(ofp, fd, true);
            return WASI_ERRNO.SUCCESS;
          }
          // Regular file
          const effFileBase = reqBase & ALL_FILE_RIGHTS;
          if ((effFileBase & ~d.entry.rightsInheriting) !== 0n) {
            return WASI_ERRNO.NOTCAPABLE;
          }
          const wantsWrite = wantTrunc || (effFileBase & WASI_RIGHTS.FD_WRITE) !== 0n;
          if (node.readOnly && wantsWrite) {
            return WASI_ERRNO.ACCES;
          }
          if (wantTrunc) {
            const err = node.truncate(0n);
            if (err !== WASI_ERRNO.SUCCESS) return err;
          }
        } else {
          if (!wantCreate) return WASI_ERRNO.NOENT;
          if (wantDir || res.trailingSlash) return WASI_ERRNO.NOENT;
          if (!res.parent || !res.name) return WASI_ERRNO.INVAL;
          const effFileBase = reqBase & ALL_FILE_RIGHTS;
          if ((effFileBase & ~d.entry.rightsInheriting) !== 0n) {
            return WASI_ERRNO.NOTCAPABLE;
          }
          node = new VfsFile(self._nextIno++, null, { readOnly: false, maxFileSize: self.maxFileSize });
          res.parent.entries.set(res.name, node);
          res.parent.mtim = nowNs();
        }

        const maxRights = node.readOnly ? READONLY_FILE_RIGHTS : ALL_FILE_RIGHTS;
        const fd = self._allocFd({
          kind: 'file',
          node,
          pos: 0n,
          filetype: WASI_FILETYPE.REGULAR_FILE,
          flags: ffl & 0xFFFF,
          rightsBase: reqBase & d.entry.rightsInheriting & maxRights,
          rightsInheriting: 0n,
        });
        dv.setUint32(ofp, fd, true);
        return WASI_ERRNO.SUCCESS;
      },

      path_filestat_get(dirfd, flags, pathPtr, pathLen, bufPtr) {
        const d = self._getDirEntry(dirfd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        if (!self._hasRights(d.entry, WASI_RIGHTS.PATH_FILESTAT_GET)) return WASI_ERRNO.NOTCAPABLE;
        const { u8, dv } = self._mem();
        const bp = bufPtr >>> 0;
        if (!self._checkRange(bp, 64, u8.byteLength)) return WASI_ERRNO.FAULT;
        const rawPath = self._readGuestString(u8, pathPtr, pathLen);
        if (rawPath === null) return WASI_ERRNO.FAULT;
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: ((flags >>> 0) & WASI_LOOKUPFLAGS.SYMLINK_FOLLOW) !== 0,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;
        self._writeFilestat(dv, bp, res.node);
        return WASI_ERRNO.SUCCESS;
      },

      path_filestat_set_times(dirfd, flags, pathPtr, pathLen, atim, mtim, fstFlags) {
        const d = self._getDirEntry(dirfd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        if (!self._hasRights(d.entry, WASI_RIGHTS.PATH_FILESTAT_SET_TIMES)) return WASI_ERRNO.NOTCAPABLE;
        const fl = fstFlags >>> 0;
        if (((fl & 1) && (fl & 2)) || ((fl & 4) && (fl & 8))) return WASI_ERRNO.INVAL;
        const aBig = (fl & 1) ? toBigIntU64(atim) : 0n;
        const mBig = (fl & 4) ? toBigIntU64(mtim) : 0n;
        if (aBig === null || mBig === null) return WASI_ERRNO.INVAL;
        const { u8 } = self._mem();
        const rawPath = self._readGuestString(u8, pathPtr, pathLen);
        if (rawPath === null) return WASI_ERRNO.FAULT;
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: ((flags >>> 0) & WASI_LOOKUPFLAGS.SYMLINK_FOLLOW) !== 0,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;
        const now = nowNs();
        if (fl & 1) res.node.atim = aBig;
        if (fl & 2) res.node.atim = now;
        if (fl & 4) res.node.mtim = mBig;
        if (fl & 8) res.node.mtim = now;
        return WASI_ERRNO.SUCCESS;
      },

      path_create_directory(dirfd, pathPtr, pathLen) {
        const d = self._getDirEntry(dirfd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        if (!self._hasRights(d.entry, WASI_RIGHTS.PATH_CREATE_DIRECTORY)) return WASI_ERRNO.NOTCAPABLE;
        const { u8 } = self._mem();
        const rawPath = self._readGuestString(u8, pathPtr, pathLen);
        if (rawPath === null) return WASI_ERRNO.FAULT;
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: false,
          followFinalSymlinkOnTrailingSlash: false,
          wantParent: true,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;
        if (res.node) return WASI_ERRNO.EXIST;
        if (!res.parent || !res.name) return WASI_ERRNO.INVAL;
        const dir = new VfsDir(self._nextIno++, res.parent);
        res.parent.entries.set(res.name, dir);
        res.parent.nlink++;
        res.parent.mtim = nowNs();
        return WASI_ERRNO.SUCCESS;
      },

      path_remove_directory(dirfd, pathPtr, pathLen) {
        const d = self._getDirEntry(dirfd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        if (!self._hasRights(d.entry, WASI_RIGHTS.PATH_REMOVE_DIRECTORY)) return WASI_ERRNO.NOTCAPABLE;
        const { u8 } = self._mem();
        const rawPath = self._readGuestString(u8, pathPtr, pathLen);
        if (rawPath === null) return WASI_ERRNO.FAULT;
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: false,
          followFinalSymlinkOnTrailingSlash: false,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;
        if (res.node.type !== WASI_FILETYPE.DIRECTORY) return WASI_ERRNO.NOTDIR;
        if (res.node.entries.size > 0) return WASI_ERRNO.NOTEMPTY;
        if (!res.name || res.node === self.root) return WASI_ERRNO.INVAL;
        res.parent.entries.delete(res.name);
        res.parent.nlink--;
        res.parent.mtim = nowNs();
        return WASI_ERRNO.SUCCESS;
      },

      path_unlink_file(dirfd, pathPtr, pathLen) {
        const d = self._getDirEntry(dirfd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        if (!self._hasRights(d.entry, WASI_RIGHTS.PATH_UNLINK_FILE)) return WASI_ERRNO.NOTCAPABLE;
        const { u8 } = self._mem();
        const rawPath = self._readGuestString(u8, pathPtr, pathLen);
        if (rawPath === null) return WASI_ERRNO.FAULT;
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: false,
          followFinalSymlinkOnTrailingSlash: false,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;
        if (res.node.type === WASI_FILETYPE.DIRECTORY) return WASI_ERRNO.ISDIR;
        if (!res.name) return WASI_ERRNO.INVAL;
        res.parent.entries.delete(res.name);
        if (res.node.nlink > 0n) res.node.nlink--;
        res.parent.mtim = nowNs();
        return WASI_ERRNO.SUCCESS;
      },

      path_rename(oldFd, oldPathPtr, oldPathLen, newFd, newPathPtr, newPathLen) {
        const oldD = self._getDirEntry(oldFd);
        if (oldD.errno !== WASI_ERRNO.SUCCESS) return oldD.errno;
        const newD = self._getDirEntry(newFd);
        if (newD.errno !== WASI_ERRNO.SUCCESS) return newD.errno;
        if (
          !self._hasRights(oldD.entry, WASI_RIGHTS.PATH_RENAME_SOURCE) ||
          !self._hasRights(newD.entry, WASI_RIGHTS.PATH_RENAME_TARGET)
        ) {
          return WASI_ERRNO.NOTCAPABLE;
        }

        const { u8 } = self._mem();
        const oldPath = self._readGuestString(u8, oldPathPtr, oldPathLen);
        const newPath = self._readGuestString(u8, newPathPtr, newPathLen);
        if (oldPath === null || newPath === null) return WASI_ERRNO.FAULT;

        const src = self._resolvePath(oldD.entry.node, oldPath, {
          followFinalSymlink: false,
          followFinalSymlinkOnTrailingSlash: false,
          sandboxRoot: oldD.entry.node,
        });
        if (src.errno !== WASI_ERRNO.SUCCESS) return src.errno;
        if (!src.name || src.node === self.root) return WASI_ERRNO.INVAL;

        const dst = self._resolvePath(newD.entry.node, newPath, {
          followFinalSymlink: false,
          followFinalSymlinkOnTrailingSlash: false,
          wantParent: true,
          sandboxRoot: newD.entry.node,
        });
        if (dst.errno !== WASI_ERRNO.SUCCESS) return dst.errno;
        if (!dst.parent || !dst.name) return WASI_ERRNO.INVAL;
        if (src.node.type !== WASI_FILETYPE.DIRECTORY && dst.trailingSlash) {
          return WASI_ERRNO.NOTDIR;
        }

        if (src.node.type === WASI_FILETYPE.DIRECTORY && self._isAncestorOrSelf(src.node, dst.parent)) {
          return WASI_ERRNO.INVAL;
        }

        if (dst.node === src.node) {
          return WASI_ERRNO.SUCCESS;
        }

        if (dst.node) {
          if (src.node.type === WASI_FILETYPE.DIRECTORY && dst.node.type !== WASI_FILETYPE.DIRECTORY) {
            return WASI_ERRNO.NOTDIR;
          }
          if (src.node.type !== WASI_FILETYPE.DIRECTORY && dst.node.type === WASI_FILETYPE.DIRECTORY) {
            return WASI_ERRNO.ISDIR;
          }
          if (dst.node.type === WASI_FILETYPE.DIRECTORY && dst.node.entries.size > 0) {
            return WASI_ERRNO.NOTEMPTY;
          }
        }

        const replacingDir = Boolean(dst.node && dst.node.type === WASI_FILETYPE.DIRECTORY);
        src.parent.entries.delete(src.name);
        dst.parent.entries.set(dst.name, src.node);
        if (src.node.type === WASI_FILETYPE.DIRECTORY) {
          if (src.parent !== dst.parent) {
            if (src.parent.nlink > 2n) src.parent.nlink--;
            if (!replacingDir) dst.parent.nlink++;
          } else if (replacingDir && dst.parent.nlink > 2n) {
            dst.parent.nlink--;
          }
          src.node.parent = dst.parent;
        } else if (dst.node && dst.node.nlink > 0n) {
          dst.node.nlink--;
        }
        const t = nowNs();
        src.parent.mtim = t;
        dst.parent.mtim = t;
        return WASI_ERRNO.SUCCESS;
      },

      path_link(oldFd, oldFlags, oldPathPtr, oldPathLen, newFd, newPathPtr, newPathLen) {
        const oldD = self._getDirEntry(oldFd);
        if (oldD.errno !== WASI_ERRNO.SUCCESS) return oldD.errno;
        const newD = self._getDirEntry(newFd);
        if (newD.errno !== WASI_ERRNO.SUCCESS) return newD.errno;
        if (
          !self._hasRights(oldD.entry, WASI_RIGHTS.PATH_LINK_SOURCE) ||
          !self._hasRights(newD.entry, WASI_RIGHTS.PATH_LINK_TARGET)
        ) {
          return WASI_ERRNO.NOTCAPABLE;
        }
        const { u8 } = self._mem();
        const oldPath = self._readGuestString(u8, oldPathPtr, oldPathLen);
        const newPath = self._readGuestString(u8, newPathPtr, newPathLen);
        if (oldPath === null || newPath === null) return WASI_ERRNO.FAULT;

        const src = self._resolvePath(oldD.entry.node, oldPath, {
          followFinalSymlink: ((oldFlags >>> 0) & WASI_LOOKUPFLAGS.SYMLINK_FOLLOW) !== 0,
          followFinalSymlinkOnTrailingSlash: false,
          sandboxRoot: oldD.entry.node,
        });
        if (src.errno !== WASI_ERRNO.SUCCESS) return src.errno;
        if (src.node.type === WASI_FILETYPE.DIRECTORY) return WASI_ERRNO.PERM;
        const dst = self._resolvePath(newD.entry.node, newPath, {
          followFinalSymlink: false,
          followFinalSymlinkOnTrailingSlash: false,
          wantParent: true,
          sandboxRoot: newD.entry.node,
        });
        if (dst.errno !== WASI_ERRNO.SUCCESS) return dst.errno;
        if (dst.trailingSlash) return WASI_ERRNO.NOTDIR;
        if (dst.node) return WASI_ERRNO.EXIST;
        if (!dst.parent || !dst.name) return WASI_ERRNO.INVAL;
        dst.parent.entries.set(dst.name, src.node);
        src.node.nlink++;
        dst.parent.mtim = nowNs();
        return WASI_ERRNO.SUCCESS;
      },

      path_symlink(oldPathPtr, oldPathLen, fd, newPathPtr, newPathLen) {
        const d = self._getDirEntry(fd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        if (!self._hasRights(d.entry, WASI_RIGHTS.PATH_SYMLINK)) return WASI_ERRNO.NOTCAPABLE;
        const { u8 } = self._mem();
        const target = self._readGuestString(u8, oldPathPtr, oldPathLen);
        const linkPath = self._readGuestString(u8, newPathPtr, newPathLen);
        if (target === null || linkPath === null) return WASI_ERRNO.FAULT;
        if (target.includes('\0') || target.length === 0) return WASI_ERRNO.INVAL;
        const dst = self._resolvePath(d.entry.node, linkPath, {
          followFinalSymlink: false,
          followFinalSymlinkOnTrailingSlash: false,
          wantParent: true,
          sandboxRoot: d.entry.node,
        });
        if (dst.errno !== WASI_ERRNO.SUCCESS) return dst.errno;
        if (dst.trailingSlash) return WASI_ERRNO.NOTDIR;
        if (dst.node) return WASI_ERRNO.EXIST;
        if (!dst.parent || !dst.name) return WASI_ERRNO.INVAL;
        dst.parent.entries.set(dst.name, new VfsSymlink(self._nextIno++, target));
        dst.parent.mtim = nowNs();
        return WASI_ERRNO.SUCCESS;
      },

      path_readlink(fd, pathPtr, pathLen, bufPtr, bufLen, bufusedPtr) {
        const d = self._getDirEntry(fd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        if (!self._hasRights(d.entry, WASI_RIGHTS.PATH_READLINK)) return WASI_ERRNO.NOTCAPABLE;
        const { u8, dv } = self._mem();
        const bp = bufPtr >>> 0;
        const bl = bufLen >>> 0;
        const bup = bufusedPtr >>> 0;
        if (!self._checkRange(bp, bl, u8.byteLength) || !self._checkRange(bup, 4, u8.byteLength)) {
          return WASI_ERRNO.FAULT;
        }
        const rawPath = self._readGuestString(u8, pathPtr, pathLen);
        if (rawPath === null) return WASI_ERRNO.FAULT;
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: false,
          followFinalSymlinkOnTrailingSlash: false,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;
        if (res.node.type !== WASI_FILETYPE.SYMBOLIC_LINK) return WASI_ERRNO.INVAL;
        const n = Math.min(bl, res.node.targetBytes.byteLength);
        u8.set(res.node.targetBytes.subarray(0, n), bp);
        dv.setUint32(bup, n, true);
        return WASI_ERRNO.SUCCESS;
      },

      poll_oneoff(inPtr, outPtr, nsubscriptions, neventsPtr) {
        const { u8, dv } = self._mem();
        const ip = inPtr >>> 0;
        const op = outPtr >>> 0;
        const count = nsubscriptions >>> 0;
        const nep = neventsPtr >>> 0;
        if (
          !self._checkRangeBytes(ip, count * 48, u8.byteLength) ||
          !self._checkRangeBytes(op, count * 32, u8.byteLength) ||
          !self._checkRange(nep, 4, u8.byteLength)
        ) {
          return WASI_ERRNO.FAULT;
        }
        // Pre-validate subscription eventtype tags before writing any output events.
        for (let i = 0; i < count; i++) {
          const tag = dv.getUint8(ip + i * 48 + 8);
          if (
            tag !== WASI_EVENTTYPE.CLOCK &&
            tag !== WASI_EVENTTYPE.FD_READ &&
            tag !== WASI_EVENTTYPE.FD_WRITE
          ) {
            return WASI_ERRNO.INVAL;
          }
        }
        let events = 0;
        for (let i = 0; i < count; i++) {
          const sub = ip + i * 48;
          const userdata = dv.getBigUint64(sub + 0, true);
          const tag = dv.getUint8(sub + 8);
          let evErrno = WASI_ERRNO.SUCCESS;
          let nbytes = 0n;
          if (tag === WASI_EVENTTYPE.CLOCK) {
            const clockId = dv.getUint32(sub + 16, true);
            if (clockId > 3) evErrno = WASI_ERRNO.INVAL;
          } else {
            const fd = dv.getUint32(sub + 16, true);
            const entry = self._fds.get(fd);
            if (!entry) {
              evErrno = WASI_ERRNO.BADF;
            } else {
              const requiredRights =
                WASI_RIGHTS.POLL_FD_READWRITE |
                (tag === WASI_EVENTTYPE.FD_READ ? WASI_RIGHTS.FD_READ : WASI_RIGHTS.FD_WRITE);
              if (!self._hasRights(entry, requiredRights)) {
                evErrno = WASI_ERRNO.NOTCAPABLE;
              } else if (tag === WASI_EVENTTYPE.FD_READ) {
                if (entry.kind === 'file') {
                  const rem = BigInt(entry.node.size) - entry.pos;
                  nbytes = rem > 0n ? rem : 0n;
                } else if (entry.kind === 'stdin') {
                  nbytes = BigInt(Math.max(0, self._stdinBytes.byteLength - self._stdinPos));
                }
              }
            }
          }
          const ev = op + events * 32;
          dv.setBigUint64(ev + 0, userdata, true);
          dv.setUint16(ev + 8, evErrno, true);
          dv.setUint8(ev + 10, tag);
          dv.setUint8(ev + 11, 0);
          dv.setUint32(ev + 12, 0, true);
          dv.setBigUint64(ev + 16, nbytes, true);
          dv.setUint16(ev + 24, 0, true);
          dv.setUint16(ev + 26, 0, true);
          dv.setUint32(ev + 28, 0, true);
          events++;
        }
        dv.setUint32(nep, events, true);
        return WASI_ERRNO.SUCCESS;
      },

      proc_exit(rval) {
        throw new WasiExit(rval);
      },

      proc_raise(sig) {
        throw new WasiExit(128 + (sig & 0x7F));
      },

      random_get(bufPtr, bufLen) {
        const { u8 } = self._mem();
        const bp = bufPtr >>> 0;
        const bl = bufLen >>> 0;
        if (!self._checkRange(bp, bl, u8.byteLength)) return WASI_ERRNO.FAULT;
        // crypto.getRandomValues caps at 65536 bytes per call and rejects SharedArrayBuffer views in browsers.
        const CHUNK = 65536;
        const isShared = typeof SharedArrayBuffer !== 'undefined' && u8.buffer instanceof SharedArrayBuffer;
        for (let off = 0; off < bl; off += CHUNK) {
          const n = Math.min(CHUNK, bl - off);
          if (isShared) {
            const tmp = new Uint8Array(n);
            globalThis.crypto.getRandomValues(tmp);
            u8.set(tmp, bp + off);
          } else {
            globalThis.crypto.getRandomValues(u8.subarray(bp + off, bp + off + n));
          }
        }
        return WASI_ERRNO.SUCCESS;
      },

      sched_yield() {
        return WASI_ERRNO.SUCCESS;
      },

      sock_accept() { return WASI_ERRNO.NOSYS; },
      sock_recv() { return WASI_ERRNO.NOSYS; },
      sock_send() { return WASI_ERRNO.NOSYS; },
      sock_shutdown() { return WASI_ERRNO.NOSYS; },
    };

    return { wasi_snapshot_preview1: wasi };
  }

  /**
   * Binds `instance.exports.memory` and invokes `_start()`, returning the WASI exit code.
   */
  run(instance) {
    if (instance.exports && instance.exports.memory) {
      this.setMemory(instance.exports.memory);
    }
    try {
      instance.exports._start();
      return 0;
    } catch (err) {
      if (err instanceof WasiExit) return err.exitCode;
      throw err;
    }
  }
}
