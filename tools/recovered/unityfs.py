"""Read-only UnityFS (data.unity3d) archive reader for tools/recovered and tools/fmod.

Matches runtime/serialize/bundle.cpp: parses UnityFS headers (format 6 and 7+, blocks info at start or end,
alignment padding flags 0x80 / 0x200; like bundle.cpp, format-6 headers are not 16-byte aligned), supports
uncompressed (0), LZMA (1), and LZ4/LZ4HC (2/3) blocks using stdlib only (accelerating LZ4 with lz4.block when
installed), and reads only the blocks overlapping a requested entry or byte slice with a small bounded LRU cache.
"""
from bisect import bisect_right
from collections import OrderedDict
import lzma
import os
from pathlib import Path
import struct

try:
    import lz4.block as _lz4_block
except ImportError:
    _lz4_block = None

_COMPRESSION_MASK = 0x3F
_BLOCKS_INFO_AT_END = 0x80
_PADDING_AT_START = 0x200
_MAX_INFO_SIZE = 64 << 20
_MAX_BLOCK_UNCOMPRESSED = 64 << 20
ENTRY_FLAG_SERIALIZED = 4

BUNDLE_SUFFIXES = (".bundle", ".unity3d", ".ab")

SERIALIZED_SKIP = (
    ".resS", ".resource", ".dll", ".json", ".txt", ".config", ".info", ".bank", ".mp4", ".bytes", ".bin",
)
_SERIALIZED_SKIP_LOWER = tuple(s.lower() for s in SERIALIZED_SKIP)


class UnityFSError(ValueError):
    """Raised when a UnityFS archive is corrupt, truncated, or uses an unsupported format."""


class Entry:
    __slots__ = ("path", "name", "offset", "size", "flags")

    def __init__(self, path, offset, size, flags):
        self.path = path
        self.name = normalize_path(path).rsplit("/", 1)[-1]
        self.offset = offset
        self.size = size
        self.flags = flags


def normalize_path(name):
    return str(name).replace("\\", "/").lstrip("/").lower()


def find_loose_file(data_dir, rel_path):
    """Resolve `rel_path` (including nested paths) under `data_dir` case-insensitively, or return None."""
    parts = [p for p in str(rel_path).replace("\\", "/").split("/") if p and p != "."]
    if not parts or ".." in parts:
        return None
    cur = Path(data_dir)
    direct = cur.joinpath(*parts)
    if direct.is_file():
        return direct
    for part in parts:
        if not cur.is_dir():
            return None
        want = part.lower()
        hit = None
        for child in sorted(cur.iterdir()):
            if child.name.lower() == want:
                hit = child
                break
        if hit is None:
            return None
        cur = hit
    return cur if cur.is_file() else None


def is_serialized_name(name):
    """Whether an entry/file basename is a Unity serialized file (levels, sharedassets, resources, managers)."""
    base = str(name).replace("\\", "/").rsplit("/", 1)[-1]
    low = base.lower()
    if not low or low.endswith(_SERIALIZED_SKIP_LOWER):
        return False
    return (
        low.startswith(("level", "sharedassets", "resources.assets"))
        or low in ("globalgamemanagers", "globalgamemanagers.assets")
    )


def is_serialized_entry(entry):
    """Whether a UnityFS directory entry is a serialized file (Unity's flags & 4 for AssetBundle CAB-* /
    scene entries or a standard loose serialized name), excluding known non-serialized resource/sidecar suffixes."""
    base = entry.name
    if not base or base.endswith(_SERIALIZED_SKIP_LOWER):
        return False
    return bool(entry.flags & ENTRY_FLAG_SERIALIZED) or is_serialized_name(base)


def find_streaming_assets_dir(data_dir):
    """Return the StreamingAssets directory under `data_dir` (case-insensitively), or None."""
    data_dir = Path(data_dir)
    direct = data_dir / "StreamingAssets"
    if direct.is_dir():
        return direct
    if not data_dir.is_dir():
        return None
    for child in sorted(data_dir.iterdir()):
        if child.is_dir() and child.name.lower() == "streamingassets":
            return child
    return None


