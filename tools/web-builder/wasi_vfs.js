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
  constructor(ino, data = null, { readOnly = false } = {}) {
    this.type = WASI_FILETYPE.REGULAR_FILE;
    this.ino = BigInt(ino);
    this.readOnly = Boolean(readOnly);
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
    } else if (data !== null && data !== undefined) {
      const view = toUint8View(data);
      const cap = Math.max(INITIAL_CAPACITY, view.byteLength);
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
    if (needed <= this.capacity) return;
    let newCap = this.capacity > 0 ? this.capacity : INITIAL_CAPACITY;
    while (newCap < needed) {
      newCap *= 2;
    }
    const next = new Uint8Array(newCap);
    if (this.size > 0) {
      next.set(this.buf.subarray(0, this.size), 0);
    }
    this.buf = next;
    this.capacity = newCap;
  }

  writeAt(offset, src) {
    if (this.readOnly) return WASI_ERRNO.ACCES;
    const end = offset + src.byteLength;
    if (end > this.capacity) {
      this._ensureCapacity(end);
    }
    if (offset > this.size) {
      this.buf.fill(0, this.size, offset);
    }
    if (src.byteLength > 0) {
      this.buf.set(src, offset);
    }
    if (end > this.size) {
      this.size = end;
    }
    this.mtim = nowNs();
    return WASI_ERRNO.SUCCESS;
  }

  truncate(newSize) {
    if (this.readOnly) return WASI_ERRNO.ACCES;
    if (newSize < 0) return WASI_ERRNO.INVAL;
    if (newSize > this.size) {
      if (newSize > this.capacity) this._ensureCapacity(newSize);
      this.buf.fill(0, this.size, newSize);
    }
    this.size = newSize;
    this.mtim = nowNs();
    return WASI_ERRNO.SUCCESS;
  }

  readAt(offset, dst) {
    if (offset >= this.size || dst.byteLength === 0) return 0;
    const avail = Math.min(dst.byteLength, this.size - offset);
    dst.set(this.buf.subarray(offset, offset + avail), 0);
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
      rightsBase: WASI_RIGHTS.FD_READ | WASI_RIGHTS.FD_FDSTAT_SET_FLAGS | WASI_RIGHTS.POLL_FD_READWRITE,
      rightsInheriting: 0n,
    });
    this._fds.set(1, {
      kind: 'stdout',
      filetype: WASI_FILETYPE.CHARACTER_DEVICE,
      flags: 0,
      rightsBase: WASI_RIGHTS.FD_WRITE | WASI_RIGHTS.FD_FDSTAT_SET_FLAGS | WASI_RIGHTS.POLL_FD_READWRITE,
      rightsInheriting: 0n,
    });
    this._fds.set(2, {
      kind: 'stderr',
      filetype: WASI_FILETYPE.CHARACTER_DEVICE,
      flags: 0,
      rightsBase: WASI_RIGHTS.FD_WRITE | WASI_RIGHTS.FD_FDSTAT_SET_FLAGS | WASI_RIGHTS.POLL_FD_READWRITE,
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
    const file = new VfsFile(this._nextIno++, data, { readOnly: Boolean(options.readOnly) });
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
    const res = this._resolvePath(this.root, path.startsWith('/') ? path.slice(1) : path, {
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

    const trailingSlash = rawPath.endsWith('/');
    let cur = baseDir;
    // Track ancestor chain within sandboxRoot so '..' never escapes sandboxRoot.
    const trail = [baseDir];
    const queue = path.split('/').filter((p) => p.length > 0);
    let symlinksFollowed = 0;

    if (queue.length === 0) {
      return { errno: WASI_ERRNO.SUCCESS, node: cur, parent: cur.parent, name: '', trailingSlash };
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
          return { errno: WASI_ERRNO.SUCCESS, node: null, parent: cur, name: seg, trailingSlash };
        }
        return { errno: WASI_ERRNO.NOENT };
      }

      const mustFollow = next.type === WASI_FILETYPE.SYMBOLIC_LINK && (!isLast || followFinalSymlink || trailingSlash);
      if (mustFollow) {
        symlinksFollowed++;
        if (symlinksFollowed > MAX_SYMLINK_DEPTH) {
          return { errno: WASI_ERRNO.LOOP };
        }
        let target = next.target;
        const remaining = queue.slice(qi);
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
          return { errno: WASI_ERRNO.SUCCESS, node: cur, parent: cur.parent, name: '', trailingSlash };
        }
        continue;
      }

      if (isLast) {
        if (trailingSlash && next.type !== WASI_FILETYPE.DIRECTORY) {
          return { errno: WASI_ERRNO.NOTDIR };
        }
        return { errno: WASI_ERRNO.SUCCESS, node: next, parent: cur, name: seg, trailingSlash };
      }

      if (next.type !== WASI_FILETYPE.DIRECTORY) {
        return { errno: WASI_ERRNO.NOTDIR };
      }
      cur = next;
      trail.push(cur);
    }

    return { errno: WASI_ERRNO.SUCCESS, node: cur, parent: cur.parent, name: '', trailingSlash };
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

  _readString(ptr, len) {
    const { u8 } = this._mem();
    // Copy slice if SharedArrayBuffer (TextDecoder.decode rejects SAB views in browsers).
    const view = u8.subarray(ptr, ptr + len);
    if (typeof SharedArrayBuffer !== 'undefined' && view.buffer instanceof SharedArrayBuffer) {
      return decoder.decode(new Uint8Array(view));
    }
    return decoder.decode(view);
  }

  _getDirEntry(fd) {
    const entry = this._fds.get(fd);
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
        const { dv } = self._mem();
        let total = 0;
        for (let i = 0; i < self.args.length; i++) {
          total += encoder.encode(self.args[i]).byteLength + 1;
        }
        dv.setUint32(argcPtr, self.args.length, true);
        dv.setUint32(argvBufSizePtr, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      args_get(argvPtr, argvBufPtr) {
        const { u8, dv } = self._mem();
        let bufOff = argvBufPtr;
        for (let i = 0; i < self.args.length; i++) {
          dv.setUint32(argvPtr + i * 4, bufOff, true);
          const bytes = encoder.encode(self.args[i]);
          u8.set(bytes, bufOff);
          u8[bufOff + bytes.byteLength] = 0;
          bufOff += bytes.byteLength + 1;
        }
        return WASI_ERRNO.SUCCESS;
      },

      environ_sizes_get(countPtr, bufSizePtr) {
        const { dv } = self._mem();
        let total = 0;
        for (let i = 0; i < self.env.length; i++) {
          total += encoder.encode(self.env[i]).byteLength + 1;
        }
        dv.setUint32(countPtr, self.env.length, true);
        dv.setUint32(bufSizePtr, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      environ_get(environPtr, environBufPtr) {
        const { u8, dv } = self._mem();
        let bufOff = environBufPtr;
        for (let i = 0; i < self.env.length; i++) {
          dv.setUint32(environPtr + i * 4, bufOff, true);
          const bytes = encoder.encode(self.env[i]);
          u8.set(bytes, bufOff);
          u8[bufOff + bytes.byteLength] = 0;
          bufOff += bytes.byteLength + 1;
        }
        return WASI_ERRNO.SUCCESS;
      },

      clock_res_get(clockId, resPtr) {
        const { dv } = self._mem();
        if (clockId === 0 || clockId === 1 || clockId === 2 || clockId === 3) {
          dv.setBigUint64(resPtr, 1000000n, true);
          return WASI_ERRNO.SUCCESS;
        }
        return WASI_ERRNO.INVAL;
      },

      clock_time_get(clockId, _precision, timePtr) {
        const { dv } = self._mem();
        if (clockId === 0) {
          dv.setBigUint64(timePtr, nowNs(), true);
          return WASI_ERRNO.SUCCESS;
        }
        if (clockId === 1 || clockId === 2 || clockId === 3) {
          const ms = typeof performance !== 'undefined' && performance.now ? performance.now() : Date.now();
          dv.setBigUint64(timePtr, BigInt(Math.floor(ms * 1e6)), true);
          return WASI_ERRNO.SUCCESS;
        }
        return WASI_ERRNO.INVAL;
      },

      fd_advise(fd, _offset, _len, _advice) {
        return self._fds.has(fd) ? WASI_ERRNO.SUCCESS : WASI_ERRNO.BADF;
      },

      fd_allocate(fd, offset, len) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        if (entry.kind !== 'file') return WASI_ERRNO.BADF;
        if (entry.node.readOnly) return WASI_ERRNO.ACCES;
        const end = Number(offset + len);
        if (end > entry.node.size) {
          return entry.node.truncate(end);
        }
        return WASI_ERRNO.SUCCESS;
      },

      fd_close(fd) {
        if (!self._fds.has(fd)) return WASI_ERRNO.BADF;
        self._fds.delete(fd);
        return WASI_ERRNO.SUCCESS;
      },

      fd_datasync(fd) {
        return self._fds.has(fd) ? WASI_ERRNO.SUCCESS : WASI_ERRNO.BADF;
      },

      fd_sync(fd) {
        return self._fds.has(fd) ? WASI_ERRNO.SUCCESS : WASI_ERRNO.BADF;
      },

      fd_fdstat_get(fd, statPtr) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        const { dv } = self._mem();
        dv.setUint8(statPtr + 0, entry.filetype);
        dv.setUint8(statPtr + 1, 0);
        dv.setUint16(statPtr + 2, entry.flags & 0xFFFF, true);
        dv.setUint32(statPtr + 4, 0, true);
        dv.setBigUint64(statPtr + 8, entry.rightsBase, true);
        dv.setBigUint64(statPtr + 16, entry.rightsInheriting, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_fdstat_set_flags(fd, flags) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        entry.flags = flags & 0xFFFF;
        return WASI_ERRNO.SUCCESS;
      },

      fd_fdstat_set_rights(fd, fsRightsBase, fsRightsInheriting) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        if ((fsRightsBase & ~entry.rightsBase) !== 0n || (fsRightsInheriting & ~entry.rightsInheriting) !== 0n) {
          return WASI_ERRNO.NOTCAPABLE;
        }
        entry.rightsBase = fsRightsBase;
        entry.rightsInheriting = fsRightsInheriting;
        return WASI_ERRNO.SUCCESS;
      },

      fd_filestat_get(fd, statPtr) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        const { dv } = self._mem();
        if (entry.kind === 'stdin' || entry.kind === 'stdout' || entry.kind === 'stderr') {
          dv.setBigUint64(statPtr + 0, 0n, true);
          dv.setBigUint64(statPtr + 8, BigInt(fd), true);
          dv.setUint8(statPtr + 16, WASI_FILETYPE.CHARACTER_DEVICE);
          dv.setUint8(statPtr + 17, 0);
          dv.setUint16(statPtr + 18, 0, true);
          dv.setUint32(statPtr + 20, 0, true);
          dv.setBigUint64(statPtr + 24, 1n, true);
          dv.setBigUint64(statPtr + 32, 0n, true);
          dv.setBigUint64(statPtr + 40, 0n, true);
          dv.setBigUint64(statPtr + 48, 0n, true);
          dv.setBigUint64(statPtr + 56, 0n, true);
          return WASI_ERRNO.SUCCESS;
        }
        self._writeFilestat(dv, statPtr, entry.node);
        return WASI_ERRNO.SUCCESS;
      },

      fd_filestat_set_size(fd, size) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        if (entry.kind !== 'file') return WASI_ERRNO.ISDIR;
        if ((entry.rightsBase & WASI_RIGHTS.FD_FILESTAT_SET_SIZE) === 0n) return WASI_ERRNO.ACCES;
        return entry.node.truncate(Number(size));
      },

      fd_filestat_set_times(fd, atim, mtim, fstFlags) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        if (entry.node) {
          const now = nowNs();
          if (fstFlags & 1) entry.node.atim = atim;
          if (fstFlags & 2) entry.node.atim = now;
          if (fstFlags & 4) entry.node.mtim = mtim;
          if (fstFlags & 8) entry.node.mtim = now;
        }
        return WASI_ERRNO.SUCCESS;
      },

      fd_prestat_get(fd, prestatPtr) {
        const entry = self._fds.get(fd);
        if (!entry || entry.preopenPath === undefined) return WASI_ERRNO.BADF;
        const { dv } = self._mem();
        dv.setUint8(prestatPtr + 0, 0); // PREOPENTYPE_DIR
        dv.setUint8(prestatPtr + 1, 0);
        dv.setUint16(prestatPtr + 2, 0, true);
        dv.setUint32(prestatPtr + 4, entry.preopenBytes.byteLength, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_prestat_dir_name(fd, pathPtr, pathLen) {
        const entry = self._fds.get(fd);
        if (!entry || entry.preopenPath === undefined) return WASI_ERRNO.BADF;
        if (pathLen < entry.preopenBytes.byteLength) return WASI_ERRNO.NAMETOOLONG;
        const { u8 } = self._mem();
        u8.set(entry.preopenBytes, pathPtr);
        return WASI_ERRNO.SUCCESS;
      },

      fd_read(fd, iovsPtr, iovsLen, nreadPtr) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        if ((entry.rightsBase & WASI_RIGHTS.FD_READ) === 0n) return WASI_ERRNO.ACCES;
        const { u8, dv } = self._mem();
        let total = 0;
        if (entry.kind === 'stdin') {
          for (let i = 0; i < iovsLen; i++) {
            const ptr = dv.getUint32(iovsPtr + i * 8, true);
            const len = dv.getUint32(iovsPtr + i * 8 + 4, true);
            const avail = Math.min(len, self._stdinBytes.byteLength - self._stdinPos);
            if (avail > 0) {
              u8.set(self._stdinBytes.subarray(self._stdinPos, self._stdinPos + avail), ptr);
              self._stdinPos += avail;
              total += avail;
            }
            if (avail < len) break;
          }
          dv.setUint32(nreadPtr, total, true);
          return WASI_ERRNO.SUCCESS;
        }
        if (entry.kind === 'dir') return WASI_ERRNO.ISDIR;
        if (entry.kind !== 'file') return WASI_ERRNO.BADF;

        for (let i = 0; i < iovsLen; i++) {
          const ptr = dv.getUint32(iovsPtr + i * 8, true);
          const len = dv.getUint32(iovsPtr + i * 8 + 4, true);
          if (len === 0) continue;
          const n = entry.node.readAt(entry.pos, u8.subarray(ptr, ptr + len));
          entry.pos += n;
          total += n;
          if (n < len) break;
        }
        dv.setUint32(nreadPtr, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_pread(fd, iovsPtr, iovsLen, offset, nreadPtr) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        if (entry.kind === 'dir') return WASI_ERRNO.ISDIR;
        if (entry.kind !== 'file') return WASI_ERRNO.SPIPE;
        if ((entry.rightsBase & WASI_RIGHTS.FD_READ) === 0n) return WASI_ERRNO.ACCES;
        const { u8, dv } = self._mem();
        let pos = Number(offset);
        if (pos < 0) return WASI_ERRNO.INVAL;
        let total = 0;
        for (let i = 0; i < iovsLen; i++) {
          const ptr = dv.getUint32(iovsPtr + i * 8, true);
          const len = dv.getUint32(iovsPtr + i * 8 + 4, true);
          if (len === 0) continue;
          const n = entry.node.readAt(pos, u8.subarray(ptr, ptr + len));
          pos += n;
          total += n;
          if (n < len) break;
        }
        dv.setUint32(nreadPtr, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_write(fd, iovsPtr, iovsLen, nwrittenPtr) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        if ((entry.rightsBase & WASI_RIGHTS.FD_WRITE) === 0n) return WASI_ERRNO.ACCES;
        const { u8, dv } = self._mem();
        let total = 0;

        if (entry.kind === 'stdout' || entry.kind === 'stderr') {
          const sink = entry.kind === 'stdout' ? self._stdoutSink : self._stderrSink;
          const cb = entry.kind === 'stdout' ? self._onStdout : self._onStderr;
          for (let i = 0; i < iovsLen; i++) {
            const ptr = dv.getUint32(iovsPtr + i * 8, true);
            const len = dv.getUint32(iovsPtr + i * 8 + 4, true);
            if (len === 0) continue;
            const chunk = u8.subarray(ptr, ptr + len);
            sink.append(chunk);
            if (cb) cb(chunk.slice());
            total += len;
          }
          dv.setUint32(nwrittenPtr, total, true);
          return WASI_ERRNO.SUCCESS;
        }
        if (entry.kind === 'dir') return WASI_ERRNO.ISDIR;
        if (entry.kind !== 'file') return WASI_ERRNO.BADF;
        if (entry.node.readOnly) return WASI_ERRNO.ACCES;

        if ((entry.flags & WASI_FDFLAGS.APPEND) !== 0) {
          entry.pos = entry.node.size;
        }
        for (let i = 0; i < iovsLen; i++) {
          const ptr = dv.getUint32(iovsPtr + i * 8, true);
          const len = dv.getUint32(iovsPtr + i * 8 + 4, true);
          if (len === 0) continue;
          const err = entry.node.writeAt(entry.pos, u8.subarray(ptr, ptr + len));
          if (err !== WASI_ERRNO.SUCCESS) return err;
          entry.pos += len;
          total += len;
        }
        dv.setUint32(nwrittenPtr, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_pwrite(fd, iovsPtr, iovsLen, offset, nwrittenPtr) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        if (entry.kind === 'dir') return WASI_ERRNO.ISDIR;
        if (entry.kind !== 'file') return WASI_ERRNO.SPIPE;
        if ((entry.rightsBase & WASI_RIGHTS.FD_WRITE) === 0n) return WASI_ERRNO.ACCES;
        if (entry.node.readOnly) return WASI_ERRNO.ACCES;
        const { u8, dv } = self._mem();
        let pos = Number(offset);
        if (pos < 0) return WASI_ERRNO.INVAL;
        let total = 0;
        for (let i = 0; i < iovsLen; i++) {
          const ptr = dv.getUint32(iovsPtr + i * 8, true);
          const len = dv.getUint32(iovsPtr + i * 8 + 4, true);
          if (len === 0) continue;
          const err = entry.node.writeAt(pos, u8.subarray(ptr, ptr + len));
          if (err !== WASI_ERRNO.SUCCESS) return err;
          pos += len;
          total += len;
        }
        dv.setUint32(nwrittenPtr, total, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_seek(fd, offset, whence, newoffsetPtr) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        if (entry.kind !== 'file') return WASI_ERRNO.SPIPE;
        const delta = Number(offset);
        let next;
        if (whence === WASI_WHENCE.SET) {
          next = delta;
        } else if (whence === WASI_WHENCE.CUR) {
          next = entry.pos + delta;
        } else if (whence === WASI_WHENCE.END) {
          next = entry.node.size + delta;
        } else {
          return WASI_ERRNO.INVAL;
        }
        if (next < 0) return WASI_ERRNO.INVAL;
        entry.pos = next;
        const { dv } = self._mem();
        dv.setBigUint64(newoffsetPtr, BigInt(entry.pos), true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_tell(fd, offsetPtr) {
        const entry = self._fds.get(fd);
        if (!entry) return WASI_ERRNO.BADF;
        if (entry.kind !== 'file') return WASI_ERRNO.SPIPE;
        const { dv } = self._mem();
        dv.setBigUint64(offsetPtr, BigInt(entry.pos), true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_readdir(fd, bufPtr, bufLen, cookie, bufusedPtr) {
        const d = self._getDirEntry(fd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        const dir = d.entry.node;
        const { u8, dv } = self._mem();

        // Build directory entry list: '.', '..', followed by child entries.
        const items = [
          { name: '.', node: dir },
          { name: '..', node: dir.parent },
        ];
        for (const [name, node] of dir.entries.entries()) {
          items.push({ name, node });
        }

        const start = Number(cookie);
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

          const avail = bufLen - written;
          if (avail <= 0) break;
          if (recLen <= avail) {
            u8.set(tmp, bufPtr + written);
            u8.set(nameBytes, bufPtr + written + 24);
            written += recLen;
          } else {
            // WASI Preview 1 truncation contract: fill remaining bytes up to bufLen so caller retries.
            const hdrCopy = Math.min(24, avail);
            u8.set(tmp.subarray(0, hdrCopy), bufPtr + written);
            const nameCopy = avail - hdrCopy;
            if (nameCopy > 0) {
              u8.set(nameBytes.subarray(0, nameCopy), bufPtr + written + hdrCopy);
            }
            written = bufLen;
            break;
          }
        }

        dv.setUint32(bufusedPtr, written, true);
        return WASI_ERRNO.SUCCESS;
      },

      fd_renumber(from, to) {
        const entry = self._fds.get(from);
        if (!entry) return WASI_ERRNO.BADF;
        self._fds.delete(from);
        self._fds.set(to, entry);
        return WASI_ERRNO.SUCCESS;
      },

      path_open(dirfd, dirflags, pathPtr, pathLen, oflags, fsRightsBase, fsRightsInheriting, fdflags, openedFdPtr) {
        const d = self._getDirEntry(dirfd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        const rawPath = self._readString(pathPtr, pathLen);
        const followSymlink = (dirflags & WASI_LOOKUPFLAGS.SYMLINK_FOLLOW) !== 0;
        const wantCreate = (oflags & WASI_OFLAGS.CREAT) !== 0;
        const wantDir = (oflags & WASI_OFLAGS.DIRECTORY) !== 0;
        const wantExcl = (oflags & WASI_OFLAGS.EXCL) !== 0;
        const wantTrunc = (oflags & WASI_OFLAGS.TRUNC) !== 0;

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
            if (!wantDir && (fsRightsBase & WASI_RIGHTS.FD_WRITE) !== 0n && (fsRightsBase & WASI_RIGHTS.FD_READDIR) === 0n) {
              return WASI_ERRNO.ISDIR;
            }
            const fd = self._allocFd({
              kind: 'dir',
              node,
              filetype: WASI_FILETYPE.DIRECTORY,
              flags: fdflags & 0xFFFF,
              rightsBase: fsRightsBase & d.entry.rightsInheriting,
              rightsInheriting: fsRightsInheriting & d.entry.rightsInheriting,
            });
            self._mem().dv.setUint32(openedFdPtr, fd, true);
            return WASI_ERRNO.SUCCESS;
          }
          // Regular file
          const wantsWrite = wantTrunc || (fsRightsBase & WASI_RIGHTS.FD_WRITE) !== 0n;
          if (node.readOnly && wantsWrite) {
            return WASI_ERRNO.ACCES;
          }
          if (wantTrunc) {
            const err = node.truncate(0);
            if (err !== WASI_ERRNO.SUCCESS) return err;
          }
        } else {
          if (!wantCreate) return WASI_ERRNO.NOENT;
          if (wantDir || res.trailingSlash) return WASI_ERRNO.NOENT;
          if (!res.parent || !res.name) return WASI_ERRNO.INVAL;
          node = new VfsFile(self._nextIno++, null, { readOnly: false });
          res.parent.entries.set(res.name, node);
          res.parent.mtim = nowNs();
        }

        const maxRights = node.readOnly ? READONLY_FILE_RIGHTS : ALL_FILE_RIGHTS;
        const fd = self._allocFd({
          kind: 'file',
          node,
          pos: 0,
          filetype: WASI_FILETYPE.REGULAR_FILE,
          flags: fdflags & 0xFFFF,
          rightsBase: fsRightsBase & maxRights,
          rightsInheriting: 0n,
        });
        self._mem().dv.setUint32(openedFdPtr, fd, true);
        return WASI_ERRNO.SUCCESS;
      },

      path_filestat_get(dirfd, flags, pathPtr, pathLen, bufPtr) {
        const d = self._getDirEntry(dirfd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        const rawPath = self._readString(pathPtr, pathLen);
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: (flags & WASI_LOOKUPFLAGS.SYMLINK_FOLLOW) !== 0,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;
        self._writeFilestat(self._mem().dv, bufPtr, res.node);
        return WASI_ERRNO.SUCCESS;
      },

      path_filestat_set_times(dirfd, flags, pathPtr, pathLen, atim, mtim, fstFlags) {
        const d = self._getDirEntry(dirfd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        const rawPath = self._readString(pathPtr, pathLen);
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: (flags & WASI_LOOKUPFLAGS.SYMLINK_FOLLOW) !== 0,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;
        const now = nowNs();
        if (fstFlags & 1) res.node.atim = atim;
        if (fstFlags & 2) res.node.atim = now;
        if (fstFlags & 4) res.node.mtim = mtim;
        if (fstFlags & 8) res.node.mtim = now;
        return WASI_ERRNO.SUCCESS;
      },

      path_create_directory(dirfd, pathPtr, pathLen) {
        const d = self._getDirEntry(dirfd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        const rawPath = self._readString(pathPtr, pathLen);
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: false,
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
        const rawPath = self._readString(pathPtr, pathLen);
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: false,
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
        const rawPath = self._readString(pathPtr, pathLen);
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: false,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;
        if (res.node.type === WASI_FILETYPE.DIRECTORY) return WASI_ERRNO.ISDIR;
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

        const oldPath = self._readString(oldPathPtr, oldPathLen);
        const newPath = self._readString(newPathPtr, newPathLen);
        const src = self._resolvePath(oldD.entry.node, oldPath, {
          followFinalSymlink: false,
          sandboxRoot: oldD.entry.node,
        });
        if (src.errno !== WASI_ERRNO.SUCCESS) return src.errno;
        if (!src.name) return WASI_ERRNO.INVAL;

        const dst = self._resolvePath(newD.entry.node, newPath, {
          followFinalSymlink: false,
          wantParent: true,
          sandboxRoot: newD.entry.node,
        });
        if (dst.errno !== WASI_ERRNO.SUCCESS) return dst.errno;
        if (!dst.parent || !dst.name) return WASI_ERRNO.INVAL;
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
        src.parent.entries.delete(src.name);
        dst.parent.entries.set(dst.name, src.node);
        if (src.node.type === WASI_FILETYPE.DIRECTORY) {
          src.node.parent = dst.parent;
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
        const oldPath = self._readString(oldPathPtr, oldPathLen);
        const newPath = self._readString(newPathPtr, newPathLen);
        const src = self._resolvePath(oldD.entry.node, oldPath, {
          followFinalSymlink: (oldFlags & WASI_LOOKUPFLAGS.SYMLINK_FOLLOW) !== 0,
          sandboxRoot: oldD.entry.node,
        });
        if (src.errno !== WASI_ERRNO.SUCCESS) return src.errno;
        if (src.node.type === WASI_FILETYPE.DIRECTORY) return WASI_ERRNO.PERM;
        const dst = self._resolvePath(newD.entry.node, newPath, {
          followFinalSymlink: false,
          wantParent: true,
          sandboxRoot: newD.entry.node,
        });
        if (dst.errno !== WASI_ERRNO.SUCCESS) return dst.errno;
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
        const target = self._readString(oldPathPtr, oldPathLen);
        const linkPath = self._readString(newPathPtr, newPathLen);
        const dst = self._resolvePath(d.entry.node, linkPath, {
          followFinalSymlink: false,
          wantParent: true,
          sandboxRoot: d.entry.node,
        });
        if (dst.errno !== WASI_ERRNO.SUCCESS) return dst.errno;
        if (dst.node) return WASI_ERRNO.EXIST;
        if (!dst.parent || !dst.name) return WASI_ERRNO.INVAL;
        dst.parent.entries.set(dst.name, new VfsSymlink(self._nextIno++, target));
        dst.parent.mtim = nowNs();
        return WASI_ERRNO.SUCCESS;
      },

      path_readlink(fd, pathPtr, pathLen, bufPtr, bufLen, bufusedPtr) {
        const d = self._getDirEntry(fd);
        if (d.errno !== WASI_ERRNO.SUCCESS) return d.errno;
        const rawPath = self._readString(pathPtr, pathLen);
        const res = self._resolvePath(d.entry.node, rawPath, {
          followFinalSymlink: false,
          sandboxRoot: d.entry.node,
        });
        if (res.errno !== WASI_ERRNO.SUCCESS) return res.errno;
        if (res.node.type !== WASI_FILETYPE.SYMBOLIC_LINK) return WASI_ERRNO.INVAL;
        const { u8, dv } = self._mem();
        const n = Math.min(bufLen, res.node.targetBytes.byteLength);
        u8.set(res.node.targetBytes.subarray(0, n), bufPtr);
        dv.setUint32(bufusedPtr, n, true);
        return WASI_ERRNO.SUCCESS;
      },

      poll_oneoff(inPtr, outPtr, nsubscriptions, neventsPtr) {
        const { dv } = self._mem();
        let events = 0;
        for (let i = 0; i < nsubscriptions; i++) {
          const sub = inPtr + i * 48;
          const userdata = dv.getBigUint64(sub + 0, true);
          const tag = dv.getUint8(sub + 8);
          const ev = outPtr + events * 32;
          dv.setBigUint64(ev + 0, userdata, true);
          dv.setUint16(ev + 8, WASI_ERRNO.SUCCESS, true);
          dv.setUint8(ev + 10, tag);
          dv.setUint8(ev + 11, 0);
          dv.setUint32(ev + 12, 0, true);
          dv.setBigUint64(ev + 16, 0n, true);
          dv.setUint16(ev + 24, 0, true);
          dv.setUint16(ev + 26, 0, true);
          dv.setUint32(ev + 28, 0, true);
          events++;
        }
        dv.setUint32(neventsPtr, events, true);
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
        // crypto.getRandomValues caps at 65536 bytes per call and rejects SharedArrayBuffer views in browsers.
        const CHUNK = 65536;
        const isShared = typeof SharedArrayBuffer !== 'undefined' && u8.buffer instanceof SharedArrayBuffer;
        for (let off = 0; off < bufLen; off += CHUNK) {
          const n = Math.min(CHUNK, bufLen - off);
          if (isShared) {
            const tmp = new Uint8Array(n);
            globalThis.crypto.getRandomValues(tmp);
            u8.set(tmp, bufPtr + off);
          } else {
            globalThis.crypto.getRandomValues(u8.subarray(bufPtr + off, bufPtr + off + n));
          }
        }
        return WASI_ERRNO.SUCCESS;
      },

      sched_yield() {
        return WASI_ERRNO.SUCCESS;
      },

      sock_accept() { return WASI_ERRNO.ENOSYS; },
      sock_recv() { return WASI_ERRNO.ENOSYS; },
      sock_send() { return WASI_ERRNO.ENOSYS; },
      sock_shutdown() { return WASI_ERRNO.ENOSYS; },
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
