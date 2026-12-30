"""Texture substitution packs (runtime/render/texture_subst_manifest.h, docs/texture-subst.md): the format's writer,
its reader with the engine's checks, a verifier, the texel encoders, and the inventory of a game's streamed data a
port's builder and stager need. A game port decides what each texture becomes (its rules); this module writes it so
Radical reads it.

    python -I -B tools/texture-subst/subst.py <manifest> summary
    python -I -B tools/texture-subst/subst.py <manifest> verify
    python -I -B tools/texture-subst/subst.py <manifest> sha256
    python -I -B tools/texture-subst/subst.py inventory <Game_Data> [--json out.json] [--include-bundles] [--bundles PATH_OR_GLOB ...] [--bundles-only]
    python -I -B tools/texture-subst/subst.py pack <Game_Data> <dst_dir> [--build <name>] [--format <fmt>] [--max-side <n>] [--preswizzle-dxt] [--no-lz4] [--no-mips] [--include-bundles] [--bundles PATH_OR_GLOB ...] [--bundles-only] [--write-required <data_dir>]
    python -I -B tools/texture-subst/subst.py repack <src_manifest> <dst_dir> [--preswizzle-dxt] [--no-lz4] [--write-required <data_dir>]
    python -I -B tools/texture-subst/subst.py merge <dst_dir> <manifest>... [--build <name>] [--write-required <data_dir>]

Library (a port's builder imports it, as T2D's imports tools/texture-pack/manifest.py):
- encode(rgba, fmt): the stored bytes of one level, rgba an (h, w, 4) uint8 array, rows bottom first (Unity's order,
  which the engine uploads as it is). DXT1 and DXT5 are etcpak's encoders (MIT); DXT1A is DXT1 with one-bit alpha,
  after an earlier Vita port's bc1a.py (MIT, (c) 2026 xob0t); RGBA 4444 is GXM's U4U4U4U4_ABGR.
- mip_chain(rgba, fmt, mips, premultiply_alpha=True): every level, each made from the level before by a box filter
  (on premultiplied alpha by default, or independently per channel when premultiply_alpha=False for normal maps /
  straight-alpha packed data).
- Writer: add() each texture's key, what its asset says (AssetInfo) and its stored bytes; write() lays them out in
  one container, back to back, and writes the manifest. A readable asset is refused unless add() is given
  approved_readable=True: the port's word that the game never reads or writes its pixels on the CPU (the manifest's
  APPROVED_READABLE flag; the engine then substitutes it and creates it not readable). Codec LZ4 when it saves (lz4's block format, no frame).
- read_manifest(): the engine's parse, check for check, in its order.
- verify_pack(manifest): every texture's stored bytes read from its container once, of the manifest's SHA-256, and
  an LZ4 one decoded to exactly its texels' bytes.
- inventory(data_dir): every streamed or inline texel range and every other object's streamed range in the game's
  data (UnityPy), and skippable_streams(manifest, inventory): the stream files every reference to which is a texture
  the pack lists with that very range, so a stager can leave them out (writing REQUIRED_NAME in the data).
"""

import argparse
import gc
import glob
import hashlib
import json
import os
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path

sys.dont_write_bytecode = True

MAGIC = b'RTXS'
FORMAT = 1
NONE = 0xFFFFFFFF
DXT1, DXT1A, DXT5, RGBA4444, RGBA8, A8, R8, P4_ABGR, P8_ABGR = 1, 2, 3, 4, 5, 6, 7, 8, 9
FORMAT_NAMES = {
    DXT1: 'DXT1', DXT1A: 'DXT1A', DXT5: 'DXT5', RGBA4444: 'RGBA4444',
    RGBA8: 'RGBA8', A8: 'A8', R8: 'R8', P4_ABGR: 'P4_ABGR', P8_ABGR: 'P8_ABGR',
}
CODEC_NONE, CODEC_LZ4 = 0, 1
LAYOUT_LINEAR, LAYOUT_GXM_SWIZZLED = 0, 1
LAYOUT_NAMES = {LAYOUT_LINEAR: 'linear', LAYOUT_GXM_SWIZZLED: 'gxm_swizzled'}
INLINE, STREAM = 0, 1
# A texture's flags (texture_subst_manifest.h): the asset is readable and its port approved substituting it.
APPROVED_READABLE = 1
TF_ALPHA8, TF_R8 = 1, 63
MAX_SIDE, MAX_LOGICAL_SIDE = 4096, 16384
MAX_CONTAINERS, MAX_NAMES, MAX_TEXTURES = 256, 65535, 1 << 20
DEFAULT_FOLDER = 'radical-textures'  # <Game_Data>/radical-textures/manifest.bin: the engine's default (texture_subst.h)
# <Game_Data>/radical-textures.required: written by a stager that leaves the game's bytes out, holding the manifest's
# SHA-256 (hex). The engine then refuses to run that data without that very pack (texture_subst::kRequiredName).
REQUIRED_NAME = 'radical-textures.required'
MAX_NAME = 65535
CONTAINER = 'textures.bin'


class SubstError(Exception):
    pass