def streaming_bundles(data_dir):
    """Deterministic sorted list of AssetBundle/Addressables bundle files under `<data_dir>/StreamingAssets/`."""
    data_dir = Path(data_dir)
    sa = find_streaming_assets_dir(data_dir)
    if sa is None:
        return []
    out = []
    for root, dirs, files in os.walk(sa):
        dirs.sort(key=str.lower)
        for fname in sorted(files, key=str.lower):
            if fname.lower().endswith(BUNDLE_SUFFIXES):
                out.append(Path(root) / fname)
    out.sort(key=lambda p: p.relative_to(data_dir).as_posix().lower())
    return out


def lz4_decompress_block(src, uncompressed_size):
    """Decompress a raw LZ4/LZ4HC block of known uncompressed size."""
    if uncompressed_size == 0:
        return b""
    if _lz4_block is not None:
        try:
            out = _lz4_block.decompress(src, uncompressed_size=uncompressed_size)
        except Exception as e:
            raise UnityFSError(f"LZ4 decompress failed: {e}") from e
        if len(out) != uncompressed_size:
            raise UnityFSError(f"LZ4 output size mismatch: {len(out)} != {uncompressed_size}")
        return out
    return _lz4_decompress_pure(src, uncompressed_size)


def _lz4_decompress_pure(src, uncompressed_size):
    buf = memoryview(src)
    src_len = len(buf)
    out = bytearray(uncompressed_size)
    ip = 0
    op = 0
    while ip < src_len:
        token = buf[ip]
        ip += 1
        lit = token >> 4
        if lit == 15:
            while True:
                if ip >= src_len:
                    raise UnityFSError("Corrupt LZ4 block: truncated literal length")
                b = buf[ip]
                ip += 1
                lit += b
                if b != 255:
                    break
        if ip + lit > src_len or op + lit > uncompressed_size:
            raise UnityFSError("Corrupt LZ4 block: literal out of bounds")
        out[op:op + lit] = buf[ip:ip + lit]
        ip += lit
        op += lit
        if ip >= src_len:
            break
        if ip + 2 > src_len:
            raise UnityFSError("Corrupt LZ4 block: truncated match offset")
        off = buf[ip] | (buf[ip + 1] << 8)
        ip += 2
        if off == 0 or off > op:
            raise UnityFSError("Corrupt LZ4 block: invalid match offset")
        match = (token & 15) + 4
        if (token & 15) == 15:
            while True:
                if ip >= src_len:
                    raise UnityFSError("Corrupt LZ4 block: truncated match length")
                b = buf[ip]
                ip += 1
                match += b
                if b != 255:
                    break
        if op + match > uncompressed_size:
            raise UnityFSError("Corrupt LZ4 block: match out of bounds")
        if off >= match:
            src_pos = op - off
            out[op:op + match] = out[src_pos:src_pos + match]
            op += match
        else:
            src_pos = op - off
            end_op = op + match
            while op < end_op:
                step = min(op - src_pos, end_op - op)
                out[op:op + step] = out[src_pos:src_pos + step]
                op += step
    if op != uncompressed_size:
        raise UnityFSError(f"LZ4 output size mismatch: {op} != {uncompressed_size}")
    return bytes(out)


def _lzma_decompress_block(src, uncompressed_size):
    if len(src) < 5:
        raise UnityFSError("Corrupt LZMA block: missing 5-byte properties header")
    prop = src[0]
    if prop >= 9 * 5 * 5:
        raise UnityFSError(f"Corrupt LZMA block: invalid properties byte {prop}")
    lc = prop % 9
    rem = prop // 9
    lp = rem % 5
    pb = rem // 5
    (dict_size,) = struct.unpack_from("<I", src, 1)
    if dict_size > _MAX_BLOCK_UNCOMPRESSED:
        raise UnityFSError(f"Corrupt LZMA block: dictionary size {dict_size} exceeds limit")
    filt = {"id": lzma.FILTER_LZMA1, "lc": lc, "lp": lp, "pb": pb, "dict_size": max(dict_size, 4096)}
    try:
        dec = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=[filt])
        out = dec.decompress(src[5:], max_length=uncompressed_size + 1)
    except lzma.LZMAError as e:
        raise UnityFSError(f"LZMA decompress failed: {e}") from e
    if len(out) != uncompressed_size:
        raise UnityFSError(f"LZMA output size mismatch: {len(out)} != {uncompressed_size}")
    return out


