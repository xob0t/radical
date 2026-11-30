"""Reads a texture pack's manifest (runtime/render/texture_pack_manifest.h, formats 3 to 5) and answers questions
the tools ask of it.

    python -I -B tools/texture-pack/manifest.py <manifest> summary
    python -I -B tools/texture-pack/manifest.py <manifest> probe-pages [--source N]
    python -I -B tools/texture-pack/manifest.py <manifest> all-files
    python -I -B tools/texture-pack/manifest.py <manifest> sha256
    python -I -B tools/texture-pack/manifest.py <manifest> verify

probe-pages prints the manifest's own file name and the page files the draw check needs for source N (the Vita
probe's check, hosts/vita/main.cpp, which draws every frame of source 0, in tiles when it is bigger than the target),
one per line; all-files the manifest's name and every page's; sha256 the manifest's SHA-256. verify checks every page
file as the engine does before it uploads one: its size is the stored size, its SHA-256 the manifest's, and an LZ4
page decodes to exactly its texels' size (that needs the lz4 package; without it, LZ4 pages are checked up to the
decode and said so). Exit 1 if any page fails.

Format 5 gives each page a codec (0: the texels as they are; 1: one LZ4 block) and the file's stored size; the
SHA-256 covers the stored bytes. Formats 3 and 4 are read as every page uncompressed.
"""

import argparse
import collections
import hashlib
import re
import struct
import sys
from pathlib import Path

sys.dont_write_bytecode = True

MAGIC = b'RDTXPACK'
VERSIONS = (3, 4, 5)  # 3: no page groups; 4: no codecs
FORMATS = {1: 'RGBA 4444', 2: 'RGBA8'}
TEXEL_BYTES = {1: 2, 2: 4}
CODEC_NONE, CODEC_LZ4 = 0, 1
CODECS = {CODEC_NONE: 'uncompressed', CODEC_LZ4: 'LZ4'}


def lz4_bound(n):
    """The most bytes an LZ4 block of n input bytes takes (LZ4_COMPRESSBOUND; the engine's lz4_bound)."""
    return n + n // 255 + 16
KINDS = {1: 'samples uv0', 2: 'independent at 0', 3: 'samples uv0, independent at 0'}
# The engine's checks of a group (texture_pack_manifest.{h,cpp}): its name, 1 to 64 of these characters; 1 to the
# pack's pages, strictly increasing; at most MAX_GROUPS groups and MAX_GROUP_ENTRIES page indices in all.
GROUP_NAME = re.compile(rb'[A-Za-z0-9_.:,+-]{1,64}')
MAX_GROUPS = 65535
MAX_GROUP_ENTRIES = 1 << 20


def read(data):
    """(pages, passes, sources); read_groups gives the groups too. pages: dicts with file, width, height, format, codec,
    bytes (the texels), stored (the file's size), sha256 (of the file); passes: dicts with vs,
    ps, cg_vs, cg_ps (the Cg digests GXM's programs must have; all zero: none), kind, mask, property; sources: dicts with size, sha256, width, height, edge, frames [(x, y, w, h, page,
    border)]. Raises ValueError on a damaged manifest (the engine's parser checks much more)."""
    pages, passes, sources, _groups = read_groups(data)
    return pages, passes, sources