def level_bytes(fmt, w, h):
    w, h = max(1, w), max(1, h)
    if fmt in (DXT1, DXT1A):
        return ((w + 3) // 4) * ((h + 3) // 4) * 8
    if fmt == DXT5:
        return ((w + 3) // 4) * ((h + 3) // 4) * 16
    if fmt == P4_ABGR:
        return 64 + ((w + 1) // 2) * h
    if fmt == P8_ABGR:
        return 1024 + w * h
    return w * h * {RGBA4444: 2, RGBA8: 4, A8: 1, R8: 1}[fmt]


def chain_bytes(fmt, w, h, mips):
    return sum(level_bytes(fmt, max(1, w >> m), max(1, h >> m)) for m in range(mips))


def is_pow2(v):
    return v > 0 and v & (v - 1) == 0


def max_mips(w, h):
    return max(w, h).bit_length()


BLOCK = (DXT1, DXT1A, DXT5)
PALETTED = (P4_ABGR, P8_ABGR)


def layout_supported(layout, fmt):
    if layout == LAYOUT_LINEAR:
        return fmt in FORMAT_NAMES
    if layout == LAYOUT_GXM_SWIZZLED:
        return fmt in BLOCK
    return False


def target_layout(fmt, preswizzle_dxt=False):
    """Target stored layout for `fmt` under opt-in `preswizzle_dxt`."""
    return LAYOUT_GXM_SWIZZLED if preswizzle_dxt and fmt in BLOCK else LAYOUT_LINEAR


def gxm_chain_levels(w, h, mips):
    """Levels a swizzled w x h GXM texture holds of `mips` (runtime/gfx/gxm/gxm_mips.h chain_levels)."""
    shorter = max(1, min(w, h))
    return max(1, min(mips, shorter.bit_length()))


def _swizzle_elements(data, bw, bh, elem_bytes):
    """GXM Morton swizzle of a power-of-two (bw x bh) grid of `elem_bytes`-byte elements (Y in even bits, X in odd
    bits, over min(bw, bh) squares laid out along the longer axis). Matches runtime/gfx/gxm/gxm_swizzle.h byte for
    byte and uses explicit dtypes so wasm32 (Pyodide) and 64-bit Python agree."""
    need = bw * bh * elem_bytes
    if len(data) != need:
        raise SubstError(f'swizzle expected {need} bytes for {bw}x{bh}x{elem_bytes}, got {len(data)}')
    if not (is_pow2(bw) and is_pow2(bh)):
        raise SubstError(f'swizzle element grid {bw}x{bh} must be powers of two')
    side = min(bw, bh)
    if side == 1:
        return bytes(data)
    np = _np()
    k = side.bit_length() - 1
    nsq = max(bw, bh) // side
    arr = np.frombuffer(data, dtype=np.uint8).reshape(bh, bw, elem_bytes)
    if bw > bh:
        arr = arr.reshape(side, nsq, side, elem_bytes).transpose(1, 0, 2, 3)
    else:
        arr = arr.reshape(nsq, side, side, elem_bytes)
    arr = arr.reshape((nsq,) + (2,) * k + (2,) * k + (elem_bytes,))
    # Morton bits from MSB to LSB: x_{k-1}, y_{k-1}, ..., x_0, y_0 (y in even bits, x in odd bits).
    perm = [0]
    for j in range(k):
        perm.append(1 + k + j)  # x bit
        perm.append(1 + j)      # y bit
    perm.append(1 + 2 * k)
    return np.ascontiguousarray(arr.transpose(perm)).tobytes()


def _unswizzle_elements(data, bw, bh, elem_bytes):
    """Exact inverse of _swizzle_elements: restores linear row order from GXM Morton layout."""
    need = bw * bh * elem_bytes
    if len(data) != need:
        raise SubstError(f'unswizzle expected {need} bytes for {bw}x{bh}x{elem_bytes}, got {len(data)}')
    if not (is_pow2(bw) and is_pow2(bh)):
        raise SubstError(f'unswizzle element grid {bw}x{bh} must be powers of two')
    side = min(bw, bh)
    if side == 1:
        return bytes(data)
    np = _np()
    k = side.bit_length() - 1
    nsq = max(bw, bh) // side
    arr = np.frombuffer(data, dtype=np.uint8).reshape((nsq,) + (2,) * (2 * k) + (elem_bytes,))
    perm = [0] + [1 + 2 * j + 1 for j in range(k)] + [1 + 2 * j for j in range(k)] + [1 + 2 * k]
    arr = arr.transpose(perm).reshape(nsq, side, side, elem_bytes)
    if bw > bh:
        arr = arr.transpose(1, 0, 2, 3).reshape(bh, bw, elem_bytes)
    else:
        arr = arr.reshape(bh, bw, elem_bytes)
    return np.ascontiguousarray(arr).tobytes()


def _transform_dxt_chain(fmt, w, h, mips, data, elem_fn, what):
    if fmt not in BLOCK:
        raise SubstError(f'{what}: GXM swizzled layout is only supported for DXT formats')
    check_stored(fmt, w, h, mips, what)
    need = chain_bytes(fmt, w, h, mips)
    if len(data) != need:
        raise SubstError(f'{what}: {len(data)} bytes, not {FORMAT_NAMES[fmt]} {w}x{h} ({mips} mips) {need} bytes')
    elem_bytes = 8 if fmt in (DXT1, DXT1A) else 16
    gxm_levels = gxm_chain_levels(w, h, mips)
    out = []
    pos = 0
    for m in range(gxm_levels):
        lw, lh = max(1, w >> m), max(1, h >> m)
        bw, bh = (lw + 3) // 4, (lh + 3) // 4
        n = bw * bh * elem_bytes
        out.append(elem_fn(data[pos:pos + n], bw, bh, elem_bytes))
        pos += n
    if pos < len(data):
        out.append(bytes(data[pos:]))  # trailing PC levels beyond GXM's shorter-side mip limit
    return b''.join(out)


def swizzle_dxt_chain(fmt, w, h, mips, data):
    """Converts a linear DXT1/DXT1A/DXT5 mip chain into GXM Morton-swizzled block order per mip for levels within
    GXM's shorter-side limit (gxm_chain_levels), preserving any trailing PC levels verbatim."""
    return _transform_dxt_chain(fmt, w, h, mips, data, _swizzle_elements, 'swizzle_dxt_chain')


def unswizzle_dxt_chain(fmt, w, h, mips, data):
    """Restores linear DXT1/DXT1A/DXT5 block row order from a pre-swizzled chain (inverse of swizzle_dxt_chain)."""
    return _transform_dxt_chain(fmt, w, h, mips, data, _unswizzle_elements, 'unswizzle_dxt_chain')


def payload_from_linear(fmt, w, h, mips, linear: bytes, layout=LAYOUT_LINEAR):
    """Converts linear row-order texels into `layout` (validating format/layout compatibility and byte length)."""
    if layout not in LAYOUT_NAMES:
        raise SubstError(f'unknown layout {layout}')
    if not layout_supported(layout, fmt):
        raise SubstError('GXM swizzled layout is only supported for DXT formats')
    check_stored(fmt, w, h, mips, 'payload_from_linear')
    need = chain_bytes(fmt, w, h, mips)
    if len(linear) != need:
        raise SubstError(f'payload_from_linear: {len(linear)} bytes, not {FORMAT_NAMES[fmt]} {w}x{h} ({mips} mips) {need} bytes')
    if layout == LAYOUT_GXM_SWIZZLED:
        return swizzle_dxt_chain(fmt, w, h, mips, linear)
    return bytes(linear)


def payload_to_linear(record: 'Record', payload: bytes):
    """Converts a record's decompressed texel bytes back to linear row order regardless of `record.layout`."""
    if record.layout not in LAYOUT_NAMES or not layout_supported(record.layout, record.fmt):
        raise SubstError(f'{record.asset.name}: unsupported layout {record.layout} for {FORMAT_NAMES.get(record.fmt, record.fmt)}')
    need = chain_bytes(record.fmt, record.width, record.height, record.mips)
    if len(payload) != need:
        raise SubstError(f'{record.asset.name}: payload is {len(payload)} bytes, not {need}')
    if record.layout == LAYOUT_GXM_SWIZZLED:
        return unswizzle_dxt_chain(record.fmt, record.width, record.height, record.mips, payload)
    return bytes(payload)


def read_payload(manifest_path, record: 'Record', manifest: 'Manifest | None' = None):
    """Reads `record`'s stored bytes from its container beside `manifest_path`, checks its SHA-256, and LZ4-decompresses
    if needed, returning the decompressed texel bytes in `record.layout`."""
    manifest_path = Path(manifest_path)
    m = manifest if manifest is not None else read_manifest(manifest_path.read_bytes())
    if record.container >= len(m.containers):
        raise SubstError(f'{record.asset.name}: container index {record.container} out of range')
    cname = m.containers[record.container][0]
    with open(manifest_path.parent / cname, 'rb') as f:
        f.seek(record.offset)
        stored = f.read(record.stored_size)
    if len(stored) != record.stored_size or hashlib.sha256(stored).digest() != record.sha256:
        raise SubstError(f'{record.file} {record.path_id} ({record.asset.name}): stored bytes fail their SHA-256')
    if record.codec == CODEC_LZ4:
        import lz4.block

        out = lz4.block.decompress(stored, uncompressed_size=record.texel_bytes)
        if len(out) != record.texel_bytes:
            raise SubstError(f'{record.asset.name}: LZ4 block decodes to {len(out)} bytes, not {record.texel_bytes}')
        return out
    return stored


def read_linear_payload(manifest_path, record: 'Record', manifest: 'Manifest | None' = None):
    """Reads and decompresses `record` from the pack and returns its texel bytes in linear row order regardless of
    `record.layout` (so staging/browser-builder verifiers can hash linear texels uniformly)."""
    return payload_to_linear(record, read_payload(manifest_path, record, manifest=manifest))


def check_stored(fmt, w, h, mips, at):
    """The engine's rules for a stored size: sides 1 to 4096, powers of two of at least 4 for the block formats (D3D11
    makes them only of whole blocks), one mip for paletted formats, and one mip when a side isn't a power of two."""
    if not (0 < w <= MAX_SIDE and 0 < h <= MAX_SIDE):
        raise SubstError(f'{at}: stored sides must be 1 to 4096')
    pot = is_pow2(w) and is_pow2(h)
    if fmt in BLOCK and not pot:
        raise SubstError(f"{at}: a block format's sides must be powers of two")
    if fmt in BLOCK and (w < 4 or h < 4):
        raise SubstError(f"{at}: a block format's sides must be at least 4")
    if not 1 <= mips <= max_mips(w, h):
        raise SubstError(f'{at}: more mips than the stored size has')
    if fmt in PALETTED and mips != 1:
        raise SubstError(f'{at}: paletted formats take one mip')
    if not pot and mips != 1:
        raise SubstError(f"{at}: sides that aren't powers of two take one mip")


# ---- what the asset says, and the records ----

@dataclass
class AssetInfo:
    """A Texture2D asset's fields, as the engine reads them (render/texture_subst.cpp mismatch())."""
    name: str
    width: int
    height: int
    texture_format: int
    mip_count: int
    complete_image_size: int
    data_kind: int           # INLINE or STREAM
    stream_path: str | None  # m_StreamData.path (STREAM)
    data_offset: int         # m_StreamData.offset (STREAM), 0 (INLINE)
    data_size: int           # m_StreamData.size (STREAM), the image data's size (INLINE)
    source_sha256: bytes = b'\0' * 32
    readable: bool = False   # m_IsReadable (in the manifest: APPROVED_READABLE, which only an approved one gets)


@dataclass
class Record:
    file: str
    path_id: int
    asset: AssetInfo
    fmt: int
    codec: int
    mips: int
    width: int
    height: int
    container: int
    offset: int
    stored_size: int
    sha256: bytes
    texel_bytes: int = 0
    layout: int = LAYOUT_LINEAR


@dataclass
class Manifest:
    build: str
    containers: list = field(default_factory=list)  # [(name, size)]
    names: list = field(default_factory=list)
    textures: list = field(default_factory=list)  # [Record], by (file index, path_id)

    def find(self, file, path_id):
        low = file.lower()
        for r in self.textures:
            if r.file.lower() == low and r.path_id == path_id:
                return r
        return None


def _plain(name):
    return bool(name) and name not in ('.', '..') and not any(c in name for c in '/\\:') and all(ord(c) >= 0x20 for c in name)


def _data_name(name):
    return bool(name) and all(_plain(p) for p in name.split('/'))


# ---- the reader: the engine's parse, check for check ----

class _Reader:
    def __init__(self, b):
        self.b, self.pos = b, 0

    def left(self):
        return len(self.b) - self.pos

    def take(self, n):
        if n > self.left():
            raise SubstError('truncated')
        v = self.b[self.pos:self.pos + n]
        self.pos += n
        return v

    def u(self, n):
        return int.from_bytes(self.take(n), 'little')

    def s(self, lo, hi):
        n = self.u(2)
        if n < lo or n > hi or n > self.left():
            raise SubstError('bad string')
        return self.take(n).decode('utf-8', 'surrogateescape')


def read_manifest(data):
    r = _Reader(bytes(data))
    if r.take(4) != MAGIC:
        raise SubstError('not a texture substitution manifest')
    fmt = r.u(4)
    if fmt != FORMAT:
        raise SubstError(f'format {fmt} (this tool reads 1)')
    if r.u(4) != 0:
        raise SubstError('unknown flags')
    m = Manifest(build=r.s(1, 128))
    nc, nn, nt = r.u(4), r.u(4), r.u(4)
    if not 1 <= nc <= MAX_CONTAINERS or not 1 <= nn <= MAX_NAMES or nt > MAX_TEXTURES:
        raise SubstError('counts out of range')
    if nc * 10 + nn * 3 + nt * 150 > r.left():
        raise SubstError("counts past the file's end")
    for _ in range(nc):
        name = r.s(1, 255)
        size = r.u(8)
        if not _plain(name) or size == 0 or any(c.lower() == name.lower() for c, _ in m.containers):
            raise SubstError(f'container {name!r}: bad, empty or repeated')
        m.containers.append((name, size))
    for _ in range(nn):
        name = r.s(1, 255)
        if not _data_name(name):
            raise SubstError(f'name {name!r}: bad')
        m.names.append(name)
    ranges = [[] for _ in range(nc)]
    prev = None
    for i in range(nt):
        fi, pid = r.u(4), struct.unpack('<q', r.take(8))[0]
        aname = r.s(0, MAX_NAME)
        w, h, tf, mipc, complete = r.u(4), r.u(4), struct.unpack('<i', r.take(4))[0], struct.unpack('<i', r.take(4))[0], r.u(4)
        kind, flags = r.u(1), r.u(1)
        res = r.take(2)
        sf, doff, dsize = r.u(4), r.u(8), r.u(8)
        ssha = r.take(32)
        sfmt, codec, mips, layout = r.u(1), r.u(1), r.u(1), r.u(1)
        sw, sh, cont, off, stored = r.u(2), r.u(2), r.u(4), r.u(8), r.u(8)
        sha = r.take(32)
        at = f'texture {i}'
        if res != b'\0\0':
            raise SubstError(f"{at}: reserved bytes aren't 0")
        if flags & ~APPROVED_READABLE:
            raise SubstError(f'{at}: unknown flags')
        if fi >= nn:
            raise SubstError(f'{at}: file index past the names')
        if prev is not None and (prev[0] > fi or (prev[0] == fi and prev[1] >= pid)):
            raise SubstError(f'{at}: out of order or repeated')
        prev = (fi, pid)
        if not (0 < w <= MAX_LOGICAL_SIDE and 0 < h <= MAX_LOGICAL_SIDE) or not 1 <= mipc <= 15:
            raise SubstError(f'{at}: logical size or mip count out of range')
        if kind == STREAM:
            if sf >= nn or dsize == 0:
                raise SubstError(f'{at}: bad stream')
        elif kind == INLINE:
            if sf != NONE or doff:
                raise SubstError(f'{at}: inline data with a stream')
        else:
            raise SubstError(f'{at}: unknown data kind')
        if sfmt not in FORMAT_NAMES:
            raise SubstError(f'{at}: unknown stored format')
        if layout not in LAYOUT_NAMES:
            raise SubstError(f'{at}: unknown layout')
        if not layout_supported(layout, sfmt):
            raise SubstError(f'{at}: GXM swizzled layout is only supported for DXT formats')
        if (sfmt == A8 and tf != TF_ALPHA8) or (sfmt == R8 and tf != TF_R8):
            raise SubstError(f'{at}: A8/R8 for an asset of another format')
        check_stored(sfmt, sw, sh, mips, at)
        if ssha == bytes(32):
            raise SubstError(f"{at}: no SHA-256 of the asset's texels")
        texels = chain_bytes(sfmt, sw, sh, mips)
        if codec == CODEC_NONE:
            if stored != texels:
                raise SubstError(f"{at}: stored size isn't its texels' bytes")
        elif codec == CODEC_LZ4:
            if stored == 0 or stored > texels + texels // 255 + 16:
                raise SubstError(f'{at}: LZ4 block size out of range')
        else:
            raise SubstError(f'{at}: unknown codec')
        if cont >= nc:
            raise SubstError(f'{at}: container index past the containers')
        csize = m.containers[cont][1]
        if off > csize or stored > csize - off:
            raise SubstError(f"{at}: range past its container's end")
        ranges[cont].append((off, stored))
        info = AssetInfo(aname, w, h, tf, mipc, complete, kind, m.names[sf] if kind == STREAM else None, doff, dsize, ssha,
                         bool(flags & APPROVED_READABLE))
        m.textures.append(Record(m.names[fi], pid, info, sfmt, codec, mips, sw, sh, cont, off, stored, sha, texels, layout))
    if r.left():
        raise SubstError('trailing bytes')
    for c, v in enumerate(ranges):
        if not v:
            raise SubstError(f'container {m.containers[c][0]}: no texture is in it')
        end = 0
        for off, size in sorted(v):
            if off < end:
                raise SubstError(f'container {m.containers[c][0]}: two ranges overlap')
            if off > end:
                raise SubstError(f'container {m.containers[c][0]}: a gap no texture covers')
            end = off + size
        if end != m.containers[c][1]:
            raise SubstError(f"container {m.containers[c][0]}: its ranges don't add up to its size")
    return m


# ---- the writer ----

class Writer:
    """Collects textures, then write(folder) writes <folder>/manifest.bin and its container."""

    def __init__(self, build, lz4=True, preswizzle_dxt=False):
        if not 1 <= len(build.encode()) <= 128:
            raise SubstError('the build name must be 1 to 128 bytes')
        self.build, self.lz4, self.preswizzle_dxt = build, lz4, bool(preswizzle_dxt)
        self.items = []

    def _check_record(self, asset: AssetInfo, fmt, width, height, mips, layout, approved_readable):
        if asset.readable != approved_readable:
            raise SubstError(f"{asset.name}: readable, and not approved (the engine never substitutes one)" if asset.readable
                             else f"{asset.name}: approved readable, but the asset isn't readable")
        if fmt not in FORMAT_NAMES:
            raise SubstError(f'unknown stored format {fmt}')
        if layout not in LAYOUT_NAMES:
            raise SubstError(f'{asset.name}: unknown layout {layout}')
        if not layout_supported(layout, fmt):
            raise SubstError(f'{asset.name}: GXM swizzled layout is only supported for DXT formats')
        check_stored(fmt, width, height, mips, asset.name)
        if len(asset.name.encode('utf-8', 'surrogateescape')) > MAX_NAME:
            raise SubstError(f'{asset.name[:40]}...: a name over {MAX_NAME} bytes')
        if len(asset.source_sha256) != 32 or asset.source_sha256 == bytes(32):
            raise SubstError(f"{asset.name}: no SHA-256 of the asset's own texels (the engine checks them)")

    def add(self, file, path_id, asset: AssetInfo, fmt, width, height, mips, texels: bytes, approved_readable=False,
            layout=None):
        if layout is None:
            if self.preswizzle_dxt and fmt in BLOCK:
                self._check_record(asset, fmt, width, height, mips, LAYOUT_GXM_SWIZZLED, approved_readable)
                texels = swizzle_dxt_chain(fmt, width, height, mips, texels)
                layout = LAYOUT_GXM_SWIZZLED
            else:
                layout = LAYOUT_LINEAR
                self._check_record(asset, fmt, width, height, mips, layout, approved_readable)
        else:
            self._check_record(asset, fmt, width, height, mips, layout, approved_readable)
        need = chain_bytes(fmt, width, height, mips)
        if len(texels) != need:
            raise SubstError(f"{asset.name}: {len(texels)} bytes, not {fmt}'s {need}")
        codec, stored = CODEC_NONE, bytes(texels)
        if self.lz4:
            import lz4.block

            block = lz4.block.compress(texels, mode='high_compression', compression=9, store_size=False)
            if len(block) < len(texels):
                codec, stored = CODEC_LZ4, block
        self.items.append((file, path_id, asset, fmt, codec, mips, width, height, stored, need, layout))

    def add_stored(self, file, path_id, asset: AssetInfo, fmt, width, height, mips, stored: bytes, codec,
                   layout=LAYOUT_LINEAR, approved_readable=False):
        """Adds already-encoded (and optionally LZ4-compressed) bytes verbatim, preserving layout and codec (for
        merging worker packs or repacking unchanged records without re-compressing)."""
        self._check_record(asset, fmt, width, height, mips, layout, approved_readable)
        need = chain_bytes(fmt, width, height, mips)
        stored = bytes(stored)
        if codec == CODEC_NONE:
            if len(stored) != need:
                raise SubstError(f"{asset.name}: stored size {len(stored)} isn't its texels' {need} bytes")
        elif codec == CODEC_LZ4:
            if len(stored) == 0 or len(stored) > need + need // 255 + 16:
                raise SubstError(f'{asset.name}: LZ4 block size {len(stored)} out of range')
        else:
            raise SubstError(f'{asset.name}: unknown codec {codec}')
        self.items.append((file, path_id, asset, fmt, codec, mips, width, height, stored, need, layout))

    @staticmethod
    def _unpack_item(it):
        """Normalizes a Writer.items entry, supporting both legacy 10-field tuples (defaulting layout to
        LAYOUT_LINEAR for existing port browser builders) and 11-field tuples with trailing layout."""
        if len(it) == 10:
            file, pid, asset, fmt, codec, mips, w, h, stored, texels = it
            layout = LAYOUT_LINEAR
        elif len(it) == 11:
            file, pid, asset, fmt, codec, mips, w, h, stored, texels, layout = it
        else:
            raise SubstError(f'bad writer item tuple of length {len(it)} (expected 10 or 11)')
        if layout not in LAYOUT_NAMES:
            raise SubstError(f'{asset.name}: unknown layout {layout}')
        if not layout_supported(layout, fmt):
            raise SubstError(f'{asset.name}: GXM swizzled layout is only supported for DXT formats')
        return file, pid, asset, fmt, codec, mips, w, h, stored, texels, layout

    def write(self, folder, manifest_name='manifest.bin', file_order=None):
        folder = Path(folder)
        folder.mkdir(parents=True, exist_ok=True)
        names = []
        index = {}
        lower_names = {}

        def name_index(n):
            if not _data_name(n):
                raise SubstError(f'name {n!r}: not a data-relative name')
            low = n.lower()
            prev = lower_names.get(low)
            if prev is not None and prev != n:
                raise SubstError(f'name {n!r} collides case-insensitively with {prev!r}')
            if n not in index:
                index[n] = len(names)
                lower_names[low] = n
                names.append(n)
            return index[n]

        unpacked = [self._unpack_item(it) for it in self.items]
        if file_order is not None:
            rank = {fname.lower(): idx for idx, fname in enumerate(file_order)}
            fallback = len(rank)
            items = sorted(unpacked, key=lambda it: (rank.get(it[0].lower(), fallback), it[0].lower(), it[0], it[1]))
            for it in items:
                name_index(it[0])
            for it in items:
                if it[2].data_kind == STREAM:
                    name_index(it[2].stream_path)
        else:
            for it in unpacked:
                name_index(it[0])
            for it in unpacked:
                if it[2].data_kind == STREAM:
                    name_index(it[2].stream_path)
            items = sorted(unpacked, key=lambda it: (index[it[0]], it[1]))
        seen_keys = set()
        for it in items:
            key = (it[0].lower(), it[1])
            if key in seen_keys:
                raise SubstError(f'{it[0]} {it[1]} added twice')
            seen_keys.add(key)
        if not items:
            raise SubstError('no textures')
        tmp = folder / (CONTAINER + '.tmp')
        records, offset = [], 0
        with open(tmp, 'wb') as f:
            for file, pid, asset, fmt, codec, mips, w, h, stored, texels, layout in items:
                f.write(stored)
                records.append((file, pid, asset, fmt, codec, mips, layout, w, h, offset, len(stored),
                                hashlib.sha256(stored).digest()))
                offset += len(stored)
        out = bytearray()
        out += MAGIC + struct.pack('<II', FORMAT, 0)
        b = self.build.encode()
        out += struct.pack('<H', len(b)) + b
        out += struct.pack('<III', 1, len(names), len(records))
        c = CONTAINER.encode()
        out += struct.pack('<H', len(c)) + c + struct.pack('<Q', offset)
        for n in names:
            e = n.encode()
            out += struct.pack('<H', len(e)) + e
        for file, pid, a, fmt, codec, mips, layout, w, h, off, size, sha in records:
            an = a.name.encode('utf-8', 'surrogateescape')  # whole: the engine compares the whole name
            out += struct.pack('<Iq', index[file], pid) + struct.pack('<H', len(an)) + an
            out += struct.pack('<IIiiI', a.width, a.height, a.texture_format, max(1, a.mip_count), a.complete_image_size)
            out += struct.pack('<BB2x', a.data_kind, APPROVED_READABLE if a.readable else 0)
            out += struct.pack('<IQQ', index[a.stream_path] if a.data_kind == STREAM else NONE, a.data_offset, a.data_size)
            out += a.source_sha256
            out += struct.pack('<BBBBHHIQQ', fmt, codec, mips, layout, w, h, 0, off, size) + sha
        read_manifest(out)  # what it wrote is what the engine reads
        os.replace(tmp, folder / CONTAINER)
        mtmp = folder / (manifest_name + '.tmp')
        mtmp.write_bytes(out)
        os.replace(mtmp, folder / manifest_name)
        return folder / manifest_name


def manifest_sha256(manifest_path):
    """Lower-case hex SHA-256 of a manifest file (what radical-textures.required holds)."""
    return hashlib.sha256(Path(manifest_path).read_bytes()).hexdigest()


def write_required(data_dir, manifest_path):
    """Writes <data_dir>/radical-textures.required with manifest_path's SHA-256 (64 hex chars + LF, 65 bytes on
    every platform). Returns (path, digest)."""
    digest = manifest_sha256(manifest_path)
    out = Path(data_dir) / REQUIRED_NAME
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_name(out.name + '.tmp')
    tmp.write_bytes((digest + '\n').encode('ascii'))
    os.replace(tmp, out)
    return out, digest


def _read_pack_blobs(manifest_path):
    """Verifies manifest_path and returns (Manifest, [stored_bytes per record])."""
    manifest_path = Path(manifest_path)
    m, _ = verify_pack(manifest_path)
    folder = manifest_path.parent
    blobs = [None] * len(m.textures)
    by_container = {}
    for idx, r in enumerate(m.textures):
        by_container.setdefault(r.container, []).append((idx, r))
    for c, (name, _) in enumerate(m.containers):
        with open(folder / name, 'rb') as f:
            for idx, r in sorted(by_container.get(c, []), key=lambda it: it[1].offset):
                f.seek(r.offset)
                blobs[idx] = f.read(r.stored_size)
    return m, blobs


def merge_packs(manifest_paths, folder, build=None, manifest_name='manifest.bin', required_dir=None, file_order=None):
    """Merges verified partial packs (e.g. from parallel CLI or browser workers) into one pack under `folder`,
    preserving each record's layout, codec, stored bytes and approved_readable flag. Deterministic and independent of
    `manifest_paths` order: records and file tables are ordered by `file_order` (when provided) or canonically by
    `(file.lower(), file, path_id)`. Optionally writes radical-textures.required (65-byte LF) in `required_dir`."""
    paths = [Path(p) for p in manifest_paths]
    if not paths:
        raise SubstError('merge_packs requires at least one manifest')
    packs = [_read_pack_blobs(p) for p in paths]
    builds = {m.build for m, _ in packs}
    if build is None:
        if len(builds) != 1:
            raise SubstError(f'input packs have different builds: {sorted(builds)}')
        build = next(iter(builds))
    entries = []
    for m, blobs in packs:
        for r, stored in zip(m.textures, blobs):
            entries.append((r, stored))
    if file_order is not None:
        rank = {name.lower(): idx for idx, name in enumerate(file_order)}
        fallback = len(rank)
        entries.sort(key=lambda e: (rank.get(e[0].file.lower(), fallback), e[0].file.lower(), e[0].file, e[0].path_id))
    else:
        entries.sort(key=lambda e: (e[0].file.lower(), e[0].file, e[0].path_id))
    w = Writer(build, lz4=False)
    for r, stored in entries:
        w.add_stored(r.file, r.path_id, r.asset, r.fmt, r.width, r.height, r.mips, stored, r.codec,
                     layout=r.layout, approved_readable=r.asset.readable)
    out = w.write(folder, manifest_name=manifest_name, file_order=file_order)
    if required_dir is not None:
        write_required(required_dir, out)
    return out


def repack(src_manifest, dst_folder, preswizzle_dxt=False, lz4=True, manifest_name='manifest.bin', required_dir=None):
    """Rewrites a verified pack into `dst_folder`, optionally converting DXT1/DXT1A/DXT5 records between linear and
    GXM-swizzled layout and recompressing transformed records with LZ4-HC (keeping raw when smaller or equal).
    Ineligible formats (such as A8, RGBA4444, RGBA8, P4_ABGR, P8_ABGR) are left untouched unless --no-lz4 is asked."""
    m, blobs = _read_pack_blobs(src_manifest)
    target_dxt_layout = LAYOUT_GXM_SWIZZLED if preswizzle_dxt else LAYOUT_LINEAR
    w = Writer(m.build, lz4=lz4)
    for r, stored in zip(m.textures, blobs):
        want_layout = target_dxt_layout if r.fmt in BLOCK else r.layout
        if want_layout != r.layout:
            raw = stored
            if r.codec == CODEC_LZ4:
                import lz4.block

                raw = lz4.block.decompress(stored, uncompressed_size=r.texel_bytes)
            if want_layout == LAYOUT_GXM_SWIZZLED:
                raw = swizzle_dxt_chain(r.fmt, r.width, r.height, r.mips, raw)
            else:
                raw = unswizzle_dxt_chain(r.fmt, r.width, r.height, r.mips, raw)
            w.add(r.file, r.path_id, r.asset, r.fmt, r.width, r.height, r.mips, raw,
                  approved_readable=r.asset.readable, layout=want_layout)
        elif not lz4 and r.codec == CODEC_LZ4:
            import lz4.block

            raw = lz4.block.decompress(stored, uncompressed_size=r.texel_bytes)
            w.add(r.file, r.path_id, r.asset, r.fmt, r.width, r.height, r.mips, raw,
                  approved_readable=r.asset.readable, layout=r.layout)
        else:
            w.add_stored(r.file, r.path_id, r.asset, r.fmt, r.width, r.height, r.mips, stored, r.codec,
                         layout=r.layout, approved_readable=r.asset.readable)
    out = w.write(dst_folder, manifest_name=manifest_name)
    verify_pack(out)
    if required_dir is not None:
        write_required(required_dir, out)
    return out


# ---- verification ----

def verify_pack(manifest_path):
    """Checks every texture as the engine does before it uploads one. Returns (manifest, {file name: SHA-256 hex}) of
    the pack's files; raises SubstError on the first that fails."""
    manifest_path = Path(manifest_path)
    data = manifest_path.read_bytes()
    m = read_manifest(data)
    seen_names = {}
    for n in m.names:
        low = n.lower()
        prev = seen_names.get(low)
        if prev is not None:
            raise SubstError(f'name {n!r} collides case-insensitively with {prev!r}')
        seen_names[low] = n
    folder = manifest_path.parent
    digests = {manifest_path.name: hashlib.sha256(data).hexdigest()}
    try:
        import lz4.block
    except ImportError:  # pragma: no cover
        lz4 = None
    by_container = {}
    for r in m.textures:
        by_container.setdefault(r.container, []).append(r)
    for c, (name, size) in enumerate(m.containers):
        p = folder / name
        st = os.lstat(p)
        import stat as _stat

        if not _stat.S_ISREG(st.st_mode) or st.st_size != size:
            raise SubstError(f'{name}: not a regular file of {size} bytes')
        h = hashlib.sha256()
        with open(p, 'rb') as f:
            for r in sorted(by_container.get(c, []), key=lambda r: r.offset):
                f.seek(r.offset)
                b = f.read(r.stored_size)
                h.update(b)
                if len(b) != r.stored_size or hashlib.sha256(b).digest() != r.sha256:
                    raise SubstError(f'{r.file} {r.path_id} ({r.asset.name}): stored bytes fail their SHA-256')
                if r.codec == CODEC_LZ4 and lz4 is not None:
                    try:
                        out = lz4.block.decompress(b, uncompressed_size=r.texel_bytes)
                    except Exception as e:  # noqa: BLE001
                        raise SubstError(f'{r.asset.name}: LZ4 block does not decode ({e})')
                    if len(out) != r.texel_bytes:
                        raise SubstError(f'{r.asset.name}: LZ4 block decodes to {len(out)} bytes, not {r.texel_bytes}')
        digests[name] = h.hexdigest()
    return m, digests


# ---- texels ----

def _np():
    import numpy as np

    return np


def bc1a_encode(rgba, encode_dxt1):
    """DXT1 with one-bit alpha (after an earlier Vita port's bc1a.py, MIT, (c) 2026 xob0t): blocks without a
    transparent texel are encode_dxt1's four-colour blocks; blocks with one are three-colour blocks (colour0 <=
    colour1), endpoints the darkest and brightest opaque texels, each opaque texel the nearest of the two and their
    midpoint, transparent ones (alpha < 128) index 3, which samples as transparent black."""
    np = _np()
    h, w = rgba.shape[:2]
    four = np.frombuffer(encode_dxt1(rgba), dtype='<u4').reshape(h // 4, w // 4, 2).copy()
    blocks = rgba.reshape(h // 4, 4, w // 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(h // 4, w // 4, 16, 4)
    transparent = blocks[..., 3] < 128
    mixed = transparent.any(axis=2)
    if not mixed.any():
        return four.tobytes()
    sel, clear = blocks[mixed], transparent[mixed]
    rgb = sel[..., :3].astype(np.int32)
    lum = rgb @ np.array([77, 150, 29], dtype=np.int64)  # int64 whatever the platform's default int (wasm32: 32 bits)
    big = np.iinfo(np.int64).max
    lo = np.take_along_axis(rgb, np.where(clear, big, lum).argmin(axis=1)[:, None, None], axis=1)[:, 0]
    hi = np.take_along_axis(rgb, np.where(clear, -1, lum).argmax(axis=1)[:, None, None], axis=1)[:, 0]

    def to565(c):
        c = c.astype(np.int32)
        return (((c[..., 0] * 31 + 127) // 255) << 11) | (((c[..., 1] * 63 + 127) // 255) << 5) | ((c[..., 2] * 31 + 127) // 255)

    def from565(c):
        c = c.astype(np.int32)
        r, g, b = (c >> 11) & 31, (c >> 5) & 63, c & 31
        return np.stack([(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)], axis=-1)

    cl, ch = to565(lo), to565(hi)
    c0, c1 = np.minimum(cl, ch), np.maximum(cl, ch)
    p0, p1 = from565(c0), from565(c1)
    palette = np.stack([p0, p1, (p0 + p1) // 2], axis=1)
    dist = ((rgb[:, :, None, :] - palette[:, None, :, :]) ** 2).sum(axis=3)
    index = np.where(clear, 3, dist.argmin(axis=2)).astype(np.uint32)
    bits = (index << (2 * np.arange(16, dtype=np.uint32))).sum(axis=1).astype(np.uint32)
    four[mixed] = np.stack([c0.astype(np.uint32) | (c1.astype(np.uint32) << 16), bits], axis=1)
    return four.tobytes()


def bc1_decode(data, w, h):
    """RGBA (h, w, 4) of BC1 blocks (three-colour blocks' index 3 transparent black), for checks."""
    np = _np()
    bw, bh = (w + 3) // 4, (h + 3) // 4
    raw = np.frombuffer(data, dtype='<u4').reshape(bh, bw, 2)
    c0, c1 = raw[..., 0] & 0xFFFF, raw[..., 0] >> 16

    def from565(c):
        c = c.astype(np.int32)
        r, g, b = (c >> 11) & 31, (c >> 5) & 63, c & 31
        return np.stack([(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)], axis=-1)

    e0, e1 = from565(c0), from565(c1)
    four = c0 > c1
    p2 = np.where(four[..., None], (2 * e0 + e1) // 3, (e0 + e1) // 2)
    p3 = np.where(four[..., None], (e0 + 2 * e1) // 3, 0)
    palette = np.stack([e0, e1, p2, p3], axis=2)
    alpha = np.stack([np.full(four.shape, 255)] * 3 + [np.where(four, 255, 0)], axis=2)
    index = (raw[..., 1][..., None] >> (2 * np.arange(16, dtype=np.uint32))) & 3
    rgb = np.take_along_axis(palette, index[..., None].astype(np.int64), axis=2)
    a = np.take_along_axis(alpha, index.astype(np.int64), axis=2)
    out = np.concatenate([rgb, a[..., None]], axis=3).astype(np.uint8)
    return out.reshape(bh, bw, 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(bh * 4, bw * 4, 4)[:h, :w]


def _pad4(rgba):
    np = _np()
    h, w = rgba.shape[:2]
    if h % 4 == 0 and w % 4 == 0:
        return np.ascontiguousarray(rgba)
    out = np.zeros(((h + 3) // 4 * 4, (w + 3) // 4 * 4, 4), np.uint8)
    out[:h, :w] = rgba
    out[h:, :w] = rgba[h - 1:h, :, :] if h else 0
    out[:, w:] = out[:, w - 1:w, :]
    return out


def _normalize_transparent(rgba):
    """Contiguous (h, w, 4) uint8 array with every alpha == 0 pixel normalized to (0, 0, 0, 0)."""
    np = _np()
    a = np.ascontiguousarray(rgba, dtype=np.uint8)
    if a.ndim != 3 or a.shape[2] != 4:
        raise SubstError(f'expected (h, w, 4) RGBA uint8 array, got shape {a.shape}')
    if (a[..., 3] == 0).any():
        a = a.copy()
        a[a[..., 3] == 0] = 0
    return a


def count_unique_colors(rgba):
    """Unique RGBA8 colors after normalizing transparent pixels (alpha == 0) to (0, 0, 0, 0)."""
    np = _np()
    norm = _normalize_transparent(rgba)
    packed = norm.view('<u4')[..., 0]
    return int(np.unique(packed).size)


def _quantize_palette_rgba(uniq_u32, uniq_rgba, counts, max_colors):
    """Deterministic weighted median-cut quantizer over unique RGBA8 colors (int64 arithmetic, platform-independent).
    Preserves exact (0, 0, 0, 0) whenever transparent pixels exist. Returns sorted '<u4' palette and per-unique LUT."""
    np = _np()
    has_zero = bool(uniq_u32.size > 0 and uniq_u32[0] == 0)
    start = 1 if has_zero else 0
    budget = max_colors - start
    sub_u32 = uniq_u32[start:]
    sub_rgba = uniq_rgba[start:]
    sub_w = counts[start:].astype(np.int64)

    def make_box(idxs):
        c = sub_rgba[idxs]
        lo = c.min(axis=0)
        hi = c.max(axis=0)
        ranges = (hi - lo).astype(np.int64)
        spread = int(ranges.max())
        ch = int(ranges.argmax())
        total_w = int(sub_w[idxs].sum())
        return (spread, total_w, -int(idxs[0]), ch, idxs)

    boxes = [make_box(np.arange(sub_u32.size, dtype=np.int64))] if sub_u32.size else []
    while len(boxes) < budget:
        best_i = -1
        best_key = None
        for i, b in enumerate(boxes):
            if b[0] > 0 and b[4].size >= 2:
                key = (b[0], b[1], b[2])
                if best_key is None or key > best_key:
                    best_key = key
                    best_i = i
        if best_i < 0:
            break
        _, total_w, _, ch, idxs = boxes.pop(best_i)
        order = np.lexsort((sub_u32[idxs], sub_rgba[idxs, ch]))
        s_idx = idxs[order]
        cw = np.cumsum(sub_w[s_idx], dtype=np.int64)
        split = int(np.searchsorted(cw, (total_w + 1) // 2))
        split = max(1, min(int(s_idx.size) - 1, split))
        boxes.append(make_box(s_idx[:split]))
        boxes.append(make_box(s_idx[split:]))

    rep = []
    if has_zero:
        rep.append(np.array([0, 0, 0, 0], dtype=np.uint8))
    for _, total_w, _, _, idxs in boxes:
        w_col = sub_w[idxs][:, None]
        mean = ((sub_rgba[idxs].astype(np.int64) * w_col).sum(axis=0) + total_w // 2) // total_w
        mean = np.clip(mean, 0, 255).astype(np.uint8)
        if has_zero and mean[3] == 0:
            mean[3] = 1
        rep.append(mean)

    pal_rgba = np.ascontiguousarray(np.stack(rep, axis=0), dtype=np.uint8)
    pal_u32 = np.unique(pal_rgba.view('<u4')[..., 0])  # sorted ascending, deduplicated
    pal_rgba = pal_u32.view(np.uint8).reshape(-1, 4)

    lut = np.empty(uniq_u32.size, dtype=np.uint8)
    if has_zero:
        lut[0] = 0
        cand = pal_rgba[1:].astype(np.int64)
        base_idx = 1
    else:
        cand = pal_rgba.astype(np.int64)
        base_idx = 0
    chunk = 2048
    for off in range(start, uniq_u32.size, chunk):
        src = uniq_rgba[off:off + chunk].astype(np.int64)
        diff = src[:, None, :] - cand[None, :, :]
        dist = (diff * diff).sum(axis=2, dtype=np.int64)
        lut[off:off + chunk] = (dist.argmin(axis=1) + base_idx).astype(np.uint8)
    return pal_u32, lut


def encode_paletted(rgba, bits=8, quantize=False):
    """Encodes an (h, w, 4) uint8 RGBA array (rows bottom first) into GXM P4_ABGR (bits=4) or P8_ABGR (bits=8).
    Payload: [RGBA8 palette (64B for P4, 1024B for P8) | tightly packed row-major indices].
    For P4, low nibble (bits 3..0) = even x and high nibble (bits 7..4) = odd x; odd-width trailing high nibble is 0.
    Transparent pixels (alpha == 0) are normalized to (0, 0, 0, 0) and palette entries are sorted ascending by '<u4'
    for deterministic hashes. Raises SubstError if unique colors exceed 2**bits unless quantize=True."""
    np = _np()
    if bits not in (4, 8):
        raise SubstError(f'paletted bits must be 4 or 8, not {bits}')
    max_colors = 16 if bits == 4 else 256
    norm = _normalize_transparent(rgba)
    h, w = norm.shape[:2]
    if h == 0 or w == 0:
        raise SubstError(f'empty image {w}x{h}')
    packed = norm.view('<u4')[..., 0]
    uniq, inv, counts = np.unique(packed.ravel(), return_inverse=True, return_counts=True)
    if uniq.size <= max_colors:
        pal_u32 = uniq
        idx = inv.reshape(h, w).astype(np.uint8)
    elif quantize:
        uniq_rgba = uniq.view(np.uint8).reshape(-1, 4)
        pal_u32, lut = _quantize_palette_rgba(uniq, uniq_rgba, counts, max_colors)
        idx = lut[inv].reshape(h, w)
    else:
        raise SubstError(f'image has {uniq.size} unique colors, exceeding P{bits} limit of {max_colors}')

    palette = np.zeros(max_colors, dtype='<u4')
    palette[:pal_u32.size] = pal_u32
    pal_bytes = palette.tobytes()
    if bits == 8:
        return pal_bytes + np.ascontiguousarray(idx, dtype=np.uint8).tobytes()
    if w & 1:
        idx = np.pad(idx, ((0, 0), (0, 1)), mode='constant', constant_values=0)
    packed_nibbles = (idx[:, 0::2] & 0x0F) | ((idx[:, 1::2] & 0x0F) << 4)
    return pal_bytes + np.ascontiguousarray(packed_nibbles, dtype=np.uint8).tobytes()


def decode_paletted(data, w, h, fmt):
    """RGBA (h, w, 4) uint8 decoded from a P4_ABGR or P8_ABGR payload, for checks."""
    np = _np()
    if fmt not in PALETTED:
        raise SubstError(f'not a paletted format: {fmt}')
    if w <= 0 or h <= 0:
        raise SubstError(f'invalid dimensions {w}x{h}')
    need = level_bytes(fmt, w, h)
    if len(data) != need:
        raise SubstError(f'paletted payload is {len(data)} bytes, not {need}')
    if fmt == P8_ABGR:
        pal = np.frombuffer(data, dtype=np.uint8, count=1024).reshape(256, 4)
        idx = np.frombuffer(data, dtype=np.uint8, offset=1024).reshape(h, w)
        return np.ascontiguousarray(pal[idx])
    pal = np.frombuffer(data, dtype=np.uint8, count=64).reshape(16, 4)
    row_bytes = (w + 1) // 2
    raw = np.frombuffer(data, dtype=np.uint8, offset=64).reshape(h, row_bytes)
    idx = np.empty((h, row_bytes * 2), dtype=np.uint8)
    idx[:, 0::2] = raw & 0x0F
    idx[:, 1::2] = raw >> 4
    return np.ascontiguousarray(pal[idx[:, :w]])


def encode(rgba, fmt):
    """The stored bytes of one level: rgba (h, w, 4) uint8, rows bottom first."""
    np = _np()
    rgba = np.ascontiguousarray(rgba, dtype=np.uint8)
    h, w = rgba.shape[:2]
    if fmt in (DXT1, DXT1A, DXT5):
        import etcpak

        p = _pad4(rgba)
        ph, pw = p.shape[:2]
        if fmt == DXT5:
            return etcpak.compress_bc3(p.tobytes(), pw, ph)
        dxt1 = lambda a: etcpak.compress_bc1(np.ascontiguousarray(a).tobytes(), a.shape[1], a.shape[0])  # noqa: E731
        if fmt == DXT1:
            q = p.copy()
            q[..., 3] = 255
            return dxt1(q)
        return bc1a_encode(p, dxt1)
    if fmt == RGBA8:
        return rgba.tobytes()
    if fmt == RGBA4444:
        q = ((rgba.astype(np.uint16) * 15 + 127) // 255).astype(np.uint16)
        v = q[..., 0] | (q[..., 1] << 4) | (q[..., 2] << 8) | (q[..., 3] << 12)
        return v.astype('<u2').tobytes()
    if fmt == A8:
        return np.ascontiguousarray(rgba[..., 3]).tobytes()
    if fmt == R8:
        return np.ascontiguousarray(rgba[..., 0]).tobytes()
    if fmt == P4_ABGR:
        return encode_paletted(rgba, bits=4, quantize=False)
    if fmt == P8_ABGR:
        return encode_paletted(rgba, bits=8, quantize=False)
    raise SubstError(f'unknown stored format {fmt}')


def downsample(rgba, premultiply_alpha=True):
    """Half the size (at least 1) via a 2x2 box filter. When `premultiply_alpha=True` (default), filters on
    premultiplied alpha so see-through texels don't darken edges. Set `premultiply_alpha=False` for straight-alpha /
    independent-channel data (such as DXT5nm normal maps, where G=normal.y and A=normal.x) so RGB channels are averaged
    independently without being weighted or zeroed by alpha."""
    np = _np()
    h, w = rgba.shape[:2]
    nh, nw = max(1, h // 2), max(1, w // 2)
    a = rgba.astype(np.float32)
    if premultiply_alpha:
        a[..., :3] *= a[..., 3:4] / 255.0
        a = a[: nh * (h // nh), : nw * (w // nw)].reshape(nh, h // nh, nw, w // nw, 4).mean(axis=(1, 3))
        alpha = a[..., 3:4]
        rgb = np.where(alpha > 0, a[..., :3] * 255.0 / np.maximum(alpha, 1e-6), 0)
        return np.clip(np.concatenate([rgb, alpha], axis=2) + 0.5, 0, 255).astype(np.uint8)
    a = a[: nh * (h // nh), : nw * (w // nw)].reshape(nh, h // nh, nw, w // nw, 4).mean(axis=(1, 3))
    return np.clip(a + 0.5, 0, 255).astype(np.uint8)


def mip_chain(rgba, fmt, mips, premultiply_alpha=True):
    """The stored bytes of `mips` levels from rgba down. Pass `premultiply_alpha=False` for independent-channel
    textures such as DXT5nm normal maps."""
    out, level = [], rgba
    for m in range(mips):
        if m:
            level = downsample(level, premultiply_alpha=premultiply_alpha)
        out.append(encode(level, fmt))
    return b''.join(out)


# ---- the game's streamed data ----

STREAMING_CLASSES = ('Texture2D', 'AudioClip', 'VideoClip', 'Mesh', 'Texture2DArray', 'Texture3D', 'Cubemap', 'Font')
BUNDLE_SUFFIXES = ('.bundle', '.unity3d', '.ab')
_FORMAT_BY_NAME = {name.upper(): code for code, name in FORMAT_NAMES.items()}


def normalize_stream_path(path):
    """Normalizes a Unity stream path the same way runtime AssetDatabase::external_name() does:
    replaces backslashes with '/', maps Library/ and Resources/ prefixes to Resources/, and strips
    archive:/.../<base> bundle stream prefixes to the plain member basename <base>."""
    if not path:
        return path
    norm = str(path).replace('\\', '/')
    low = norm.lower()
    if low.startswith('library/'):
        return 'Resources/' + norm[8:]
    if low.startswith('resources/'):
        return 'Resources/' + norm[10:]
    if low.startswith('archive:/'):
        return norm.rsplit('/', 1)[-1]
    return norm


def _serialized_file_name(name):
    """Normalizes a UnityPy SerializedFile name to match Radical's AssetDatabase::file() / SerializedFile::name()."""
    if not name:
        return ''
    return normalize_stream_path(name).lstrip('/')


def serialized_files(data_dir):
    data_dir = Path(data_dir)
    skip = ('.resS', '.resource', '.dll', '.json', '.txt', '.config', '.info', '.bank', '.mp4', '.bytes')
    out = []
    for p in sorted(data_dir.iterdir()):
        if p.is_file() and not p.name.endswith(skip) and (p.name.startswith(('level', 'sharedassets', 'resources.assets'))
                                                          or p.name in ('globalgamemanagers', 'globalgamemanagers.assets')):
            out.append(p.name)
    return out


def _find_streaming_assets_dir(data_dir):
    data_dir = Path(data_dir)
    direct = data_dir / 'StreamingAssets'
    if direct.is_dir():
        return direct
    if not data_dir.is_dir():
        return None
    for child in sorted(data_dir.iterdir()):
        if child.is_dir() and child.name.lower() == 'streamingassets':
            return child
    return None


def _walk_bundles(root):
    out = []
    for dirpath, dirs, files in os.walk(root):
        dirs.sort(key=str.lower)
        for fname in sorted(files, key=str.lower):
            if fname.lower().endswith(BUNDLE_SUFFIXES):
                out.append(Path(dirpath) / fname)
    return out


def _bundle_label(data_dir, bundle_path):
    try:
        return Path(bundle_path).resolve().relative_to(Path(data_dir).resolve()).as_posix()
    except ValueError:
        return Path(bundle_path).as_posix()


def bundle_files(data_dir, bundles=None):
    """Deterministic sorted list of UnityFS bundle Paths to scan.
    When `bundles` is None, discovers `.bundle`/`.unity3d`/`.ab` files under `<data_dir>/StreamingAssets/`
    (plus `<data_dir>/data.unity3d` if present). When `bundles` is provided (a path/glob string, Path, or
    iterable of them), resolves each file, directory (walked recursively for BUNDLE_SUFFIXES), or glob
    relative to `data_dir` when not absolute."""
    data_dir = Path(data_dir)
    raw = []
    if bundles is None:
        sa = _find_streaming_assets_dir(data_dir)
        if sa is not None:
            raw.extend(_walk_bundles(sa))
        if data_dir.is_dir():
            for child in sorted(data_dir.iterdir()):
                if child.is_file() and child.name.lower() == 'data.unity3d':
                    raw.append(child)
                    break
    else:
        specs = [bundles] if isinstance(bundles, (str, os.PathLike)) else list(bundles)
        for spec in specs:
            s = os.fspath(spec)
            if glob.has_magic(s):
                matches = [Path(m) for m in glob.glob(s, recursive=True)] if Path(s).is_absolute() \
                    else list(data_dir.glob(s))
                for m in sorted(matches, key=lambda p: p.as_posix().lower()):
                    if m.is_dir():
                        raw.extend(_walk_bundles(m))
                    elif m.is_file():
                        raw.append(m)
            else:
                p = Path(s)
                if not p.is_absolute():
                    cand = data_dir / p
                    p = cand if cand.exists() else p
                if p.is_dir():
                    raw.extend(_walk_bundles(p))
                elif p.is_file():
                    raw.append(p)
                else:
                    raise SubstError(f'bundle path not found: {s}')
    seen = set()
    out = []
    for p in raw:
        key = os.path.normcase(str(p.resolve()))
        if key not in seen:
            seen.add(key)
            out.append(p)
    out.sort(key=lambda p: _bundle_label(data_dir, p).lower())
    return out


_STREAM_FIELD_NAMES = ('m_StreamData', 'm_Resource', 'm_ExternalResources')
_INT32_TYPES = ('unsigned int', 'UInt32', 'int', 'SInt32')
_INT64_TYPES = ('UInt64', 'unsigned int64', 'FileSize')


def _find_streams(x):
    if isinstance(x, dict):
        for k, v in x.items():
            if k in _STREAM_FIELD_NAMES and isinstance(v, dict):
                yield v
            else:
                yield from _find_streams(v)
    elif isinstance(x, list):
        for v in x:
            yield from _find_streams(v)


def _typetree_stream_plan(root):
    """Inspects a UnityPy TypeTree root node and returns `(has_stream_field, trailing_zero_bytes)`:
    - `has_stream_field`: False iff no descendant is named in `_STREAM_FIELD_NAMES` (e.g. `Font`, Unity 5 `Mesh`),
      so full deserialization can be skipped safely without walking embedded byte arrays.
    - `trailing_zero_bytes`: > 0 iff the only stream field is a trailing `StreamingInfo` (`offset`, `size`, `path`)
      at the end of `root`, giving the exact byte length of an empty (`offset=0, size=0, path=""`) tail so
      non-streamed objects (e.g. inline `Mesh`/`Texture2DArray`/`Texture3D`) can be skipped without deserializing
      their vertex/index/texel arrays. Any non-zero tail falls back to full `parse_as_dict()`."""
    found = []

    def walk(node):
        if node.m_Name in _STREAM_FIELD_NAMES:
            found.append(node)
            return
        for child in (node.m_Children or ()):
            walk(child)

    walk(root)
    if not found:
        return False, 0
    if len(found) != 1 or not root.m_Children or root.m_Children[-1] is not found[0]:
        return True, 0
    snode = found[0]
    if snode.m_Type != 'StreamingInfo':
        return True, 0
    children = snode.m_Children or ()
    if [c.m_Name for c in children] != ['offset', 'size', 'path']:
        return True, 0
    off_type, size_type, path_type = children[0].m_Type, children[1].m_Type, children[2].m_Type
    if off_type in _INT64_TYPES:
        off_size = 8
    elif off_type in _INT32_TYPES:
        off_size = 4
    else:
        return True, 0
    if size_type not in _INT32_TYPES or path_type != 'string':
        return True, 0
    # Empty StreamingInfo: offset (4 or 8 B) = 0, size (4 B) = 0, path length (4 B) = 0.
    return True, off_size + 8


def _can_skip_stream_parse(obj, plan_cache):
    """True only when `obj` is provably in-bounds and cannot hold any non-empty stream reference."""
    r = getattr(obj, 'reader', None)
    bstart = getattr(obj, 'byte_start', -1)
    bsize = getattr(obj, 'byte_size', -1)
    if r is None or bstart < 0 or bsize < 0 or bstart + bsize > r.Length:
        return False
    st = getattr(obj, 'serialized_type', None)
    key = (id(obj.assets_file), obj.type_id, getattr(st, 'script_id', None))
    plan = plan_cache.get(key)
    if plan is None:
        get_node = getattr(obj, '_get_typetree_node', None)
        if get_node is None:
            plan = (True, 0)
        else:
            try:
                node = get_node()
            except Exception:  # noqa: BLE001
                node = None
            plan = _typetree_stream_plan(node) if node is not None else (True, 0)
        plan_cache[key] = plan
    has_stream, zero_tail = plan
    if not has_stream:
        return True
    if zero_tail and bsize >= zero_tail:
        pos = r.Position
        try:
            r.Position = bstart + bsize - zero_tail
            tail = r.read_bytes(zero_tail)
        finally:
            r.Position = pos
        if tail == b'\x00' * zero_tail:
            return True
    return False


def asset_info(tex, sha=None):
    """AssetInfo of a UnityPy Texture2D (with archive:/... stream paths normalized to match the runtime)."""
    sd = tex.m_StreamData
    streamed = bool(sd and sd.size and sd.path)
    return AssetInfo(
        name=tex.m_Name, width=tex.m_Width, height=tex.m_Height, texture_format=int(tex.m_TextureFormat),
        mip_count=max(1, tex.m_MipCount), complete_image_size=tex.m_CompleteImageSize,
        data_kind=STREAM if streamed else INLINE,
        stream_path=normalize_stream_path(sd.path) if streamed else None,
        data_offset=sd.offset if streamed else 0,
        data_size=sd.size if streamed else len(tex.image_data or b''), source_sha256=sha or b'\0' * 32,
        readable=bool(tex.m_IsReadable))


def texture_source_bytes(tex, data_dir=None):
    """Returns a UnityPy Texture2D's raw serialized/streamed texel bytes (supporting both loose .resS files and
    paired CAB-*.resS streams inside an open UnityFS bundle) for computing source_sha256."""
    sd = getattr(tex, 'm_StreamData', None)
    streamed = bool(sd and getattr(sd, 'size', 0) and getattr(sd, 'path', None))
    need = int(sd.size) if streamed else 0
    tex_name = getattr(tex, 'm_Name', '<unnamed>')
    get_data = getattr(tex, 'get_image_data', None)
    fnf_err = None
    if callable(get_data):
        try:
            data = get_data()
            if streamed:
                if data is None or len(data) < need:
                    got = 0 if data is None else len(data)
                    raise SubstError(
                        f'{tex_name}: streamed data {sd.path!r} truncated ({got} < {need} bytes)'
                    )
                return bytes(data)
            if data:
                return bytes(data)
        except ValueError:
            if not streamed and not getattr(tex, 'image_data', None):
                return b''
            raise
        except FileNotFoundError as exc:
            if not streamed or data_dir is None:
                raise
            fnf_err = exc
    if streamed:
        rel = normalize_stream_path(sd.path)
        if data_dir is None:
            raise SubstError(f'{tex_name}: missing streamed data {rel!r}')
        p = Path(data_dir) / rel
        if not p.is_file():
            if fnf_err is not None:
                raise SubstError(f'{tex_name}: missing streamed data {rel!r} ({fnf_err})') from fnf_err
            raise SubstError(f'{tex_name}: missing streamed data {rel!r}')
        with open(p, 'rb') as f:
            f.seek(int(sd.offset))
            buf = f.read(need)
        if len(buf) < need:
            raise SubstError(
                f'{tex_name}: streamed data {rel!r} truncated ({len(buf)} < {need} bytes at offset {int(sd.offset)})'
            )
        return buf
    raw = getattr(tex, 'image_data', None)
    return bytes(raw) if raw else b''


def _close_unitypy_env(env):
    """Closes any underlying file readers held by a loaded UnityPy environment."""
    seen = set()
    stack = []
    for attr in ('files', 'cabs'):
        mapping = getattr(env, attr, None)
        if isinstance(mapping, dict):
            stack.extend(mapping.values())
    while stack:
        item = stack.pop()
        if item is None or id(item) in seen:
            continue
        seen.add(id(item))
        sub = getattr(item, 'files', None)
        if isinstance(sub, dict):
            stack.extend(sub.values())
        reader = getattr(item, 'reader', item)
        dispose = getattr(reader, 'dispose', None)
        if callable(dispose):
            try:
                dispose()
            except Exception:  # noqa: BLE001 - best-effort cleanup
                pass
        else:
            stream = getattr(reader, 'stream', None)
            close = getattr(stream, 'close', None)
            if callable(close):
                try:
                    close()
                except Exception:  # noqa: BLE001 - best-effort cleanup
                    pass
    for attr in ('files', 'cabs'):
        mapping = getattr(env, attr, None)
        if isinstance(mapping, dict):
            mapping.clear()


def _bundle_own_files(env, unitypy_mod=None):
    """Returns the set of id(SerializedFile) owned by BundleFile(s) in `env`, or None if `env` has no BundleFile."""
    files = getattr(env, 'files', None)
    if not isinstance(files, dict):
        return None
    bundle_cls = getattr(getattr(unitypy_mod, 'files', None), 'BundleFile', None) if unitypy_mod is not None else None
    own = set()
    saw_container = False
    for item in files.values():
        if isinstance(bundle_cls, type):
            if not isinstance(item, bundle_cls):
                continue
        elif not isinstance(getattr(item, 'files', None), dict) or hasattr(item, 'objects'):
            continue
        sub = getattr(item, 'files', None)
        if isinstance(sub, dict):
            saw_container = True
            for child in sub.values():
                if hasattr(child, 'objects'):
                    own.add(id(child))
    return own if saw_container else None


def _check_unityfs_size(bundle_path, label):
    """Rejects truncated uncompressed UnityFS bundles that UnityPy loads without raising."""
    p = Path(bundle_path)
    try:
        actual = p.stat().st_size
        with open(p, 'rb') as f:
            head = f.read(256)
    except OSError:
        return
    if not head.startswith(b'UnityFS\x00'):
        return
    pos = 8 + 4  # magic + format version
    for _ in range(2):  # version_player, version_engine C-strings
        nul = head.find(b'\x00', pos)
        if nul < 0:
            return
        pos = nul + 1
    if pos + 8 > len(head):
        return
    declared = struct.unpack('>Q', head[pos:pos + 8])[0]
    if declared > actual:
        raise SubstError(f'{label}: not a valid UnityFS bundle (truncated: {actual} < {declared} bytes)')


def _inventory_object(obj, name, textures, streams, plan_cache, bundle_label=None):
    if obj.type.name not in STREAMING_CLASSES:
        return
    extra = {'bundle': bundle_label} if bundle_label is not None else {}
    if obj.type.name == 'Texture2D':
        t = obj.read()
        info = asset_info(t)
        textures.append({'file': name, 'path_id': obj.path_id, **extra,
                         'info': info.__dict__ | {'source_sha256': None}})
        if info.data_kind == STREAM:
            streams.append({'file': name, 'path_id': obj.path_id, **extra, 'class': 'Texture2D',
                            'path': info.stream_path, 'offset': info.data_offset, 'size': info.data_size})
        return
    if _can_skip_stream_parse(obj, plan_cache):
        return
    try:
        d = obj.parse_as_dict()
    except Exception as e:  # noqa: BLE001
        raise SubstError(f'{name} {obj.path_id} ({obj.type.name}): unreadable ({e}); its streams are unknown')
    for sd in _find_streams(d):
        p = sd.get('path') or sd.get('m_Source')
        off = sd.get('offset', sd.get('m_Offset', 0))
        size = sd.get('size', sd.get('m_Size', 0))
        if p and size:
            streams.append({'file': name, 'path_id': obj.path_id, **extra, 'class': obj.type.name,
                            'path': normalize_stream_path(p), 'offset': int(off), 'size': int(size)})


def _inventory_file(data_dir, name, textures, streams):
    import UnityPy

    env = UnityPy.load(str(data_dir / name))
    plan_cache = {}
    try:
        for obj in env.objects:
            if obj.assets_file.name != name:
                continue
            _inventory_object(obj, name, textures, streams, plan_cache)
    finally:
        plan_cache.clear()
        _close_unitypy_env(env)


def _inventory_bundle(data_dir, bundle_path, textures, streams):
    import UnityPy

    label = _bundle_label(data_dir, bundle_path)
    try:
        env = UnityPy.load(str(bundle_path))
    except Exception as e:  # noqa: BLE001
        raise SubstError(f'{label}: not a valid UnityFS bundle ({e})') from e
    plan_cache = {}
    try:
        own_files = _bundle_own_files(env, unitypy_mod=UnityPy)
        if own_files is None:
            raise SubstError(f'{label}: not a valid UnityFS bundle')
        _check_unityfs_size(bundle_path, label)
        for obj in env.objects:
            af = getattr(obj, 'assets_file', None)
            if af is None or id(af) not in own_files:
                continue
            fname = _serialized_file_name(getattr(af, 'name', ''))
            if not fname:
                continue
            _inventory_object(obj, fname, textures, streams, plan_cache, bundle_label=label)
    finally:
        plan_cache.clear()
        _close_unitypy_env(env)


def inventory(data_dir, files=None, include_bundles=False, bundles=None):
    """{'textures': [{file, path_id, [bundle,] info: AssetInfo fields}],
        'streams': [{file, path_id, [bundle,] class, path, offset, size}]}:
    every Texture2D and every streamed range of the classes that stream (UnityPy). When `files` is provided, only
    those loose serialized filenames under `data_dir` are scanned. Pass `include_bundles=True` or `bundles=[...]`
    to also stream UnityFS bundle files (e.g. under `StreamingAssets/` or explicit paths/dirs/globs)."""
    data_dir = Path(data_dir)
    textures, streams = [], []
    names = serialized_files(data_dir) if files is None else list(files)
    for i, name in enumerate(names):
        _inventory_file(data_dir, name, textures, streams)
        if (i + 1) % 8 == 0:
            gc.collect()
    if include_bundles or bundles is not None:
        bpaths = bundle_files(data_dir, bundles=bundles)
        for i, bpath in enumerate(bpaths):
            _inventory_bundle(data_dir, bpath, textures, streams)
            if (i + 1) % 8 == 0:
                gc.collect()
    gc.collect()
    return {'textures': textures, 'streams': streams}


@dataclass
class LoadedTexture:
    """One Texture2D yielded by iter_textures() while its UnityPy environment is open."""
    file: str
    path_id: int
    asset: AssetInfo
    texture: object
    bundle: str | None = None

    def rgba(self, width=None, height=None):
        """Decoded RGBA8 (h, w, 4) uint8 numpy array, rows bottom-first (Unity's order, as encode() expects)."""
        np = _np()
        img = self.texture.image
        if img.mode != 'RGBA':
            img = img.convert('RGBA')
        if width is not None and height is not None and img.size != (width, height):
            from PIL import Image

            resample = getattr(getattr(Image, 'Resampling', Image), 'LANCZOS')
            img = img.resize((width, height), resample)
        return np.ascontiguousarray(np.asarray(img, dtype=np.uint8)[::-1])


def iter_textures(data_dir, files=None, include_bundles=False, bundles=None):
    """Streams Texture2D assets across loose serialized files and/or UnityFS bundles one file/bundle at a time so
    memory stays bounded. Each yielded LoadedTexture has a normalized AssetInfo (including source_sha256 hashed
    from inline image_data, loose .resS, or paired bundle CAB-*.resS) and a live `texture` / `rgba()` helper."""
    import UnityPy

    data_dir = Path(data_dir)
    names = serialized_files(data_dir) if files is None else list(files)
    try:
        for i, name in enumerate(names):
            env = UnityPy.load(str(data_dir / name))
            try:
                for obj in env.objects:
                    if obj.assets_file.name != name or obj.type.name != 'Texture2D':
                        continue
                    tex = obj.read()
                    raw = texture_source_bytes(tex, data_dir=data_dir)
                    sha = hashlib.sha256(raw).digest() if raw else b'\0' * 32
                    yield LoadedTexture(file=name, path_id=obj.path_id, asset=asset_info(tex, sha=sha),
                                        texture=tex, bundle=None)
            finally:
                _close_unitypy_env(env)
            if (i + 1) % 8 == 0:
                gc.collect()
        if include_bundles or bundles is not None:
            bpaths = bundle_files(data_dir, bundles=bundles)
            for i, bpath in enumerate(bpaths):
                label = _bundle_label(data_dir, bpath)
                try:
                    env = UnityPy.load(str(bpath))
                except Exception as e:  # noqa: BLE001
                    raise SubstError(f'{label}: not a valid UnityFS bundle ({e})') from e
                try:
                    own_files = _bundle_own_files(env, unitypy_mod=UnityPy)
                    if own_files is None:
                        raise SubstError(f'{label}: not a valid UnityFS bundle')
                    _check_unityfs_size(bpath, label)
                    for obj in env.objects:
                        af = getattr(obj, 'assets_file', None)
                        if af is None or id(af) not in own_files:
                            continue
                        if obj.type.name != 'Texture2D':
                            continue
                        fname = _serialized_file_name(getattr(af, 'name', ''))
                        if not fname:
                            continue
                        tex = obj.read()
                        raw = texture_source_bytes(tex, data_dir=data_dir)
                        sha = hashlib.sha256(raw).digest() if raw else b'\0' * 32
                        yield LoadedTexture(file=fname, path_id=obj.path_id, asset=asset_info(tex, sha=sha),
                                            texture=tex, bundle=label)
                finally:
                    _close_unitypy_env(env)
                if (i + 1) % 8 == 0:
                    gc.collect()
    finally:
        gc.collect()


def _round_pow2_down(v, lo, hi):
    v = max(lo, min(hi, int(v)))
    return 1 << (v.bit_length() - 1)


def _default_pack_rule(item: LoadedTexture, fmt=None, max_side=MAX_SIDE, mips=True):
    if item.asset.readable:
        return None
    if item.asset.source_sha256 == bytes(32) or item.asset.width <= 0 or item.asset.height <= 0:
        return None
    if fmt is None:
        if item.asset.texture_format == TF_ALPHA8:
            target_fmt = A8
        elif item.asset.texture_format == TF_R8:
            target_fmt = R8
        else:
            target_fmt = DXT5
    else:
        target_fmt = fmt
        if (target_fmt == A8 and item.asset.texture_format != TF_ALPHA8) or \
                (target_fmt == R8 and item.asset.texture_format != TF_R8):
            return None
    if target_fmt in BLOCK:
        if max_side < 4:
            raise SubstError(f'max_side {max_side} is too small for block format {FORMAT_NAMES[target_fmt]} (minimum 4)')
        sw = _round_pow2_down(item.asset.width, 4, max_side)
        sh = _round_pow2_down(item.asset.height, 4, max_side)
    else:
        sw = max(1, min(max_side, int(item.asset.width)))
        sh = max(1, min(max_side, int(item.asset.height)))
    use_mips = bool(mips and item.asset.mip_count > 1 and target_fmt not in PALETTED and is_pow2(sw) and is_pow2(sh))
    n_mips = min(item.asset.mip_count, max_mips(sw, sh)) if use_mips else 1
    return target_fmt, sw, sh, n_mips, False


def pack_textures(data_dir, dst_folder, build='pack', *, files=None, include_bundles=False, bundles=None,
                  fmt=None, max_side=MAX_SIDE, mips=True, lz4=True, preswizzle_dxt=False,
                  required_dir=None, rule=None):
    """Builds and verifies a texture substitution pack from Texture2D assets in `data_dir` (loose files and/or
    UnityFS bundles). Streams one serialized file or bundle at a time so memory stays bounded.
    Optional `rule(item: LoadedTexture)` returns `(fmt, width, height, mips, approved_readable)` or `None` to skip."""
    if not 1 <= max_side <= MAX_SIDE:
        raise SubstError(f'max_side must be 1 to {MAX_SIDE}, not {max_side}')
    w = Writer(build, lz4=lz4, preswizzle_dxt=preswizzle_dxt)
    seen_names = {}  # lower -> (exact_name, source_label)
    seen_keys = {}   # (file.lower(), path_id) -> (exact_file, source_label)
    for item in iter_textures(data_dir, files=files, include_bundles=include_bundles, bundles=bundles):
        decision = rule(item) if rule is not None else _default_pack_rule(item, fmt=fmt, max_side=max_side, mips=mips)
        if decision is None:
            continue
        source = item.bundle if item.bundle is not None else item.file
        names_to_check = [item.file]
        if item.asset.data_kind == STREAM and item.asset.stream_path:
            names_to_check.append(item.asset.stream_path)
        for n in names_to_check:
            low = n.lower()
            prev = seen_names.get(low)
            if prev is not None and prev[0] != n:
                raise SubstError(
                    f'name {n!r} from {source} collides case-insensitively with {prev[0]!r} from {prev[1]}'
                )
        if len(names_to_check) == 2 and names_to_check[0].lower() == names_to_check[1].lower() \
                and names_to_check[0] != names_to_check[1]:
            raise SubstError(
                f'name {names_to_check[1]!r} from {source} collides case-insensitively with '
                f'{names_to_check[0]!r} from {source}'
            )
        key = (item.file.lower(), item.path_id)
        prev_key = seen_keys.get(key)
        if prev_key is not None:
            raise SubstError(
                f'duplicate texture ({item.file!r}, {item.path_id}) from {source} '
                f'(already seen as {prev_key[0]!r} from {prev_key[1]})'
            )
        for n in names_to_check:
            seen_names.setdefault(n.lower(), (n, source))
        seen_keys[key] = (item.file, source)
        target_fmt, sw, sh, n_mips, approved_readable = decision
        rgba = item.rgba(sw, sh)
        texels = mip_chain(rgba, target_fmt, n_mips) if n_mips > 1 else encode(rgba, target_fmt)
        w.add(item.file, item.path_id, item.asset, target_fmt, sw, sh, n_mips, texels,
              approved_readable=approved_readable)
    out = w.write(dst_folder)
    verify_pack(out)
    if required_dir is not None:
        write_required(required_dir, out)
    return out


def skippable_streams(m: Manifest, inv):
    """Stream files (their names in the data folder, lower case) whose every reference is a Texture2D the pack lists
    with that very stream path and range: the engine never opens them, so a stager may leave them out. References are
    grouped by file name without case, as the engine opens them: an AudioClip naming a file in other letter case still
    keeps it. Handles both loose stream paths and normalized/raw archive:/ bundle CAB-*.resS stream paths."""
    listed = {(r.file.lower(), r.path_id): r for r in m.textures}
    refs = {}
    for s in inv['streams']:
        refs.setdefault(stream_key(s['path']), []).append(s)
    out = []
    for key, lst in sorted(refs.items()):
        ok = True
        for s in lst:
            r = listed.get((s['file'].lower(), s['path_id']))
            if s['class'] != 'Texture2D' or r is None or r.asset.data_kind != STREAM \
                    or r.asset.stream_path != normalize_stream_path(s['path']) \
                    or r.asset.data_offset != s['offset'] or r.asset.data_size != s['size']:
                ok = False
                break
        if ok:
            out.append(key)
    return out


def stream_key(path):
    """A stream path as the engine finds its file: the file name, letter case ignored."""
    return path.replace('\\', '/').rsplit('/', 1)[-1].lower()


# ---- command line ----

def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    if args and args[0] == 'inventory':
        ap = argparse.ArgumentParser(prog='subst.py inventory',
                                     description='Inventory Texture2D assets and streamed data ranges.')
        ap.add_argument('data_dir')
        ap.add_argument('--json', help='Write inventory JSON to this path')
        ap.add_argument('--include-bundles', action='store_true', default=False,
                        help='Also scan UnityFS bundles (StreamingAssets/*.bundle/.unity3d/.ab, data.unity3d)')
        ap.add_argument('--bundles', action='append', default=None, metavar='PATH_OR_GLOB',
                        help='Scan specific UnityFS bundle file, directory, or glob (repeatable; implies bundle scanning)')
        ap.add_argument('--bundles-only', action='store_true', default=False,
                        help='Skip loose top-level serialized files and scan only UnityFS bundles')
        a = ap.parse_args(args[1:])
        try:
            inv = inventory(
                a.data_dir,
                files=[] if a.bundles_only else None,
                include_bundles=a.include_bundles or (a.bundles_only and a.bundles is None),
                bundles=a.bundles,
            )
            if a.json:
                Path(a.json).write_text(json.dumps(inv))
            print(f"{len(inv['textures'])} textures, {len(inv['streams'])} streamed ranges")
        except (SubstError, OSError) as e:
            print(f'inventory: {e}', file=sys.stderr)
            return 1
        return 0
    if args and args[0] == 'pack':
        ap = argparse.ArgumentParser(prog='subst.py pack',
                                     description='Build a texture substitution pack from loose files and/or UnityFS bundles.')
        ap.add_argument('data_dir')
        ap.add_argument('dst_dir')
        ap.add_argument('--build', default='pack', help='Build name recorded in the manifest')
        ap.add_argument('--format', default=None, type=str.upper, choices=sorted(_FORMAT_BY_NAME),
                        help='Override stored format for all packed textures (default: A8/R8 preserved, else DXT5)')
        ap.add_argument('--max-side', type=int, default=MAX_SIDE, help='Maximum stored width/height (default: 4096)')
        ap.add_argument('--preswizzle-dxt', action='store_true', default=False,
                        help='Pre-swizzle DXT1/DXT1A/DXT5 records into GXM Morton layout before LZ4 (opt-in)')
        ap.add_argument('--no-lz4', action='store_true', default=False, help='Store uncompressed texel bytes')
        ap.add_argument('--no-mips', action='store_true', default=False, help='Store only mip 0')
        ap.add_argument('--include-bundles', action='store_true', default=False,
                        help='Also scan UnityFS bundles (StreamingAssets/*.bundle/.unity3d/.ab, data.unity3d)')
        ap.add_argument('--bundles', action='append', default=None, metavar='PATH_OR_GLOB',
                        help='Scan specific UnityFS bundle file, directory, or glob (repeatable; implies bundle scanning)')
        ap.add_argument('--bundles-only', action='store_true', default=False,
                        help='Skip loose top-level serialized files and scan only UnityFS bundles')
        ap.add_argument('--write-required', metavar='DATA_DIR',
                        help='Write <DATA_DIR>/radical-textures.required with the new manifest SHA-256')
        a = ap.parse_args(args[1:])
        try:
            out = pack_textures(
                a.data_dir,
                a.dst_dir,
                build=a.build,
                files=[] if a.bundles_only else None,
                include_bundles=a.include_bundles or (a.bundles_only and a.bundles is None),
                bundles=a.bundles,
                fmt=_FORMAT_BY_NAME[a.format] if a.format else None,
                max_side=a.max_side,
                mips=not a.no_mips,
                lz4=not a.no_lz4,
                preswizzle_dxt=a.preswizzle_dxt,
                required_dir=a.write_required,
            )
            m = read_manifest(out.read_bytes())
            swiz = sum(1 for r in m.textures if r.layout == LAYOUT_GXM_SWIZZLED)
            print(f'{out} ({manifest_sha256(out)}): {len(m.textures)} textures ({swiz} GXM-swizzled)')
        except (SubstError, OSError) as e:
            print(f'pack: {e}', file=sys.stderr)
            return 1
        return 0
    if args and args[0] == 'repack':
        ap = argparse.ArgumentParser(prog='subst.py repack', description='Repack a texture substitution pack.')
        ap.add_argument('src_manifest')
        ap.add_argument('dst_dir')
        ap.add_argument('--preswizzle-dxt', action='store_true', default=False,
                        help='Pre-swizzle DXT1/DXT1A/DXT5 records into GXM Morton layout before LZ4 (opt-in)')
        ap.add_argument('--no-lz4', action='store_true', default=False, help='Store uncompressed texel bytes')
        ap.add_argument('--write-required', metavar='DATA_DIR',
                        help='Write <DATA_DIR>/radical-textures.required with the new manifest SHA-256')
        a = ap.parse_args(args[1:])
        try:
            out = repack(a.src_manifest, a.dst_dir, preswizzle_dxt=a.preswizzle_dxt, lz4=not a.no_lz4,
                         required_dir=a.write_required)
            m = read_manifest(out.read_bytes())
            swiz = sum(1 for r in m.textures if r.layout == LAYOUT_GXM_SWIZZLED)
            print(f'{out} ({manifest_sha256(out)}): {len(m.textures)} textures ({swiz} GXM-swizzled)')
        except (SubstError, OSError) as e:
            print(f'{a.src_manifest}: {e}', file=sys.stderr)
            return 1
        return 0
    if args and args[0] == 'merge':
        ap = argparse.ArgumentParser(prog='subst.py merge', description='Merge partial texture substitution packs.')
        ap.add_argument('dst_dir')
        ap.add_argument('manifests', nargs='+')
        ap.add_argument('--build', default=None, help='Override build name in the merged manifest')
        ap.add_argument('--file-order', action='append', default=None, metavar='NAME',
                        help='Optional serialized filename order (repeatable) for deterministic file-table indices')
        ap.add_argument('--write-required', metavar='DATA_DIR',
                        help='Write <DATA_DIR>/radical-textures.required with the merged manifest SHA-256')
        a = ap.parse_args(args[1:])
        try:
            out = merge_packs(a.manifests, a.dst_dir, build=a.build, required_dir=a.write_required,
                              file_order=a.file_order)
            m = read_manifest(out.read_bytes())
            swiz = sum(1 for r in m.textures if r.layout == LAYOUT_GXM_SWIZZLED)
            print(f'{out} ({manifest_sha256(out)}): {len(m.textures)} textures ({swiz} GXM-swizzled)')
        except (SubstError, OSError) as e:
            print(f'merge: {e}', file=sys.stderr)
            return 1
        return 0
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('target')
    ap.add_argument('command', nargs='?', default='summary')
    a = ap.parse_args(args)
    path = Path(a.target)
    try:
        if a.command == 'sha256':
            print(hashlib.sha256(path.read_bytes()).hexdigest())
        elif a.command == 'verify':
            m, digests = verify_pack(path)
            print(f'{len(m.textures)} textures verified')
            for n, d in sorted(digests.items()):
                print(f'{d}  {n}')
        else:
            m = read_manifest(path.read_bytes())
            stored = sum(s for _, s in m.containers)
            texels = sum(r.texel_bytes for r in m.textures)
            by = {}
            for r in m.textures:
                by[FORMAT_NAMES[r.fmt]] = by.get(FORMAT_NAMES[r.fmt], 0) + r.texel_bytes
            approved = sum(1 for r in m.textures if r.asset.readable)
            swiz = sum(1 for r in m.textures if r.layout == LAYOUT_GXM_SWIZZLED)
            swiz_str = f', {swiz} GXM-swizzled' if swiz else ''
            print(f"build {m.build!r}: {len(m.textures)} textures ({approved} approved readable{swiz_str}), "
                  f"{stored / 2**20:.1f} MiB stored, "
                  f"{texels / 2**20:.1f} MiB of texels ({', '.join(f'{k} {v / 2**20:.1f}' for k, v in sorted(by.items()))})")
    except (SubstError, OSError) as e:
        print(f'{path}: {e}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
