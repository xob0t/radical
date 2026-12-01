"""Reads a texture pack's manifest (runtime/render/texture_pack_manifest.h, formats 3 to 8) and answers questions
the tools ask of it.

    python -I -B tools/texture-pack/manifest.py <manifest> summary
    python -I -B tools/texture-pack/manifest.py <manifest> probe-pages [--source N]
    python -I -B tools/texture-pack/manifest.py <manifest> all-files
    python -I -B tools/texture-pack/manifest.py <manifest> sha256
    python -I -B tools/texture-pack/manifest.py <manifest> verify

probe-pages prints the manifest's own file name and the files the draw check needs for source N (the Vita probe's
check, hosts/vita/main.cpp, which draws every frame of source 0, in tiles when it is bigger than the target): its
pages' files, or the containers that hold them; one per line. all-files prints the manifest's name and every file
of the pack (pages or containers); sha256 the manifest's SHA-256. verify checks every page as the engine does before
it uploads one: a page's own file, or a container, opened once as a regular file of the size the manifest gives; a
page's stored bytes (its file, or its range of a container) of its SHA-256; and an LZ4 page decoded to exactly its
texels' size (that needs the lz4 package; without it, LZ4 pages are checked up to the decode and said so). Exit 1 if
any page fails.

Format 7 keeps the pages in containers: files that hold their pages' stored bytes and nothing else, each page at an
offset (`container`, `offset` in its record; `file` None). A container's records are in containers(); pack_files()
lists the files a pack's folder holds besides its manifest, in either layout, and verify_pack() checks them all.

Format 5 gives each page a codec (0: the texels as they are; 1: one LZ4 block) and the file's stored size; the
SHA-256 covers the stored bytes. Formats 3 and 4 are read as every page uncompressed. Format 6 gives each source the
XXH3-128 of its encoded bytes beside their SHA-256 (`xxh3`, hex, as Python's xxhash gives `xxh3_128().hexdigest()`;
None before format 6): the engine identifies sources by size and XXH3-128 from format 6, by size and SHA-256 before.

source_proof() and check_source_proof() are for a port's packer and stager: the packer recomputes each source's size,
SHA-256 and XXH3-128 from the game's own bytes, requires the manifest's records to be those, and records the result
(the proof) beside the pack; the stager refuses a format 6 pack whose proof is missing, is of another manifest, or
doesn't name every source record the manifest has. From format 6 the engine checks only a source's size and XXH3-128
at LoadImage, so two records whose size and XXH3-128 were swapped would give each atlas the other's pages; the proof
is what rules that out before a pack is sent.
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
VERSIONS = (3, 4, 5, 6, 7, 8)  # 3: no page groups; 4: no codecs; 5: no sources' XXH3-128; 6: a file a page;
# 7: no group flags (8: a group may be named, read ahead only when the game's code names it)
GROUP_NAMED = 1  # format 8's group flag (texture_pack_manifest.h, kGroupNamed)
NEWEST = VERSIONS[-1]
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
# A page's file name: 1 to 64 of [A-Za-z0-9_.-], not starting with a dot; a property's: 1 to 64 of [A-Za-z0-9_];
# a group's: 1 to 64 of [A-Za-z0-9_.:,+-] (valid_name and valid_group_name).
PAGE_NAME = re.compile(rb'[A-Za-z0-9_-][A-Za-z0-9_.-]{0,63}')
PROPERTY_NAME = re.compile(rb'[A-Za-z0-9_]{1,64}')
GROUP_NAME = re.compile(rb'[A-Za-z0-9_.:,+-]{1,64}')


def lz4_bound(n):
    """The most bytes an LZ4 block of n input bytes takes (LZ4_COMPRESSBOUND; the engine's lz4_bound)."""
    return n + n // 255 + 16


def pow2(n):
    return n > 0 and n & (n - 1) == 0


def version_of(data):
    """The manifest's format, from its header: what a host must read to open it. ValueError if it isn't one these
    tools and the engine read."""
    if data[:8] != MAGIC or len(data) < 12:
        raise ValueError('not a texture pack manifest')
    (version,) = struct.unpack_from('<I', data, 8)
    if version not in VERSIONS:
        raise ValueError(f'version {version}, not {VERSIONS[0]} to {NEWEST}')
    return version


def read(data):
    """(pages, passes, sources); read_groups gives the groups too. pages: dicts with file, width, height, format, codec,
    bytes (the texels), stored (the file's size), sha256 (of the file); passes: dicts with vs, ps, cg_vs, cg_ps (the
    Cg digests GXM's programs must have; all zero: none), kind, mask, property; sources: dicts with size, sha256,
    width, height, edge, frames [(x, y, w, h, page, border)]. Raises ValueError on every manifest the engine's parser
    refuses (texture_pack_manifest.cpp, parse_manifest): the same checks, in the same order."""
    pages, passes, sources, _groups = read_groups(data)
    return pages, passes, sources


def read_groups(data):
    """(pages, passes, sources, groups), groups as dicts with name and pages (indices); none in format 3."""
    pages, passes, sources, groups, _containers = read_all(data)
    return pages, passes, sources, groups


def containers(data):
    """Format 7's containers, as dicts with file and size; [] before format 7."""
    return read_all(data)[4]


def read_all(data):
    """(pages, passes, sources, groups, containers). A format 7 page has `container` (an index into containers) and
    `offset`, and `file` None; before format 7, `container` is None and `offset` 0."""
    try:
        return _parse(data)
    except struct.error as e:
        raise ValueError(f'truncated ({e})') from None


def _parse(data):
    version = version_of(data)
    _, nsources, npages, npasses, flags = struct.unpack_from('<IIIII', data, 8)
    pos, pages, passes, sources, groups, boxes = 28, [], [], [], [], []
    ngroups = ncontainers = 0
    if version >= 4:
        (ngroups,) = struct.unpack_from('<I', data, pos)
        pos += 4
    if version >= 7:
        (ncontainers,) = struct.unpack_from('<I', data, pos)
        pos += 4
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
    if version >= 7:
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
            if not PAGE_NAME.fullmatch(raw):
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
    min_page = 56 if version >= 7 else 51 if version >= 5 else 47
    if npages > (len(data) - pos) // min_page:
        raise ValueError(f"{npages} pages don't fit the file")
    for i in range(npages):
        at = f'page {i}'
        name, container, offset = None, None, 0
        if version < 7:
            (n,) = struct.unpack_from('<H', data, pos)
            raw = data[pos + 2 : pos + 2 + n]
            if len(raw) != n:
                raise ValueError(f'{at}: bad name length')
            if not PAGE_NAME.fullmatch(raw):
                raise ValueError(f'{at}: bad file name {raw!r}')
            name = raw.decode('ascii')
            pos += 2 + n
        if version >= 7:
            w, h, fmt, codec, container, size, stored, offset = struct.unpack_from('<HHBBHIIQ', data, pos)
            zero = 0
            pos += 24
        elif version >= 5:
            w, h, fmt, codec, zero, size, stored = struct.unpack_from('<HHBBHII', data, pos)
            pos += 16
        else:
            w, h, fmt, size = struct.unpack_from('<HHII', data, pos)  # the format byte and three zeros
            codec, zero, stored = CODEC_NONE, 0, size
            pos += 12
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
        if zero:
            raise ValueError(f'{at}: reserved bytes not 0')
        if codec not in CODECS:
            raise ValueError(f'{at}: unknown codec {codec}')
        if codec == CODEC_NONE and stored != size:
            raise ValueError(f'{at}: stored {stored} bytes uncompressed, not its {size}')
        if codec == CODEC_LZ4 and not 0 < stored <= lz4_bound(size):
            raise ValueError(f'{at}: {stored} LZ4 bytes, not 1 to {lz4_bound(size)} for {size}')
        if version >= 7:
            if container >= ncontainers:
                raise ValueError(f'{at}: no container {container}')
            if offset > boxes[container]['size'] or stored > boxes[container]['size'] - offset:
                raise ValueError(f"{at}: bytes {offset} + {stored} are past its container's {boxes[container]['size']}")
        pages.append({'file': name, 'container': container, 'offset': offset, 'width': w, 'height': h, 'format': fmt,
                      'codec': codec, 'bytes': size, 'stored': stored, 'sha256': digest.hex()})
    if version >= 7:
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
    source_bytes = 68 if version >= 6 else 52
    if nsources > (len(data) - pos) // source_bytes:
        raise ValueError(f"{nsources} sources don't fit the file")
    frames_total = index_cells = index_entries = 0
    for s in range(nsources):
        at = f'source {s}'
        (size,) = struct.unpack_from('<Q', data, pos)
        digest = data[pos + 8 : pos + 40].hex()
        xxh3 = data[pos + 40 : pos + 56].hex() if version >= 6 else None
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
    flagged = version >= 8
    if ngroups > (len(data) - pos) // (13 if flagged else 9):
        raise ValueError(f"{ngroups} groups don't fit the file")
    entries = 0
    for k in range(ngroups):
        (n,) = struct.unpack_from('<H', data, pos)
        raw = data[pos + 2 : pos + 2 + n]
        if len(raw) != n or not GROUP_NAME.fullmatch(raw):
            raise ValueError(f'group {k}: bad name')
        name = raw.decode('ascii')
        pos += 2 + n
        flags = 0
        if flagged:
            (flags,) = struct.unpack_from('<I', data, pos)
            pos += 4
        (count,) = struct.unpack_from('<I', data, pos)
        pos += 4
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
    if flagged:
        first = {}
        for k, g in enumerate(groups):
            if g['name'] in first:
                raise ValueError(f"group {k}: the same name as group {first[g['name']]}")
            first[g['name']] = k
    for key, what in (('sha256', 'SHA-256'), ('xxh3', 'XXH3-128')):
        if key == 'xxh3' and version < 6:
            continue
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
    and SHA-256 (and from format 6 its XXH3-128) must be those bytes' (ValueError, naming the first that differs).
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
            if key == 'xxh3' and version < 6:
                continue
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
            if key == 'xxh3' and version < 6:
                ok = isinstance(ident.get(key), str)  # recomputed, though the manifest has none to match
            else:
                ok = ident.get(key) == src[key]
            if not ok:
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


def read_page_file(folder, name, stored):
    """The bytes of a page file, read as the engine reads it (open_pack_file), whole from that handle. (bytes, None), or
    (None, why not)."""
    fh, why = open_pack_file(folder, name, stored)
    if why:
        return None, why
    with fh:
        data = fh.read(stored + 1)
    if len(data) != stored:
        return None, f'{len(data)} bytes read, not {stored}'
    return data, None


def check_page_bytes(page, data, decompress):
    """None if a page file's bytes are what the manifest says, as the engine checks them before upload: the stored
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


def verify_page(folder, page, decompress):
    """None if a format 3 to 6 page's file is what the manifest says (as the engine checks it before upload), else why
    not. decompress: lz4.block.decompress, or None to stop an LZ4 page's check before its decode. (A format 7 page is in
    a container: verify_pack.)"""
    if page['file'] is None:
        return 'in a container: check it with verify_pack'
    data, why = read_page_file(folder, page['file'], page['stored'])
    return why if why else check_page_bytes(page, data, decompress)


def probe_files(data, source=0):
    """The files the engine probe needs besides the manifest to draw source `source`: format 7's containers, every one,
    since the engine opens them all when it opens the pack (one missing is a pack that doesn't open); before format 7,
    the files of that source's pages."""
    pages, _, sources, _, boxes = read_all(data)
    if version_of(data) >= 7:
        return [b['file'] for b in boxes]
    need = sorted({f[4] for f in sources[source]['frames']})
    return list(dict.fromkeys(pages[p]['file'] for p in need))


def pack_files(data):
    """The files a pack's folder holds besides its manifest, as [(name, size)]: format 7's containers, or each page's own
    file (its stored size)."""
    pages, _, _, _, boxes = read_all(data)
    if version_of(data) >= 7:
        return [(b['file'], b['size']) for b in boxes]
    return [(p['file'], p['stored']) for p in pages]


def _container_pages(folder, box, pages, members, digests):
    """Format 7: yields (page index, its stored bytes or None, why not) for each page of one container (`members`, the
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
    """Every page of the manifest `data`, checked as the engine checks it before upload: [(page index, why)] for each
    that fails, in page order, [] when all pass. Each page gets its own result.
      - Format 7: each container is opened once, as the engine opens it (a regular file right in the folder, of the
        manifest's size on its handle), and read through once, a page's range at a time, each page checked by
        check_page_bytes as it is read. One page's bytes are held at a time, never the container.
      - Formats 3 to 6: each page's own file is opened and read for that page alone, with its stored size, so two
        records that name one file are each checked against their own size and digest.
    digests: a dict that gets {name: SHA-256} of each file whose pages all passed, hashed from the very bytes those pages
    were checked in, for a caller that sends the files and checks what arrives. A page file two records name is hashed
    at each read, and a page whose read gave other bytes than an earlier one fails."""
    pages, _, _, _, boxes = read_all(data)
    bad = {}
    if version_of(data) >= 7:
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
    else:
        seen = {}
        for i, p in enumerate(pages):
            body, why = read_page_file(folder, p['file'], p['stored'])
            if why:
                bad[i] = f"{p['file']}: {why}"
                continue
            why = check_page_bytes(p, body, decompress)
            if why:
                bad[i] = why
                continue
            digest = hashlib.sha256(body).hexdigest()
            first = seen.setdefault(p['file'], (i, digest))
            if first[1] != digest:
                bad[i] = f"{p['file']}: other bytes than when page {first[0]} read it"
        if digests is not None:
            failed = {pages[i]['file'] for i in bad}
            for name, (_, digest) in seen.items():
                if name not in failed:
                    digests[name] = digest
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
    pages, passes, sources, groups, boxes = read_all(data)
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
