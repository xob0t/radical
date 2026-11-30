"""Reads a texture pack's manifest (runtime/render/texture_pack_manifest.h, formats 3 and 4) and answers questions
the tools ask of it.

    python -I -B tools/texture-pack/manifest.py <manifest> summary
    python -I -B tools/texture-pack/manifest.py <manifest> probe-pages [--source N]
    python -I -B tools/texture-pack/manifest.py <manifest> all-files
    python -I -B tools/texture-pack/manifest.py <manifest> sha256

probe-pages prints the manifest's own file name and the page files the draw check needs for source N (the Vita
probe's check, hosts/vita/main.cpp, which draws every frame of source 0, in tiles when it is bigger than the target),
one per line; all-files the manifest's name and every page's; sha256 the manifest's SHA-256.
"""

import argparse
import hashlib
import re
import struct
import sys
from pathlib import Path

sys.dont_write_bytecode = True

MAGIC = b'RDTXPACK'
VERSIONS = (3, 4)  # 3: no page groups
FORMATS = {1: 'RGBA 4444', 2: 'RGBA8'}
KINDS = {1: 'samples uv0', 2: 'independent at 0', 3: 'samples uv0, independent at 0'}
# The engine's checks of a group (texture_pack_manifest.{h,cpp}): its name, 1 to 64 of these characters; 1 to the
# pack's pages, strictly increasing; at most MAX_GROUPS groups and MAX_GROUP_ENTRIES page indices in all.
GROUP_NAME = re.compile(rb'[A-Za-z0-9_.:,+-]{1,64}')
MAX_GROUPS = 65535
MAX_GROUP_ENTRIES = 1 << 20


def read(data):
    """(pages, passes, sources); read_groups gives the groups too. pages: dicts with file, width, height, format, bytes, sha256; passes: dicts with vs,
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
    for _ in range(npages):
        (n,) = struct.unpack_from('<H', data, pos)
        name = data[pos + 2 : pos + 2 + n].decode('ascii')
        pos += 2 + n
        w, h, fmt, size = struct.unpack_from('<HHB3xI', data, pos)
        pages.append({'file': name, 'width': w, 'height': h, 'format': fmt, 'bytes': size, 'sha256': data[pos + 12 : pos + 44].hex()})
        pos += 44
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


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('manifest')
    ap.add_argument('what', choices=['summary', 'probe-pages', 'all-files', 'sha256'])
    ap.add_argument('--source', type=int, default=0)
    a = ap.parse_args()
    path = Path(a.manifest)
    data = path.read_bytes()
    if a.what == 'sha256':
        print(hashlib.sha256(data).hexdigest())
        return
    pages, passes, sources, groups = read_groups(data)
    if a.what == 'summary':
        total = sum(p['bytes'] for p in pages)
        fmts = sorted({FORMATS.get(p['format'], '?') for p in pages})
        grouped = len({i for g in groups for i in g['pages']})
        print(f'{len(sources)} sources, {sum(len(s["frames"]) for s in sources)} frames, {len(pages)} pages, '
              f'{total / 2**20:.1f} MiB as {", ".join(fmts)}; {len(passes)} declared passes; {len(groups)} page groups '
              f'({grouped} pages in at least one)')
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
