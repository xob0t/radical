"""Reads a texture pack's manifest (runtime/render/texture_pack_manifest.h, format 8) and answers questions
the tools ask of it.

    python -I -B tools/texture-pack/manifest.py <manifest> summary
    python -I -B tools/texture-pack/manifest.py <manifest> probe-pages [--source N]
    python -I -B tools/texture-pack/manifest.py <manifest> all-files
    python -I -B tools/texture-pack/manifest.py <manifest> sha256
    python -I -B tools/texture-pack/manifest.py <manifest> verify

probe-pages and all-files list the manifest and every container, one file per line. sha256 prints the manifest's
SHA-256. verify opens each container once, checks its size, and reads one page at a time. It checks each page's
stored SHA-256 and decodes LZ4 pages to check their texel size when the lz4 package is available. It exits with
status 1 if any page fails.

source_proof() recomputes each source's size, SHA-256 and XXH3-128 from the game's encoded bytes. A port's packer
records the proof beside the pack, and check_source_proof() lets the stager verify it against the manifest.
"""

import argparse
import collections
import hashlib
import os
import re
import stat
import struct
import sys
from pathlib import Path

sys.dont_write_bytecode = True

MAGIC = b'RDTXPACK'
VERSION = 8
GROUP_NAMED = 1  # texture_pack_manifest.h, kGroupNamed
FORMATS = {1: 'RGBA 4444', 2: 'RGBA8'}
TEXEL_BYTES = {1: 2, 2: 4}
CODEC_NONE, CODEC_LZ4 = 0, 1
CODECS = {CODEC_NONE: 'uncompressed', CODEC_LZ4: 'LZ4'}
KINDS = {1: 'samples uv0', 2: 'independent at 0', 3: 'samples uv0, independent at 0'}
# The engine's limits (texture_pack_manifest.h). The parser below makes parse_manifest's checks, in its order, so a
# manifest these tools accept is one the engine opens.
MAX_SIDE = 16384       # sources
MAX_PAGE_SIDE = 4096   # pages
MAX_BORDER = 16
MAX_SOURCES = 4096
MAX_PAGES = 65535
MAX_PASSES = 1024
MAX_FRAMES = 1 << 21
MAX_GROUPS = 65535
MAX_CONTAINERS = 256
MAX_GROUP_ENTRIES = 1 << 20
INDEX_CELL = 64
MAX_INDEX_CELLS = 1 << 22
MAX_INDEX_ENTRIES = 1 << 23
EDGE_REPEAT = 2
SAMPLES_UV0, ZERO_INDEPENDENT = 1, 2
# A container's file name: 1 to 64 of [A-Za-z0-9_.-], not starting with a dot; a property's: 1 to 64 of [A-Za-z0-9_];
# a group's: 1 to 64 of [A-Za-z0-9_.:,+-] (valid_name and valid_group_name).
CONTAINER_NAME = re.compile(rb'[A-Za-z0-9_-][A-Za-z0-9_.-]{0,63}')
PROPERTY_NAME = re.compile(rb'[A-Za-z0-9_]{1,64}')
GROUP_NAME = re.compile(rb'[A-Za-z0-9_.:,+-]{1,64}')


def lz4_bound(n):
    """The most bytes an LZ4 block of n input bytes takes (LZ4_COMPRESSBOUND; the engine's lz4_bound)."""
    return n + n // 255 + 16


def pow2(n):
    return n > 0 and n & (n - 1) == 0


def version_of(data):
    """The manifest's format from its header. Raises ValueError for unsupported formats."""
    if data[:8] != MAGIC:
        raise ValueError('not a texture pack manifest')
    if len(data) < 12:
        raise ValueError('truncated header')
    (version,) = struct.unpack_from('<I', data, 8)
    if version != VERSION:
        raise ValueError(f'unsupported texture pack format {version} (expected {VERSION})')
    return version


def read(data):
    """Returns (pages, passes, sources). See read_all for the container layout."""
    pages, passes, sources, _groups = read_groups(data)
    return pages, passes, sources