def _decompress(method, src, uncompressed_size):
    if method == 0:
        if len(src) != uncompressed_size:
            raise UnityFSError(f"Uncompressed block size mismatch: {len(src)} != {uncompressed_size}")
        return src
    if method == 1:
        return _lzma_decompress_block(src, uncompressed_size)
    if method in (2, 3):
        return lz4_decompress_block(src, uncompressed_size)
    raise UnityFSError(f"Unsupported UnityFS compression method {method}")


class UnityFS:
    """Random-access reader over a UnityFS bundle (such as data.unity3d)."""

    def __init__(self, path, block_cache_size=32):
        self.path = Path(path)
        self._block_cache_size = max(1, int(block_cache_size))
        self._cache = OrderedDict()
        self._f = open(self.path, "rb")
        try:
            self._parse()
        except Exception:
            self._f.close()
            self._f = None
            raise

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        self.close()
        return False

    def close(self):
        if self._f is not None:
            self._f.close()
            self._f = None
        self._cache.clear()

    def _parse(self):
        f = self._f
        f.seek(0, 2)
        file_size = f.tell()
        f.seek(0)
        head = f.read(min(512, file_size))
        if not head.startswith(b"UnityFS\0"):
            raise UnityFSError(f"{self.path}: not a UnityFS bundle")
        pos = 8
        if pos + 4 > len(head):
            raise UnityFSError(f"{self.path}: truncated header")
        (self.format,) = struct.unpack_from(">I", head, pos)
        pos += 4
        try:
            end_eng = head.index(b"\0", pos)
            self.engine_version = head[pos:end_eng].decode("utf-8", "replace")
            pos = end_eng + 1
            end_rev = head.index(b"\0", pos)
            self.revision = head[pos:end_rev].decode("utf-8", "replace")
            pos = end_rev + 1
        except ValueError as e:
            raise UnityFSError(f"{self.path}: truncated header strings") from e
        if pos + 20 > len(head):
            raise UnityFSError(f"{self.path}: truncated archive header")
        total, info_comp, info_uncomp, flags = struct.unpack_from(">QIII", head, pos)
        pos += 20
        if total > file_size:
            raise UnityFSError(f"{self.path}: bundle size {total} exceeds file size {file_size}")
        if self.format >= 7:
            pos = (pos + 15) & ~15
        if info_comp > file_size or info_uncomp > _MAX_INFO_SIZE:
            raise UnityFSError(f"{self.path}: blocks info out of range")
        info_at = (file_size - info_comp) if (flags & _BLOCKS_INFO_AT_END) else pos
        if info_at < 0 or info_at + info_comp > file_size:
            raise UnityFSError(f"{self.path}: blocks info offset out of range")
        f.seek(info_at)
        packed_info = f.read(info_comp)
        if len(packed_info) != info_comp:
            raise UnityFSError(f"{self.path}: truncated blocks info")
        info = _decompress(flags & _COMPRESSION_MASK, packed_info, info_uncomp)

        data_at = pos if (flags & _BLOCKS_INFO_AT_END) else (info_at + info_comp)
        if flags & _PADDING_AT_START:
            data_at = (data_at + 15) & ~15
        data_limit = info_at if (flags & _BLOCKS_INFO_AT_END) else file_size
        if data_at > data_limit:
            raise UnityFSError(f"{self.path}: block data starts past end of data region")

        if len(info) < 20:
            raise UnityFSError(f"{self.path}: blocks info too short")
        ip = 16  # 16-byte hash
        (nblocks,) = struct.unpack_from(">i", info, ip)
        ip += 4
        if nblocks < 0 or ip + nblocks * 10 > len(info):
            raise UnityFSError(f"{self.path}: invalid block count {nblocks}")
        self.blocks = []
        self._block_ends = []
        file_off = data_at
        stream_off = 0
        for _ in range(nblocks):
            uncomp, comp, bflags = struct.unpack_from(">IIH", info, ip)
            ip += 10
            method = bflags & _COMPRESSION_MASK
            if method == 0:
                if comp != uncomp:
                    raise UnityFSError(f"{self.path}: uncompressed block size mismatch")
            else:
                if uncomp > _MAX_BLOCK_UNCOMPRESSED:
                    raise UnityFSError(f"{self.path}: block size out of range")
            if file_off > data_limit or comp > data_limit - file_off:
                raise UnityFSError(f"{self.path}: blocks run past end of data region")
            self.blocks.append((stream_off, stream_off + uncomp, file_off, comp, uncomp, method))
            file_off += comp
            stream_off += uncomp
            self._block_ends.append(stream_off)
        self.stream_size = stream_off

        if ip + 4 > len(info):
            raise UnityFSError(f"{self.path}: truncated entry count")
        (nentries,) = struct.unpack_from(">i", info, ip)
        ip += 4
        if nentries < 0 or nentries > (len(info) - ip) // 21:
            raise UnityFSError(f"{self.path}: invalid entry count {nentries}")
        self.entries = []
        self._by_path = {}
        self._by_base = {}
        for _ in range(nentries):
            if ip + 20 > len(info):
                raise UnityFSError(f"{self.path}: truncated entry header")
            eoff, esize, eflags = struct.unpack_from(">QQI", info, ip)
            ip += 20
            try:
                end_str = info.index(b"\0", ip)
            except ValueError as e:
                raise UnityFSError(f"{self.path}: unterminated entry path") from e
            epath = info[ip:end_str].decode("utf-8", "replace")
            ip = end_str + 1
            if eoff > stream_off or esize > stream_off - eoff:
                raise UnityFSError(f"{self.path}: entry {epath!r} out of range")
            entry = Entry(epath, eoff, esize, eflags)
            self.entries.append(entry)
            norm = normalize_path(epath)
            self._by_path.setdefault(norm, entry)
            base = norm.rsplit("/", 1)[-1]
            if base:
                self._by_base.setdefault(base, entry)

    def find_entry(self, name):
        """Find an entry by normalized path or basename (case-insensitive), or return None."""
        norm = normalize_path(name)
        hit = self._by_path.get(norm)
        if hit is not None:
            return hit
        base = norm.rsplit("/", 1)[-1]
        return self._by_base.get(base) if base else None

    def serialized_entries(self):
        """Canonical sorted list of all serialized entries (deduped by normalized full path)."""
        seen = set()
        out = []
        for entry in sorted(self.entries, key=lambda e: normalize_path(e.path)):
            norm = normalize_path(entry.path)
            if is_serialized_entry(entry) and norm not in seen:
                seen.add(norm)
                out.append(entry)
        return out

    def _load_block(self, idx):
        cached = self._cache.get(idx)
        if cached is not None:
            self._cache.move_to_end(idx)
            return cached
        _s0, _s1, foff, comp, uncomp, method = self.blocks[idx]
        self._f.seek(foff)
        raw = self._f.read(comp)
        if len(raw) != comp:
            raise UnityFSError(f"{self.path}: truncated block {idx}")
        dec = _decompress(method, raw, uncomp)
        self._cache[idx] = dec
        if len(self._cache) > self._block_cache_size:
            self._cache.popitem(last=False)
        return dec

    def read_slice(self, entry, offset=0, size=None):
        """Read bytes [offset : offset + size] of `entry` (defaulting to the rest of the entry)."""
        if offset < 0:
            raise ValueError("offset must be non-negative")
        if offset >= entry.size:
            return b""
        avail = entry.size - offset
        want = avail if size is None else min(avail, max(0, size))
        if want == 0:
            return b""
        start_off = entry.offset + offset
        end_off = start_off + want
        idx = bisect_right(self._block_ends, start_off)
        parts = []
        while idx < len(self.blocks):
            s0, s1, foff, _comp, uncomp, method = self.blocks[idx]
            if s0 >= end_off:
                break
            if s1 > start_off:
                lo = max(0, start_off - s0)
                hi = min(uncomp, end_off - s0)
                if method == 0:
                    need = hi - lo
                    self._f.seek(foff + lo)
                    chunk = self._f.read(need)
                    if len(chunk) != need:
                        raise UnityFSError(f"{self.path}: truncated block {idx}")
                    parts.append(chunk)
                else:
                    dec = self._load_block(idx)
                    parts.append(dec[lo:hi])
            idx += 1
        return parts[0] if len(parts) == 1 else b"".join(parts)

    def read_entry(self, entry):
        """Read the full bytes of `entry`."""
        return self.read_slice(entry, 0, entry.size)