def read_groups(data):
    """(pages, passes, sources, groups), groups as dicts with name and pages (indices); none in format 3."""
    if data[:8] != MAGIC:
        raise ValueError('not a texture pack manifest')
    version, nsources, npages, npasses, flags = struct.unpack_from('<IIIII', data, 8)
    if version not in VERSIONS or flags:
        raise ValueError(f'version {version}, flags {flags}')
    pos, pages, passes, sources, groups = 28, [], [], [], []
    ngroups = 0
    if version >= 4:
        (ngroups,) = struct.unpack_from('<I', data, pos)
        pos += 4
        if ngroups > MAX_GROUPS:
            raise ValueError(f'{ngroups} groups: more than {MAX_GROUPS}')
    for i in range(npages):
        (n,) = struct.unpack_from('<H', data, pos)
        name = data[pos + 2 : pos + 2 + n].decode('ascii')
        pos += 2 + n
        if version >= 5:
            w, h, fmt, codec, zero, size, stored = struct.unpack_from('<HHBBHII', data, pos)
            pos += 16
        else:
            w, h, fmt, size = struct.unpack_from('<HHB3xI', data, pos)
            codec, zero, stored = CODEC_NONE, 0, size
            pos += 12
        if zero:
            raise ValueError(f'page {i}: reserved bytes not 0')
        if fmt in TEXEL_BYTES and w * h * TEXEL_BYTES[fmt] != size:
            raise ValueError(f"page {i}: byte count isn't width x height x texel size")
        if codec not in CODECS:
            raise ValueError(f'page {i}: unknown codec {codec}')
        if codec == CODEC_NONE and stored != size:
            raise ValueError(f'page {i}: stored {stored} bytes uncompressed, not its {size}')
        if codec == CODEC_LZ4 and not 0 < stored <= lz4_bound(size):
            raise ValueError(f'page {i}: {stored} LZ4 bytes, not 1 to {lz4_bound(size)} for {size}')
        digest = data[pos : pos + 32]
        if len(digest) != 32:
            raise ValueError('truncated page records')
        pages.append({'file': name, 'width': w, 'height': h, 'format': fmt, 'codec': codec, 'bytes': size, 'stored': stored,
                      'sha256': digest.hex()})
        pos += 32
    for _ in range(npasses):
        vs, ps, cg_vs, cg_ps = (data[pos + 32 * i : pos + 32 * (i + 1)].hex() for i in range(4))
        kind, mask, n = struct.unpack_from('<BBH', data, pos + 128)
        prop = data[pos + 132 : pos + 132 + n].decode('ascii')
        pos += 132 + n
        passes.append({'vs': vs, 'ps': ps, 'cg_vs': cg_vs, 'cg_ps': cg_ps, 'kind': kind, 'mask': mask, 'property': prop})
    for _ in range(nsources):
        (size,) = struct.unpack_from('<Q', data, pos)
        digest = data[pos + 8 : pos + 40].hex()
        w, h, edge, n = struct.unpack_from('<HHB3xI', data, pos + 40)
        pos += 52
        frames = [struct.unpack_from('<HHHHHBx', data, pos + 12 * i) for i in range(n)]
        pos += 12 * n
        sources.append({'size': size, 'sha256': digest, 'width': w, 'height': h, 'edge': edge, 'frames': frames})
    entries = 0
    for k in range(ngroups):
        (n,) = struct.unpack_from('<H', data, pos)
        raw = data[pos + 2 : pos + 2 + n]
        if len(raw) != n or not GROUP_NAME.fullmatch(raw):
            raise ValueError(f'group {k}: bad name')
        name = raw.decode('ascii')
        (count,) = struct.unpack_from('<I', data, pos + 2 + n)
        pos += 6 + n
        if count == 0:
            raise ValueError(f'group {name}: no pages')
        if count > npages:
            raise ValueError(f'group {name}: {count} pages, more than the pack\'s')
        entries += count
        if entries > MAX_GROUP_ENTRIES:
            raise ValueError(f'group {name}: more than {MAX_GROUP_ENTRIES} group entries in all')
        if 2 * count > len(data) - pos:
            raise ValueError(f'group {name}: {count} pages don\'t fit the file')
        members = list(struct.unpack_from(f'<{count}H', data, pos))
        if any(p >= npages for p in members):
            raise ValueError(f'group {name}: a page that isn\'t there')
        if any(b <= a for a, b in zip(members, members[1:])):
            raise ValueError(f'group {name}: pages not strictly increasing')
        pos += 2 * count
        groups.append({'name': name, 'pages': members})
    if pos != len(data):
        raise ValueError(f'{len(data) - pos} bytes after the last record')
    return pages, passes, sources, groups


