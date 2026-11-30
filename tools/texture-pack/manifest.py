"""Reads a texture pack's manifest (runtime/render/texture_pack_manifest.h, format 1) and answers questions the
tools ask of it.

    python -I -B tools/texture-pack/manifest.py <manifest> summary
    python -I -B tools/texture-pack/manifest.py <manifest> probe-pages [--source N] [--target 1024]
    python -I -B tools/texture-pack/manifest.py <manifest> all-files

probe-pages prints the manifest's own file name and the page files the draw check needs for source N's frames
that fit a target x target render texture (the Vita probe's check, hosts/vita/main.cpp), one per line; all-files
the manifest's name and every page's.
"""

import argparse
import struct
import sys
from pathlib import Path

sys.dont_write_bytecode = True

MAGIC, VERSION = b'RDTXPACK', 1
FORMATS = {1: 'RGBA 4444', 2: 'RGBA8'}


def read(data):
    """(pages, sources). pages: dicts with file, width, height, format, bytes, sha256; sources: dicts with size, sha256,
    width, height, frames [(x, y, w, h, page, px, py)]. Raises ValueError on a damaged manifest."""
    if data[:8] != MAGIC:
        raise ValueError('not a texture pack manifest')
    version, nsources, npages, flags = struct.unpack_from('<IIII', data, 8)
    if version != VERSION or flags:
        raise ValueError(f'version {version}, flags {flags}')
    pos, pages, sources = 24, [], []
    for _ in range(npages):
        (n,) = struct.unpack_from('<H', data, pos)
        name = data[pos + 2 : pos + 2 + n].decode('ascii')
        pos += 2 + n
        w, h, fmt, size = struct.unpack_from('<HHB3xI', data, pos)
        pages.append({'file': name, 'width': w, 'height': h, 'format': fmt, 'bytes': size, 'sha256': data[pos + 12 : pos + 44].hex()})
        pos += 44
    for _ in range(nsources):
        (size,) = struct.unpack_from('<Q', data, pos)
        digest = data[pos + 8 : pos + 40].hex()
        w, h, n = struct.unpack_from('<HHI', data, pos + 40)
        pos += 48
        frames = [struct.unpack_from('<HHHHHHH', data, pos + 14 * i) for i in range(n)]
        pos += 14 * n
        sources.append({'size': size, 'sha256': digest, 'width': w, 'height': h, 'frames': frames})
    if pos != len(data):
        raise ValueError(f'{len(data) - pos} bytes after the last record')
    return pages, sources


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('manifest')
    ap.add_argument('what', choices=['summary', 'probe-pages', 'all-files'])
    ap.add_argument('--source', type=int, default=0)
    ap.add_argument('--target', type=int, default=1024)
    a = ap.parse_args()
    path = Path(a.manifest)
    pages, sources = read(path.read_bytes())
    if a.what == 'summary':
        total = sum(p['bytes'] for p in pages)
        fmts = sorted({FORMATS.get(p['format'], '?') for p in pages})
        print(f'{len(sources)} sources, {sum(len(s["frames"]) for s in sources)} frames, {len(pages)} pages, '
              f'{total / 2**20:.1f} MiB as {", ".join(fmts)}')
        return
    if a.what == 'all-files':
        print(path.name)
        for p in pages:
            print(p['file'])
        return
    need = sorted({f[4] for f in sources[a.source]['frames'] if f[2] + 4 <= a.target and f[3] + 4 <= a.target})
    print(path.name)
    for p in need:
        print(pages[p]['file'])


if __name__ == '__main__':
    main()