def read_groups(data):
    """(pages, passes, sources, groups), groups as dicts with name, pages (indices) and named (a bool)."""
    pages, passes, sources, groups, _containers = read_all(data)
    return pages, passes, sources, groups


def containers(data):
    """Containers as dicts with file and size."""
    return read_all(data)[4]


def read_all(data):
    """Returns (pages, passes, sources, groups, containers). Each page points to its stored
    bytes by container index and offset. Its legacy `file` key is always None.
    """
    try:
        return _parse(data)
    except struct.error as e:
        raise ValueError(f'truncated ({e})') from None


def _parse(data):
    version_of(data)
    if len(data) < 36:
        raise ValueError('truncated header')
    nsources, npages, npasses, flags, ngroups, ncontainers = struct.unpack_from('<IIIIII', data, 12)
    pos, pages, passes, sources, groups, boxes = 36, [], [], [], [], []
    if flags:
        raise ValueError('unknown flags')
    if ngroups > MAX_GROUPS:
        raise ValueError(f'{ngroups} groups: more than {MAX_GROUPS}')
    if npages > MAX_PAGES:
        raise ValueError(f'{npages} pages: more than {MAX_PAGES}')
    if nsources > MAX_SOURCES:
        raise ValueError(f'{nsources} sources: more than {MAX_SOURCES}')
    if npasses > MAX_PASSES:
        raise ValueError(f'{npasses} passes: more than {MAX_PASSES}')
    if ncontainers > MAX_CONTAINERS:
        raise ValueError(f'{ncontainers} containers: more than {MAX_CONTAINERS}')
    if ncontainers == 0 and npages > 0:
        raise ValueError('pages and no container')
    if ncontainers > (len(data) - pos) // 11:
        raise ValueError(f"{ncontainers} containers don't fit the file")
    for i in range(ncontainers):
        at = f'container {i}'
        (n,) = struct.unpack_from('<H', data, pos)
        raw = data[pos + 2 : pos + 2 + n]
        if len(raw) != n or n == 0 or n > 64:
            raise ValueError(f'{at}: bad name length')
        if not CONTAINER_NAME.fullmatch(raw):
            raise ValueError(f'{at}: bad file name {raw!r}')
        (size,) = struct.unpack_from('<Q', data, pos + 2 + n)
        pos += 10 + n
        if size == 0:
            raise ValueError(f'{at}: no bytes')
        name = raw.decode('ascii')
        # The PC's and the Vita's file systems ignore letter case: names equal but for it are one file.
        for k, b in enumerate(boxes):
            if b['file'].lower() == name.lower():
                raise ValueError(f'{at}: the same name as container {k} (letter case aside)')
        boxes.append({'file': name, 'size': size})
    if npages > (len(data) - pos) // 56:
        raise ValueError(f"{npages} pages don't fit the file")
    for i in range(npages):
        at = f'page {i}'
        w, h, fmt, codec, container, size, stored, offset = struct.unpack_from('<HHBBHIIQ', data, pos)
        pos += 24
        digest = data[pos : pos + 32]
        if len(digest) != 32:
            raise ValueError('truncated page records')
        pos += 32
        if w < 1 or h < 1:
            raise ValueError(f'{at}: bad size')
        if w > MAX_PAGE_SIDE or h > MAX_PAGE_SIDE:
            raise ValueError(f'{at}: {w}x{h} is over the {MAX_PAGE_SIDE} a page may be on every backend')
        if not pow2(w) or not pow2(h):
            raise ValueError(f"{at}: {w}x{h}: a side isn't a power of two")
        if fmt not in TEXEL_BYTES:
            raise ValueError(f'{at}: unknown texel format {fmt}')
        if w * h * TEXEL_BYTES[fmt] != size:
            raise ValueError(f"{at}: byte count isn't width x height x texel size")
        if codec not in CODECS:
            raise ValueError(f'{at}: unknown codec {codec}')
        if codec == CODEC_NONE and stored != size:
            raise ValueError(f'{at}: stored {stored} bytes uncompressed, not its {size}')
        if codec == CODEC_LZ4 and not 0 < stored <= lz4_bound(size):
            raise ValueError(f'{at}: {stored} LZ4 bytes, not 1 to {lz4_bound(size)} for {size}')
        if container >= ncontainers:
            raise ValueError(f'{at}: no container {container}')
        if offset > boxes[container]['size'] or stored > boxes[container]['size'] - offset:
            raise ValueError(f"{at}: bytes {offset} + {stored} are past its container's {boxes[container]['size']}")
        pages.append({'file': None, 'container': container, 'offset': offset, 'width': w, 'height': h, 'format': fmt,
                      'codec': codec, 'bytes': size, 'stored': stored, 'sha256': digest.hex()})
    # Each container is exactly its pages: no two ranges overlap, and they add up to its size.
    order = sorted(range(npages), key=lambda i: (pages[i]['container'], pages[i]['offset'], i))
    held = [0] * ncontainers
    for k, i in enumerate(order):
        pg = pages[i]
        if k:
            prev = pages[order[k - 1]]
            if prev['container'] == pg['container'] and prev['offset'] + prev['stored'] > pg['offset']:
                raise ValueError(f"page {max(order[k - 1], i)}: its bytes overlap page {min(order[k - 1], i)}'s")
        held[pg['container']] += pg['stored']
    for c, b in enumerate(boxes):
        if held[c] != b['size']:
            raise ValueError(f"container {c}: {b['size']} bytes, and its pages hold {held[c]}")
    if npasses > (len(data) - pos) // 132:
        raise ValueError(f"{npasses} passes don't fit the file")
    seen = {}
    for i in range(npasses):
        at = f'pass {i}'
        if len(data) - pos < 132:
            raise ValueError('truncated pass records')
        vs, ps, cg_vs, cg_ps = (data[pos + 32 * k : pos + 32 * (k + 1)].hex() for k in range(4))
        kind, mask, n = struct.unpack_from('<BBH', data, pos + 128)
        pos += 132
        prop = ''
        if kind == 0 or kind & ~(SAMPLES_UV0 | ZERO_INDEPENDENT):
            raise ValueError(f'{at}: unknown kind')
        if kind & ZERO_INDEPENDENT:
            if mask == 0 or mask > 15:
                raise ValueError(f'{at}: bad component mask')
            raw = data[pos : pos + n]
            if len(raw) != n or not PROPERTY_NAME.fullmatch(raw):
                raise ValueError(f'{at}: bad property name')
            prop = raw.decode('ascii')
            pos += n
        elif mask or n:
            raise ValueError(f'{at}: a mask or a property without kZeroIndependent')
        if (vs, ps) in seen:
            raise ValueError(f'{at}: the same programs as pass {seen[(vs, ps)]}')
        seen[(vs, ps)] = i
        passes.append({'vs': vs, 'ps': ps, 'cg_vs': cg_vs, 'cg_ps': cg_ps, 'kind': kind, 'mask': mask, 'property': prop})
    source_bytes = 68
    if nsources > (len(data) - pos) // source_bytes:
        raise ValueError(f"{nsources} sources don't fit the file")
    frames_total = index_cells = index_entries = 0
    for s in range(nsources):
        at = f'source {s}'
        (size,) = struct.unpack_from('<Q', data, pos)
        digest = data[pos + 8 : pos + 40].hex()
        xxh3 = data[pos + 40 : pos + 56].hex()
        w, h, edge, n = struct.unpack_from('<HHII', data, pos + source_bytes - 12)  # the edge byte and three zeros
        pos += source_bytes
        if size == 0:
            raise ValueError(f'{at}: no encoded size')
        if w < 1 or h < 1 or w > MAX_SIDE or h > MAX_SIDE:
            raise ValueError(f'{at}: {w}x{h}: a side is 0 or over {MAX_SIDE}')
        if not pow2(w) or not pow2(h):
            raise ValueError(f"{at}: {w}x{h}: a side isn't a power of two")
        if edge > EDGE_REPEAT:
            raise ValueError(f'{at}: unknown edge')
        frames_total += n
        if frames_total > MAX_FRAMES:
            raise ValueError(f'{at}: more than {MAX_FRAMES} frames in all')
        if n > (len(data) - pos) // 12:
            raise ValueError(f"{at}: {n} frames don't fit the file")
        index_cells += -(-w // INDEX_CELL) * -(-h // INDEX_CELL)
        if index_cells > MAX_INDEX_CELLS:
            raise ValueError(f'{at}: the frame index would be too big (cells)')
        frames = []
        for i in range(n):
            x, y, fw, fh, page, border, zero = struct.unpack_from('<HHHHHBB', data, pos)
            pos += 12
            fat = f'{at} frame {i}'
            if fw == 0 or fh == 0:
                raise ValueError(f'{fat}: empty')
            if zero:
                raise ValueError(f'{fat}: reserved byte not 0')
            if x + fw > w or y + fh > h:
                raise ValueError(f'{fat}: outside the source')
            if border > MAX_BORDER:
                raise ValueError(f'{fat}: border over {MAX_BORDER}')
            if page >= npages:
                raise ValueError(f'{fat}: no page {page}')
            pg = pages[page]
            if pg['width'] > w or pg['height'] > h:  # powers of two: "divides" is "not bigger"
                raise ValueError(f'{fat}: its page is bigger than the source')
            if fw > pg['width'] or fh > pg['height']:
                raise ValueError(f'{fat}: bigger than its page')
            cx0, cx1 = _cells(x - border, x + fw + border, w)
            cy0, cy1 = _cells(y - border, y + fh + border, h)
            index_entries += (cx1 - cx0 + 1) * (cy1 - cy0 + 1)
            if index_entries > MAX_INDEX_ENTRIES:
                raise ValueError(f'{fat}: the frame index would be too big (entries)')
            frames.append((x, y, fw, fh, page, border))
        sources.append({'size': size, 'sha256': digest, 'xxh3': xxh3, 'width': w, 'height': h, 'edge': edge, 'frames': frames})
    if ngroups > (len(data) - pos) // 13:
        raise ValueError(f"{ngroups} groups don't fit the file")
    entries = 0
    for k in range(ngroups):
        (n,) = struct.unpack_from('<H', data, pos)
        raw = data[pos + 2 : pos + 2 + n]
        if len(raw) != n or not GROUP_NAME.fullmatch(raw):
            raise ValueError(f'group {k}: bad name')
        name = raw.decode('ascii')
        pos += 2 + n
        flags, count = struct.unpack_from('<II', data, pos)
        pos += 8
        if flags & ~GROUP_NAMED:
            raise ValueError(f'group {k}: unknown flags')
        if count == 0:
            raise ValueError(f'group {name}: no pages')
        if count > npages:
            raise ValueError(f"group {name}: {count} pages, more than the pack's")
        entries += count
        if entries > MAX_GROUP_ENTRIES:
            raise ValueError(f'group {name}: more than {MAX_GROUP_ENTRIES} group entries in all')
        if 2 * count > len(data) - pos:
            raise ValueError(f"group {name}: {count} pages don't fit the file")
        members = list(struct.unpack_from(f'<{count}H', data, pos))
        if any(p >= npages for p in members):
            raise ValueError(f"group {name}: a page that isn't there")
        named = bool(flags & GROUP_NAMED)
        if named:
            if len(set(members)) != count:
                raise ValueError(f'group {name}: a page twice')
        elif any(b <= a for a, b in zip(members, members[1:])):
            raise ValueError(f'group {name}: pages not strictly increasing')
        pos += 2 * count
        groups.append({'name': name, 'pages': members, 'named': named})
    if pos != len(data):
        raise ValueError(f'{len(data) - pos} bytes after the last record')
    first = {}
    for k, g in enumerate(groups):
        if g['name'] in first:
            raise ValueError(f"group {k}: the same name as group {first[g['name']]}")
        first[g['name']] = k
    for key, what in (('sha256', 'SHA-256'), ('xxh3', 'XXH3-128')):
        first = {}
        for s, src in enumerate(sources):
            if src[key] in first:
                raise ValueError(f"source {s}: the same digest ({what}) as source {first[src[key]]}")
            first[src[key]] = s
    return pages, passes, sources, groups, boxes


def _cells(lo, hi, side):
    """Index cells [first, last] that [lo, hi) covers, clipped to a source side (the engine's cells())."""
    lo, hi = max(lo, 0), min(hi, side)
    return lo // INDEX_CELL, (max(hi, lo + 1) - 1) // INDEX_CELL


# The proof's record (source_proof): its version, and XXH3-128 digests the xxhash package must give (xxHash's own for
# no bytes, and for b'abc'), so a proof is made with the digest the engine computes (core/xxh3.h).
SOURCE_PROOF_VERSION = 1
XXH3_KNOWN = ((b'', '99aa06d3014798d86001c324468d497f'), (b'abc', '06b05ab6733a618578af5f94892f3950'))


def xxh3_128_hex(data):
    """XXH3-128 of data, hex, as the engine's core/xxh3.h gives it (XXH128_canonical_t). Needs the xxhash package;
    ValueError if there is none, or it gives other digests for known input."""
    try:
        import xxhash
    except ImportError:
        raise ValueError('no xxhash package for XXH3-128 (python -m pip install xxhash)') from None
    for known, want in XXH3_KNOWN:
        if xxhash.xxh3_128(known).hexdigest() != want:
            raise ValueError(f'the xxhash package gives XXH3-128 {xxhash.xxh3_128(known).hexdigest()} for {known!r}, '
                             f'not {want}')
    return xxhash.xxh3_128(data).hexdigest()


def source_identity(data):
    """What a manifest names a source's encoded bytes by: {'size', 'sha256', 'xxh3'} (hex)."""
    return {'size': len(data), 'sha256': hashlib.sha256(data).hexdigest(), 'xxh3': xxh3_128_hex(data)}


def source_proof(manifest_data, source_bytes):
    """The proof that a manifest's source records are the bytes they name. source_bytes: each source's encoded bytes,
    in the manifest's order, as read from the game's own data (not from anything the packer wrote). Each record's size
    and both digests must match those bytes (ValueError, naming the first that differs).
    Returns a record to keep beside the pack: {'version', 'manifest_sha256', 'manifest_format', 'sources': [{'size',
    'sha256', 'xxh3'}]}, every value recomputed from source_bytes."""
    version = version_of(manifest_data)
    _, _, sources, _ = read_groups(manifest_data)
    source_bytes = list(source_bytes)
    if len(source_bytes) != len(sources):
        raise ValueError(f'{len(source_bytes)} sources given, and the manifest has {len(sources)}')
    got = []
    for k, (src, data) in enumerate(zip(sources, source_bytes)):
        ident = source_identity(data)
        for key, what in (('size', 'size'), ('sha256', 'SHA-256'), ('xxh3', 'XXH3-128')):
            if src[key] != ident[key]:
                raise ValueError(f"source {k}: the manifest's {what} is {src[key]}, and the source's bytes have "
                                 f'{ident[key]}')
        got.append(ident)
    return {'version': SOURCE_PROOF_VERSION, 'manifest_sha256': hashlib.sha256(manifest_data).hexdigest(),
            'manifest_format': version, 'sources': got}


def check_source_proof(manifest_data, proof):
    """None if `proof` (source_proof's record) is of this very manifest and names each of its source records as they
    are, the reason otherwise."""
    if not isinstance(proof, dict):
        return 'no record of the source check (source_identity)'
    if proof.get('version') != SOURCE_PROOF_VERSION:
        return f'the source check is recorded as version {proof.get("version")!r}, not {SOURCE_PROOF_VERSION}'
    digest = hashlib.sha256(manifest_data).hexdigest()
    if proof.get('manifest_sha256') != digest:
        return f'the source check was of manifest {proof.get("manifest_sha256")!r}, not this one ({digest})'
    version = version_of(manifest_data)
    _, _, sources, _ = read_groups(manifest_data)
    got = proof.get('sources')
    if proof.get('manifest_format') != version or not isinstance(got, list) or len(got) != len(sources):
        return (f'the source check names {len(got) if isinstance(got, list) else "no"} sources of format '
                f'{proof.get("manifest_format")!r}; the manifest has {len(sources)}, format {version}')
    for k, (src, ident) in enumerate(zip(sources, got)):
        if not isinstance(ident, dict):
            return f'source {k}: no record in the source check'
        for key in ('size', 'sha256', 'xxh3'):
            if ident.get(key) != src[key]:
                return f"source {k}: the source check found {key} {ident.get(key)!r}, the manifest says {src[key]!r}"
    return None


def lz4_decoder():
    """lz4.block.decompress, or None without the lz4 package."""
    try:
        import lz4.block
    except ImportError:
        return None
    return lz4.block.decompress


def open_pack_file(folder, name, size):
    """A file of the pack opened as the engine opens it (texture_pack_file.h): a regular file right in the folder, not a
    link, opened once, whose size on the open handle is `size`. (a binary file object, None), or (None, why not)."""
    path = Path(folder) / name
    try:
        if path.is_symlink() or Path(os.path.realpath(path)).parent != Path(os.path.realpath(folder)):
            return None, "not a regular file in the pack's folder"
        flags = os.O_RDONLY | getattr(os, 'O_BINARY', 0) | getattr(os, 'O_NOFOLLOW', 0)
        fd = os.open(path, flags)
    except OSError as e:
        return None, f'not readable ({e.strerror or e})'
    fh = os.fdopen(fd, 'rb')
    st = os.fstat(fh.fileno())
    why = None
    if not stat.S_ISREG(st.st_mode):
        why = 'not a regular file'
    elif st.st_size != size:
        why = f'{st.st_size} bytes, not {size}'
    if why:
        fh.close()
        return None, why
    return fh, None


def check_page_bytes(page, data, decompress):
    """None if a page's stored bytes are what the manifest says, as the engine checks them before upload: the stored
    size, the SHA-256, checked before anything decodes them, and an LZ4 block that decodes to exactly the page's
    texels (LZ4_decompress_safe into a buffer of exactly that size; a block that decodes to fewer bytes is refused,
    as the engine refuses it). decompress: lz4.block.decompress, or None to stop an LZ4 page's check before its
    decode."""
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


def probe_files(data, source=0):
    """The files the probe needs besides the manifest. The engine opens every container."""
    return [b['file'] for b in containers(data)]


def pack_files(data):
    """The pack's containers as (name, size) pairs."""
    return [(b['file'], b['size']) for b in containers(data)]


def _container_pages(folder, box, pages, members, digests):
    """Yields (page index, its stored bytes or None, why not) for each page of one container (`members`, the
    indices of its pages), read from one handle opened as the engine opens it (open_pack_file), page after page in the
    container's order. The parser has checked that its pages tile it exactly, so reading them in offset order reads
    every byte once and holds one page at a time. digests: gets {name: SHA-256} of the whole file, hashed from those
    reads, once every page was read and nothing followed."""
    fh, why = open_pack_file(folder, box['file'], box['size'])
    if why:
        for i in members:
            yield i, None, why
        return
    whole = hashlib.sha256()
    with fh:
        ordered = sorted(members, key=lambda k: pages[k]['offset'])
        at, failed = 0, None
        for idx, i in enumerate(ordered):
            p = pages[i]
            if failed:
                yield i, None, failed
                continue
            if p['offset'] != at:  # the parser refuses gaps and overlaps: only a guard
                failed = f'page {i} is at {p["offset"]}, not right after the page before ({at})'
                yield i, None, failed
                continue
            chunk = fh.read(p['stored'])
            if len(chunk) != p['stored']:
                failed = f'the file ends at {at + len(chunk)}, in a page of {p["stored"]} bytes at {at}'
                yield i, None, failed
                continue
            whole.update(chunk)
            at += len(chunk)
            if idx == len(ordered) - 1 and fh.read(1):
                failed = f'more than its {box["size"]} bytes when read'
                yield i, None, failed
                continue
            yield i, chunk, None
        if failed is None and digests is not None:
            digests[box['file']] = whole.hexdigest()


def verify_pack(folder, data, decompress, digests=None):
    """Returns (page index, reason) for each failed page in page order.
    Reads each container once, holding a page at a time. When digests is supplied, records
    the SHA-256 of each container whose pages all pass.
    """
    pages, _, _, _, boxes = read_all(data)
    bad = {}
    members = [[] for _ in boxes]
    for i, p in enumerate(pages):
        members[p['container']].append(i)
    for k, box in enumerate(boxes):
        got = {}
        for i, chunk, why in _container_pages(folder, box, pages, members[k], got):
            if why is None:
                why = check_page_bytes(pages[i], chunk, decompress)
                why = why and f"{box['file']} at {pages[i]['offset']}: {why}"
            else:
                why = f"{box['file']}: {why}"
            if why:
                bad[i] = why
        if digests is not None and box['file'] in got and not any(i in bad for i in members[k]):
            digests[box['file']] = got[box['file']]
    return sorted(bad.items())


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
    try:
        pages, passes, sources, groups, boxes = read_all(data)
    except ValueError as e:
        ap.exit(1, f'{path}: {e}\n')
    if a.what == 'verify':
        decompress = lz4_decoder()
        lz4_pages = sum(1 for p in pages if p['codec'] == CODEC_LZ4)
        bad = verify_pack(path.parent, data, decompress)
        for i, why in bad:
            print(f'page {i}: {why}')
        note = ''
        if lz4_pages and not decompress:
            note = f'; {lz4_pages} LZ4 pages checked by size and SHA-256 only (no lz4 package to decode them)'
        where = f' in {len(boxes)} container{"s" if len(boxes) != 1 else ""}' if boxes else ''
        print(f'{len(pages) - len(bad)} of {len(pages)} pages verified{where}{note}')
        sys.exit(1 if bad else 0)
    if a.what == 'summary':
        total = sum(p['bytes'] for p in pages)
        stored = sum(p['stored'] for p in pages)
        fmts = sorted({FORMATS.get(p['format'], '?') for p in pages})
        codecs = collections.Counter(CODECS[p['codec']] for p in pages)
        grouped = len({i for g in groups for i in g['pages']})
        where = f' in {len(boxes)} container{"s" if len(boxes) != 1 else ""}' if boxes else ''
        print(f'format {version_of(data)}: {len(sources)} sources, {sum(len(s["frames"]) for s in sources)} frames, '
              f'{len(pages)} pages, {total / 2**20:.1f} MiB as {", ".join(fmts)}, {stored / 2**20:.1f} MiB stored{where} '
              f'({", ".join(f"{n} {c}" for c, n in sorted(codecs.items()))}); {len(passes)} declared passes; '
              f'{len(groups)} page groups ({grouped} pages in at least one)')
        for p in passes:
            extra = f' when {p["property"]} is 0 (mask {p["mask"]:x})' if p['kind'] & 2 else ''
            cg = f'Cg {p["cg_vs"][:12]}.../{p["cg_ps"][:12]}...' if (p['cg_vs'] + p['cg_ps']).strip('0') else 'no Cg programs'
            print(f'  pass {p["vs"][:12]}.../{p["ps"][:12]}... ({cg}): {KINDS.get(p["kind"], "?")}{extra}')
        return
    if a.what == 'all-files':
        print(path.name)
        for name, _size in pack_files(data):
            print(name)
        return
    print(path.name)
    for name in probe_files(data, a.source):
        print(name)


if __name__ == '__main__':
    main()