def lz4_decoder():
    """lz4.block.decompress, or None without the lz4 package."""
    try:
        import lz4.block
    except ImportError:
        return None
    return lz4.block.decompress


def verify_page(folder, page, decompress):
    """None if the page's file is what the manifest says (as the engine checks it before upload), else why not.
    decompress: lz4.block.decompress, or None to stop an LZ4 page's check before its decode."""
    path = Path(folder) / page['file']
    if not path.is_file() or path.is_symlink():
        return 'not a regular file'
    data = path.read_bytes()
    if len(data) != page['stored']:
        return f'{len(data)} bytes, not {page["stored"]}'
    if hashlib.sha256(data).hexdigest() != page['sha256']:
        return 'not the page the manifest describes (SHA-256)'
    if page['codec'] == CODEC_LZ4 and decompress:
        try:
            texels = decompress(data, uncompressed_size=page['bytes'])
        except Exception as e:  # the package raises LZ4BlockError (a subclass of Exception) on a malformed block
            return f'its LZ4 block does not decode to {page["bytes"]} bytes ({e})'
        if len(texels) != page['bytes']:
            return f'its LZ4 block decodes to {len(texels)} bytes, not {page["bytes"]}'
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('manifest')
    ap.add_argument('what', choices=['summary', 'probe-pages', 'all-files', 'sha256', 'verify'])
    ap.add_argument('--source', type=int, default=0)
    a = ap.parse_args()
    path = Path(a.manifest)
    data = path.read_bytes()
    if a.what == 'sha256':
        print(hashlib.sha256(data).hexdigest())
        return
    pages, passes, sources, groups = read_groups(data)
    if a.what == 'verify':
        decompress = lz4_decoder()
        lz4_pages = sum(1 for p in pages if p['codec'] == CODEC_LZ4)
        bad = 0
        for i, p in enumerate(pages):
            why = verify_page(path.parent, p, decompress)
            if why:
                bad += 1
                print(f'page {i} ({p["file"]}): {why}')
        note = ''
        if lz4_pages and not decompress:
            note = f'; {lz4_pages} LZ4 pages checked by size and SHA-256 only (no lz4 package to decode them)'
        print(f'{len(pages) - bad} of {len(pages)} pages verified{note}')
        sys.exit(1 if bad else 0)
    if a.what == 'summary':
        total = sum(p['bytes'] for p in pages)
        stored = sum(p['stored'] for p in pages)
        fmts = sorted({FORMATS.get(p['format'], '?') for p in pages})
        codecs = collections.Counter(CODECS[p['codec']] for p in pages)
        grouped = len({i for g in groups for i in g['pages']})
        print(f'{len(sources)} sources, {sum(len(s["frames"]) for s in sources)} frames, {len(pages)} pages, '
              f'{total / 2**20:.1f} MiB as {", ".join(fmts)}, {stored / 2**20:.1f} MiB of files '
              f'({", ".join(f"{n} {c}" for c, n in sorted(codecs.items()))}); {len(passes)} declared passes; '
              f'{len(groups)} page groups ({grouped} pages in at least one)')
        for p in passes:
            extra = f' when {p["property"]} is 0 (mask {p["mask"]:x})' if p['kind'] & 2 else ''
            cg = f'Cg {p["cg_vs"][:12]}.../{p["cg_ps"][:12]}...' if (p['cg_vs'] + p['cg_ps']).strip('0') else 'no Cg programs'
            print(f'  pass {p["vs"][:12]}.../{p["ps"][:12]}... ({cg}): {KINDS.get(p["kind"], "?")}{extra}')
        return
    if a.what == 'all-files':
        print(path.name)
        for p in pages:
            print(p['file'])
        return
    need = sorted({f[4] for f in sources[a.source]['frames']})
    print(path.name)
    for p in need:
        print(pages[p]['file'])


if __name__ == '__main__':
    main()
