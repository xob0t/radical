#!/usr/bin/env python3
"""Pack the SCE relocation table of a vitasdk .velf (linear time).

    python3 -I tools/vita/relpack/relpack.py <in.velf> <out.velf> [--stats <file.json>]

vita-elf-create writes every relocation as a 12-byte format-0 entry. A big eboot (a dn2cpp game: millions of
pointers in .rodata) gets a table of tens of MiB, which the console refuses to load. This rewrites the table with
the packed formats the module loader also reads (docs/vita-game.md, "Packed relocations"):

- PC-relative relocations whose symbol and site are in one segment (THM_CALL, CALL, JUMP24, THM_JUMP24, PREL31,
  REL32, ...) give the same bytes at any load address. They are dropped, but only when applying them at the link
  address leaves the word as the linker wrote it, under both loader models below.
- Absolute pointers (ABS32, TARGET1) whose word in the segment holds the link-time address of what the entry names
  become formats 6-9: no addend in the table, the loader reads it from the word. A run of them costs one head entry
  and then 4 bytes per 1 (format 6), 4 (7), 7 (8) or 14 (9) pointers.
- Pairs of MOVW/MOVT on one symbol become format 3 (8 bytes for both); everything else format 2 (8 bytes, offset
  relative to the last entry), and a format 1 (8 bytes) or format 0 (12 bytes) head where a relative offset doesn't
  fit or a segment starts.

The loader semantics are two models that must agree: psp2rela's reverse-engineered kernel loader
(src/module_relocation.c) and Vita3K's (vita3k/kernel/src/relocation.cpp). Where they differ the packer stays out:
format 0 never gets a second code, format 3 only takes an addend below 4 MiB (Vita3K reads 22 bits), formats 6-9
only take a word that one segment, by the vaddr and memsz of both models, contains.

tools/vita/relpack/verify.py is the oracle: it applies the original and the packed table to the same images at
random bases under both models and requires identical bytes.
"""

import argparse
import json
import struct
import sys
import time

PT_LOAD = 1
PT_SCE_RELA = 0x60000000
SHT_SCE_RELA = 0x60000000

R_ARM_NONE = 0
R_ARM_ABS32 = 2
R_ARM_REL32 = 3
R_ARM_THM_CALL = 10
R_ARM_CALL = 28
R_ARM_JUMP24 = 29
R_ARM_THM_JUMP24 = 30
R_ARM_TARGET1 = 38
R_ARM_V4BX = 40
R_ARM_TARGET2 = 41
R_ARM_PREL31 = 42
R_ARM_MOVW_ABS_NC = 43
R_ARM_MOVT_ABS = 44
R_ARM_THM_MOVW_ABS_NC = 47
R_ARM_THM_MOVT_ABS = 48

CODE_NAMES = {0: "NONE", 2: "ABS32", 3: "REL32", 10: "THM_CALL", 28: "CALL", 29: "JUMP24", 30: "THM_JUMP24",
              38: "TARGET1", 40: "V4BX", 41: "TARGET2", 42: "PREL31", 43: "MOVW_ABS_NC", 44: "MOVT_ABS",
              47: "THM_MOVW_ABS_NC", 48: "THM_MOVT_ABS"}

# PC-relative codes: S + A - P. With S and P in one segment the result doesn't depend on where it loads.
PCREL_CODES = frozenset({R_ARM_REL32, R_ARM_THM_CALL, R_ARM_CALL, R_ARM_JUMP24, R_ARM_THM_JUMP24, R_ARM_TARGET2,
                         R_ARM_PREL31})
ABS_CODES = frozenset({R_ARM_ABS32, R_ARM_TARGET1})
MOV_PAIRS = {R_ARM_THM_MOVW_ABS_NC: (R_ARM_THM_MOVT_ABS, 1), R_ARM_MOVW_ABS_NC: (R_ARM_MOVT_ABS, 0)}

M32 = 0xFFFFFFFF
MODELS = ("kernel", "vita3k")

# Formats 7, 8, 9: (format, word deltas per entry, bits per delta). Each delta is 1..(1 << bits) - 1 words.
PACKED_WORDS = ((9, 14, 2), (8, 7, 4), (7, 4, 7))
BITS_OF = {7: 7, 8: 4, 9: 2}


class RelpackError(Exception):
    pass


# ---------------------------------------------------------------------------------------------------------------
# The .velf

class Velf:
    """An ELF32 (little-endian ARM) with its program headers and the loadable segments' images."""

    def __init__(self, data):
        self.data = bytes(data)
        d = self.data
        if d[:4] != b"\x7fELF" or d[4] != 1 or d[5] != 1:
            raise RelpackError("not a little-endian ELF32")
        (self.e_phoff, self.e_shoff) = struct.unpack_from("<II", d, 0x1C)
        (self.e_phentsize, self.e_phnum, self.e_shentsize, self.e_shnum,
         self.e_shstrndx) = struct.unpack_from("<HHHHH", d, 0x2A)
        self.phdrs = [list(struct.unpack_from("<8I", d, self.e_phoff + i * self.e_phentsize))
                      for i in range(self.e_phnum)]
        # psp2rela's output keeps an e_shoff past its end: no section headers then.
        has_sh = self.e_shoff and self.e_shoff + self.e_shnum * self.e_shentsize <= len(d)
        self.shdrs = [list(struct.unpack_from("<10I", d, self.e_shoff + i * self.e_shentsize))
                      for i in range(self.e_shnum)] if has_sh else []

    def loads(self):
        """{phdr index: (vaddr, filesz, memsz, file offset)} of the PT_LOAD segments."""
        return {i: (p[2], p[4], p[5], p[1]) for i, p in enumerate(self.phdrs) if p[0] == PT_LOAD}

    def rel_phdrs(self):
        return [i for i, p in enumerate(self.phdrs) if p[0] == PT_SCE_RELA]

    def rel_table(self, i):
        p = self.phdrs[i]
        return self.data[p[1]:p[1] + p[4]]

    def image(self, seg):
        """A segment's bytes as the loader maps them: the file's bytes, then zeros up to memsz."""
        vaddr, filesz, memsz, off = self.loads()[seg]
        img = bytearray(memsz)
        img[:filesz] = self.data[off:off + filesz]
        return img


def replace_rel_table(velf, table):
    """The .velf's bytes with its one SCE relocation segment replaced by `table`: p_filesz and the .sce.rel section's
    size follow it, and whatever came after the old table (the section headers) moves by a multiple of 16."""
    rels = velf.rel_phdrs()
    if len(rels) != 1:
        raise RelpackError(f"expected one SCE relocation segment, found {len(rels)}")
    ri = rels[0]
    p = velf.phdrs[ri]
    off, old = p[1], p[4]
    end = off + old
    delta = len(table) - old
    shift = -((-delta) // 16) * 16  # delta rounded up to a multiple of 16: later offsets keep their alignment
    d = velf.data
    out = bytearray(d[:off])
    out += table
    out += bytes(end + shift - (off + len(table)))
    out += d[end:]
    assert len(out) == len(d) + shift

    def moved(o):
        return o + shift if o >= end else o

    # program headers
    for i, ph in enumerate(velf.phdrs):
        ph = list(ph)
        if i == ri:
            ph[4] = len(table)
        elif ph[4] and ph[1] >= end:
            ph[1] += shift
        elif ph[4] and ph[1] < end and ph[1] + ph[4] > off:
            raise RelpackError(f"program header {i} overlaps the relocation table")
        struct.pack_into("<8I", out, velf.e_phoff + i * velf.e_phentsize, *ph)
    # section headers
    shoff = moved(velf.e_shoff) if velf.e_shoff else 0
    if velf.e_shoff and off <= velf.e_shoff < end:
        raise RelpackError("section header table inside the relocation table")
    struct.pack_into("<I", out, 0x20, shoff)
    found = False
    for i, sh in enumerate(velf.shdrs):
        sh = list(sh)
        nobits = sh[1] == 8
        if sh[1] == SHT_SCE_RELA and sh[4] == off:
            sh[5] = len(table)
            found = True
        elif not nobits and sh[5] and sh[4] >= end:
            sh[4] += shift
        elif not nobits and sh[5] and sh[4] < end and sh[4] + sh[5] > off:
            raise RelpackError(f"section {i} overlaps the relocation table")
        elif sh[4] >= end:
            sh[4] += shift  # empty or NOBITS sections: keep their (meaningless) offsets ordered
        struct.pack_into("<10I", out, shoff + i * velf.e_shentsize, *sh)
    if velf.shdrs and not found:
        raise RelpackError("no .sce.rel section at the relocation segment's offset")
    return bytes(out)


# ---------------------------------------------------------------------------------------------------------------
# Decoding

def decode_type0(table):
    """The entries of a table of format-0 entries only: a list of (patch seg, offset, code, sym seg, addend)."""
    if len(table) % 12:
        raise RelpackError("table size is not a multiple of 12: not all format 0")
    out = []
    for w0, addend, offset in struct.iter_unpack("<III", table):
        if w0 & 0xF:
            raise RelpackError(f"format {w0 & 0xF} entry in a table expected to be all format 0")
        if (w0 >> 20) & 0x7F:
            raise RelpackError("format 0 entry with a second relocation code")
        out.append(((w0 >> 16) & 0xF, offset, (w0 >> 8) & 0xFF, (w0 >> 4) & 0xF, addend))
    return out


ENTRY_SIZE = {0: 12, 1: 8, 2: 8, 3: 8, 4: 4, 5: 4, 6: 4, 7: 4, 8: 4, 9: 4}


def walk(table, model):
    """Yields the table's entries as the loader `model` reads them: (format, fields dict, byte position)."""
    pos, n = 0, len(table)
    while pos < n:
        w0, = struct.unpack_from("<I", table, pos)
        f = w0 & 0xF
        size = ENTRY_SIZE.get(f)
        if size is None:
            raise RelpackError(f"unknown relocation format {f} at {pos}")
        if pos + size > n:
            raise RelpackError(f"format {f} entry at {pos} runs past the table's end")
        if f == 0:
            w1, w2 = struct.unpack_from("<II", table, pos + 4)
            if model == "kernel":
                code2, append = (w0 >> 20) & 0x7F, (w0 >> 27) & 0x1F
            else:
                code2, append = (w0 >> 20) & 0xFF, ((w0 >> 28) & 0xF) * 2
            e = dict(symseg=(w0 >> 4) & 0xF, code=(w0 >> 8) & 0xFF, seg=(w0 >> 16) & 0xF, code2=code2,
                     append=append, addend=w1, offset=w2)
        elif f == 1:
            w1, = struct.unpack_from("<I", table, pos + 4)
            e = dict(symseg=(w0 >> 4) & 0xF, code=(w0 >> 8) & 0xFF, seg=(w0 >> 16) & 0xF,
                     offset=((w0 >> 20) & 0xFFF) | ((w1 & 0x3FF) << 12), addend=w1 >> 10)
        elif f == 2:
            w1, = struct.unpack_from("<I", table, pos + 4)
            e = dict(symseg=(w0 >> 4) & 0xF, code=(w0 >> 8) & 0xFF, delta=w0 >> 16, addend=w1)
        elif f == 3:
            w1, = struct.unpack_from("<I", table, pos + 4)
            e = dict(symseg=(w0 >> 4) & 0xF, thumb=(w0 >> 8) & 1, delta=(w0 >> 9) & 0x3FFFF, append=w0 >> 27,
                     addend=w1 if model == "kernel" else w1 & 0x3FFFFF)
        elif f == 4:
            e = dict(delta=(w0 >> 4) & 0x7FFFFF, append=w0 >> 27)
        elif f == 5:
            e = dict(delta1=(w0 >> 4) & 0x1FF, append1=(w0 >> 13) & 0x1F, delta2=(w0 >> 18) & 0x1FF,
                     append2=w0 >> 27)
        elif f == 6:
            e = dict(delta=w0 >> 4)
        else:
            e = dict(words=w0 >> 4)
        yield f, e, pos
        pos += size


def format_counts(table):
    counts = {}
    for f, _, _ in walk(table, "kernel"):
        counts[f] = counts.get(f, 0) + 1
    return dict(sorted(counts.items()))


# ---------------------------------------------------------------------------------------------------------------
# Applying a table (both loader models)

def _rd(img, off):
    return struct.unpack_from("<I", img, off)[0]


def _wr(img, off, v):
    struct.pack_into("<I", img, off, v & M32)


def write_kernel(img, off, code, s, a, p):
    """psp2rela's module_relocation_write (the console's loader, reverse-engineered). s: symbol segment's load
    address, a: addend, p: the site's load address."""
    dst = _rd(img, off)
    if code in (R_ARM_NONE, R_ARM_V4BX):
        return
    if code in (R_ARM_ABS32, R_ARM_TARGET1):
        _wr(img, off, s + a)
    elif code in (R_ARM_REL32, R_ARM_TARGET2):
        _wr(img, off, s - p + a)
    elif code == R_ARM_THM_CALL:
        x = (s - p + a) & M32
        val = x >> 24
        tmp = (x >> 1) & 0x7FF
        if (dst & 0x10000000) == 0:
            tmp &= ~1
        _wr(img, off, (dst & 0xD000F800) | (((val ^ ~(x >> 23)) & 1) << 29) | (((val ^ ~(x >> 22)) & 1) << 27)
            | (tmp << 16) | ((val & 1) << 10) | ((x >> 12) & 0x3FF))
    elif code in (R_ARM_CALL, R_ARM_JUMP24):
        x = (s - p + a) & M32
        val = dst
        if (val & 0xF0000000) == 0:
            val = (val & 0xFE7FFFFF) | ((x & 3) << 23)
        _wr(img, off, (val & 0xFF000000) | ((x >> 2) & 0xFFFFFF))
    elif code == R_ARM_PREL31:
        _wr(img, off, ((s - p + a) & 0x7FFFFFFF) | (dst & 0x80000000))
    elif code == R_ARM_MOVW_ABS_NC:
        x = (s + a) & M32
        _wr(img, off, (dst & 0xFFF0F000) | (x & 0xFFF) | ((x << 4) & 0xF0000))
    elif code == R_ARM_MOVT_ABS:
        x = (s + a) & M32
        _wr(img, off, (dst & 0xFFF0F000) | ((x >> 16) & 0xFFF) | ((x >> 28) << 16))
    elif code == R_ARM_THM_MOVW_ABS_NC:
        if (dst & 0x8000FBF0) != 0x0000F240:
            raise RelpackError(f"THM_MOVW_ABS_NC site at {off:#x} is not a movw")
        x = (s + a) & M32
        _wr(img, off, (dst & 0x8F00FBF0) | ((x & 0xFF) << 16) | ((x & 0x700) << 20) | (((x >> 11) & 1) << 10)
            | ((x >> 12) & 0xF))
    elif code == R_ARM_THM_MOVT_ABS:
        if (dst & 0x8000FBF0) != 0x0000F2C0:
            raise RelpackError(f"THM_MOVT_ABS site at {off:#x} is not a movt")
        x = (s + a) & M32
        _wr(img, off, (dst & 0x8F00FBF0) | (x & 0xFF0000) | (((x >> 24) & 7) << 28) | ((x >> 17) & 0x400)
            | (x >> 28))
    else:
        raise RelpackError(f"relocation code {code} not handled by the kernel's loader")


def write_vita3k(img, off, code, s, a, p):
    """Vita3K's relocate_entry."""
    if code in (R_ARM_NONE, R_ARM_V4BX, 255):
        return
    if code in (R_ARM_ABS32, R_ARM_TARGET1):
        _wr(img, off, s + a)
    elif code in (R_ARM_REL32, R_ARM_TARGET2):
        _wr(img, off, s + a - p)
    elif code == R_ARM_PREL31:
        _wr(img, off, (s + a - p) & 0x7FFFFFFF)
    elif code == R_ARM_THM_CALL:
        x = (s + a - p) & M32
        w = _rd(img, off)
        up, lo = w & 0xFFFF, w >> 16
        lo = (lo & ~0x7FF) | ((x >> 1) & 0x7FF)
        sign = (x >> 24) & 1
        up = (up & ~0x7FF) | ((x >> 12) & 0x3FF) | (sign << 10)
        j2 = (sign ^ ((~x & M32) >> 22)) & 1
        j1 = (sign ^ ((~x & M32) >> 23)) & 1
        lo = (lo & ~(1 << 11) & ~(1 << 13)) | (j2 << 11) | (j1 << 13)
        _wr(img, off, up | (lo << 16))
    elif code in (R_ARM_CALL, R_ARM_JUMP24):
        x = ((s + a - p) & M32) >> 2
        w = _rd(img, off)
        _wr(img, off, (w & 0xFF000000) | (x & 0xFFFFFF))
    elif code in (R_ARM_MOVW_ABS_NC, R_ARM_MOVT_ABS):
        x = (s + a) & M32
        if code == R_ARM_MOVT_ABS:
            x >>= 16
        x &= 0xFFFF
        w = _rd(img, off)
        _wr(img, off, (w & ~0xF0FFF) | (x & 0xFFF) | (((x >> 12) & 0xF) << 16))
    elif code in (R_ARM_THM_MOVW_ABS_NC, R_ARM_THM_MOVT_ABS):
        x = (s + a) & M32
        if code == R_ARM_THM_MOVT_ABS:
            x >>= 16
        x &= 0xFFFF
        w = _rd(img, off)
        up, lo = w & 0xFFFF, w >> 16
        lo = (lo & ~0x70FF) | (x & 0xFF) | (((x >> 8) & 7) << 12)
        up = (up & ~0x40F) | (((x >> 11) & 1) << 10) | ((x >> 12) & 0xF)
        _wr(img, off, up | (lo << 16))
    # Vita3K ignores the codes it doesn't know


WRITERS = {"kernel": write_kernel, "vita3k": write_vita3k}


class Layout:
    """Where each loadable segment was linked (vaddr, memsz) and where it loads (base)."""

    def __init__(self, loads, bases):
        self.vaddr = {s: v[0] for s, v in loads.items()}
        self.memsz = {s: v[2] for s, v in loads.items()}
        self.base = dict(bases)

    def find_kernel(self, value):
        """The kernel's lookup for formats 6-9: the first segment with (value - vaddr) < memsz."""
        for seg in sorted(self.vaddr):
            if ((value - self.vaddr[seg]) & M32) < self.memsz[seg]:
                return seg
        return None

    def find_vita3k(self, value):
        """Vita3K's: the last segment with vaddr <= value < vaddr + memsz."""
        found = None
        for seg in sorted(self.vaddr):
            if self.vaddr[seg] <= value < self.vaddr[seg] + self.memsz[seg]:
                found = seg
        return found


def apply_table(table, images, layout, model, resolved=None):
    """Applies a relocation table to `images` ({seg: bytearray}, as linked) under a loader model. With `resolved`
    (a list), appends each relocation the table makes as (patch seg, offset, code, sym seg, addend): the addend
    and segment of formats 6-9 are the ones the model takes from memory."""
    write = WRITERS[model]
    kernel = model == "kernel"
    base = layout.base
    seg = off = 0
    symseg = addend = 0
    code1 = code2 = 0
    first = True
    for f, e, pos in walk(table, model):
        if first and f >= 2:
            raise RelpackError(f"table starts with format {f}; the loader needs a format 0 or 1 first")
        first = False
        if f in (0, 1):
            seg, off = e["seg"], e["offset"]
            symseg, addend, code1 = e["symseg"], e["addend"], e["code"]
            code2 = e.get("code2", 0)
            sites = [(off, code1)]
            if code2:
                sites.append((off + e["append"], code2))
        elif f == 2:
            off += e["delta"]
            symseg, addend, code1, code2 = e["symseg"], e["addend"], e["code"], 0
            sites = [(off, code1)]
        elif f == 3:
            off += e["delta"]
            symseg, addend = e["symseg"], e["addend"]
            code1, code2 = ((R_ARM_THM_MOVW_ABS_NC, R_ARM_THM_MOVT_ABS) if e["thumb"]
                            else (R_ARM_MOVW_ABS_NC, R_ARM_MOVT_ABS))
            sites = [(off, code1), (off + e["append"], code2)]
        elif f == 4:
            if (code1, code2) not in ((R_ARM_MOVW_ABS_NC, R_ARM_MOVT_ABS),
                                      (R_ARM_THM_MOVW_ABS_NC, R_ARM_THM_MOVT_ABS)):
                raise RelpackError(f"format 4 at {pos} after a non-MOVW/MOVT entry")
            off += e["delta"]
            sites = [(off, code1), (off + e["append"], code2)]
        elif f == 5:
            if (code1, code2) not in ((R_ARM_MOVW_ABS_NC, R_ARM_MOVT_ABS),
                                      (R_ARM_THM_MOVW_ABS_NC, R_ARM_THM_MOVT_ABS)):
                raise RelpackError(f"format 5 at {pos} after a non-MOVW/MOVT entry")
            off += e["delta1"]
            sites = [(off, code1), (off + e["append1"], code2)]
            o2 = off + e["delta2"]
            sites += [(o2, code1), (o2 + e["append2"], code2)]
            off = o2
        else:
            if f == 6:
                if e["delta"] == 0:
                    raise RelpackError(f"format 6 at {pos} with offset 0")
                deltas = [e["delta"]]
            else:
                bits = BITS_OF[f]
                w, deltas = e["words"], []
                while True:
                    deltas.append((w & ((1 << bits) - 1)) * 4)
                    w >>= bits
                    if not w:
                        break
            img = images[seg]
            for dl in deltas:
                off += dl
                if off + 4 > len(img):
                    raise RelpackError(f"format {f} at {pos}: offset {off:#x} past segment {seg}")
                value = _rd(img, off)
                sseg = layout.find_kernel(value) if kernel else layout.find_vita3k(value)
                if sseg is None:
                    raise RelpackError(f"format {f} at {pos}: word {value:#x} at {seg}:{off:#x} is in no segment")
                a = (value - layout.vaddr[sseg]) & M32
                _wr(img, off, base[sseg] + a)
                if resolved is not None:
                    resolved.append((seg, off, R_ARM_ABS32, sseg, a))
            code1, code2 = R_ARM_ABS32, 0
            if not kernel:
                symseg, addend = sseg, a
            continue
        img = images[seg]
        s = 0 if symseg == 0xF else base[symseg]
        for o, c in sites:
            if o + 4 > len(img):
                raise RelpackError(f"format {f} at {pos}: offset {o:#x} past segment {seg}")
            write(img, o, c, s, addend, base[seg] + o)
            if resolved is not None:
                resolved.append((seg, o, c, symseg, addend))
    return images


# ---------------------------------------------------------------------------------------------------------------
# Packing

def _unchanged_at_link(entry, layout, images):
    """True if applying the entry at the link address leaves its word as linked, under both models."""
    seg, off, code, symseg, addend = entry
    img = images[seg]
    if off + 4 > len(img):
        return False
    word = img[off:off + 4]
    for model in MODELS:
        tmp = bytearray(word)
        try:
            WRITERS[model](tmp, 0, code, layout.vaddr[symseg], addend, layout.vaddr[seg] + off)
        except RelpackError:
            return False
        if tmp != word:
            return False
    return True


def _head(seg, off, code, symseg, addend):
    if off < (1 << 22) and addend < (1 << 22):
        return 1, struct.pack("<II", 1 | (symseg << 4) | (code << 8) | (seg << 16) | ((off & 0xFFF) << 20),
                              ((off >> 12) & 0x3FF) | (addend << 10))
    return 0, struct.pack("<III", (symseg << 4) | (code << 8) | (seg << 16), addend, off)


def pack(entries, velf, stats=None):
    """Packs a list of format-0 entries ((patch seg, offset, code, sym seg, addend)) for `velf`'s segments.
    Returns the new table's bytes."""
    loads = velf.loads()
    layout = Layout(loads, {s: v[0] for s, v in loads.items()})
    images = {s: velf.image(s) for s in loads}
    for e in entries:
        if e[0] not in loads or (e[3] not in loads and e[3] != 0xF):
            raise RelpackError(f"entry {e} names a segment that isn't loaded")

    # Sites: an offset with more than one entry, or two sites whose words overlap, keeps its entries as they were.
    count = {}
    for e in entries:
        k = (e[0], e[1])
        count[k] = count.get(k, 0) + 1
    by_seg = {}
    for (seg, off) in count:
        by_seg.setdefault(seg, []).append(off)
    crowded = set(k for k, n in count.items() if n > 1)
    for seg, offs in by_seg.items():
        offs.sort()
        for i in range(1, len(offs)):
            if offs[i] - offs[i - 1] < 4:
                crowded.add((seg, offs[i]))
                crowded.add((seg, offs[i - 1]))

    st = dict(entries_in=len(entries), dropped_pcrel=0, kept_pcrel=0, abs_packed=0, abs_explicit=0,
              mov_pairs=0, crowded=len(crowded), dropped_none=0)
    kept = []        # entries packed as explicit relocations (heads / format 2)
    words = []       # (seg, off) of pointers for formats 6-9
    movw = {}        # (seg, off) -> entry of an unpaired MOVW
    movt = {}        # (seg, off) -> entry of a MOVT
    fallback = []    # crowded: format 0 at the end, in their original order
    for e in entries:
        seg, off, code, symseg, addend = e
        if (seg, off) in crowded:
            fallback.append(e)
            continue
        if code in (R_ARM_NONE, R_ARM_V4BX):
            st["dropped_none"] += 1
            continue
        if code in PCREL_CODES and symseg == seg:
            if _unchanged_at_link(e, layout, images):
                st["dropped_pcrel"] += 1
                continue
            st["kept_pcrel"] += 1
        elif code in ABS_CODES and symseg != 0xF and off % 4 == 0 and off + 4 <= len(images[seg]):
            value = _rd(images[seg], off)
            if (layout.find_kernel(value) == symseg and layout.find_vita3k(value) == symseg
                    and ((value - layout.vaddr[symseg]) & M32) == addend):
                words.append((seg, off))
                st["abs_packed"] += 1
                continue
            st["abs_explicit"] += 1
        elif code in MOV_PAIRS and symseg != 0xF:
            movw[(seg, off)] = e
            continue
        elif code in (R_ARM_MOVT_ABS, R_ARM_THM_MOVT_ABS) and symseg != 0xF:
            movt[(seg, off)] = e
            continue
        kept.append(e)

    # MOVW/MOVT pairs on one symbol, MOVT 1..31 bytes after the MOVW.
    pairs = []
    for (seg, off), e in sorted(movw.items()):
        want, thumb = MOV_PAIRS[e[2]]
        mate = None
        if e[4] < (1 << 22):
            for d in range(2 if thumb else 4, 32, 2 if thumb else 4):
                t = movt.get((seg, off + d))
                if t is not None and t[2] == want and t[3] == e[3] and t[4] == e[4]:
                    mate = d
                    break
        if mate is None:
            kept.append(e)
        else:
            del movt[(seg, off + mate)]
            pairs.append((seg, off, e[3], e[4], thumb, mate))
    kept.extend(movt.values())
    st["mov_pairs"] = len(pairs)

    # Units per patch segment, sorted by offset: (off, 0, None) pointer word, (off, 1, ...) MOVW/MOVT pair,
    # (off, 2, ...) any other relocation.
    units = {}
    for seg, off in words:
        units.setdefault(seg, []).append((off, 0, None))
    for seg, off, symseg, addend, thumb, d in pairs:
        units.setdefault(seg, []).append((off, 1, (symseg, addend, thumb, d)))
    for seg, off, code, symseg, addend in kept:
        units.setdefault(seg, []).append((off, 2, (code, symseg, addend)))
    # The loader's offset after an entry is its unit's (first) offset. A pair that would need a head (a segment's
    # first unit, or 256 KiB or more after the last) is two units instead, so the MOVT's offset never runs ahead.
    for seg, us in units.items():
        us.sort(key=lambda u: u[0])
        split = []
        for i, (off, kind, data) in enumerate(us):
            if kind == 1 and (i == 0 or off - us[i - 1][0] >= (1 << 18)):
                split.append(i)
        if split:
            for i in reversed(split):
                off, _, (symseg, addend, thumb, d) = us[i]
                c1 = R_ARM_THM_MOVW_ABS_NC if thumb else R_ARM_MOVW_ABS_NC
                c2 = R_ARM_THM_MOVT_ABS if thumb else R_ARM_MOVT_ABS
                us[i] = (off, 2, (c1, symseg, addend))
                us.append((off + d, 2, (c2, symseg, addend)))
            us.sort(key=lambda u: u[0])
        st["mov_pairs"] -= len(split)

    out = bytearray()
    fmt = {}

    def emit(f, b):
        fmt[f] = fmt.get(f, 0) + 1
        out.extend(b)

    for seg in sorted(units):
        us = units[seg]
        cur = None  # the loader's offset after the last entry; None: no head for this segment yet
        i, n = 0, len(us)
        while i < n:
            off, kind, data = us[i]
            if kind == 0 and cur is not None:
                # A run of pointer words: deltas from cur.
                j = i
                deltas = []
                prev = cur
                while j < n and us[j][1] == 0:
                    deltas.append(us[j][0] - prev)
                    prev = us[j][0]
                    j += 1
                k = 0
                while k < len(deltas):
                    best = None
                    for f, maxn, bits in PACKED_WORDS:
                        lim = (1 << bits) * 4
                        c = 0
                        while (c < maxn and k + c < len(deltas) and deltas[k + c] % 4 == 0
                               and 0 < deltas[k + c] < lim):
                            c += 1
                        if c and (best is None or c > best[1]):
                            best = (f, c, bits)
                    if best is None:
                        dl = deltas[k]
                        if not 0 < dl < (1 << 28):
                            raise RelpackError(f"pointer delta {dl:#x} at {seg}:{us[i + k][0]:#x}")
                        emit(6, struct.pack("<I", 6 | (dl << 4)))
                        k += 1
                    else:
                        f, c, bits = best
                        v = 0
                        for t in range(c):
                            v |= (deltas[k + t] // 4) << (bits * t)
                        emit(f, struct.pack("<I", f | (v << 4)))
                        k += c
                cur = us[j - 1][0]
                i = j
                continue
            if kind == 1:
                symseg, addend, thumb, d = data
                assert cur is not None and 0 <= off - cur < (1 << 18)
                emit(3, struct.pack("<II", 3 | (symseg << 4) | (thumb << 8) | ((off - cur) << 9) | (d << 27), addend))
                cur = off
                i += 1
                continue
            if kind == 0:
                # A pointer word with no head yet: the head carries it, with its addend.
                value = _rd(images[seg], off)
                symseg = layout.find_kernel(value)
                code, addend = R_ARM_ABS32, (value - layout.vaddr[symseg]) & M32
            else:
                code, symseg, addend = data
            if cur is not None and off - cur < (1 << 16):
                emit(2, struct.pack("<II", 2 | (symseg << 4) | (code << 8) | ((off - cur) << 16), addend))
            else:
                emit(*_head(seg, off, code, symseg, addend))
            cur = off
            i += 1

    for seg, off, code, symseg, addend in fallback:
        emit(0, struct.pack("<III", (symseg << 4) | (code << 8) | (seg << 16), addend, off))

    if stats is not None:
        stats.update(st)
        stats["formats"] = dict(sorted(fmt.items()))
        stats["bytes_out"] = len(out)
    return bytes(out)


def pack_velf(data, stats=None):
    """The .velf `data` with its relocation table packed."""
    t0 = time.monotonic()
    velf = Velf(data)
    rels = velf.rel_phdrs()
    if len(rels) != 1:
        raise RelpackError(f"expected one SCE relocation segment, found {len(rels)}")
    table = velf.rel_table(rels[0])
    entries = decode_type0(table)
    st = {} if stats is None else stats
    packed = pack(entries, velf, st)
    out = replace_rel_table(velf, packed)
    st["bytes_in"] = len(table)
    st["loads"] = {str(s): dict(vaddr=v[0], filesz=v[1], memsz=v[2]) for s, v in velf.loads().items()}
    st["seconds"] = round(time.monotonic() - t0, 2)
    return out


def summary(st):
    mib = 1 << 20
    fm = " ".join(f"{f}:{n}" for f, n in st["formats"].items())
    return (f"relpack: {st['entries_in']} entries, {st['bytes_in'] / mib:.2f} MiB -> {st['bytes_out'] / mib:.2f} MiB "
            f"(formats {fm}); dropped {st['dropped_pcrel']} same-segment PC-relative (kept {st['kept_pcrel']}), "
            f"{st['abs_packed']} pointers from memory ({st['abs_explicit']} explicit), {st['mov_pairs']} MOVW/MOVT "
            f"pairs, {st['crowded']} crowded sites; {st['seconds']} s")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("input", help="the .velf from vita-elf-create")
    ap.add_argument("output", help="the .velf to write, its relocation table packed")
    ap.add_argument("--stats", help="write the figures as JSON here")
    a = ap.parse_args(argv)
    with open(a.input, "rb") as fh:
        data = fh.read()
    st = {}
    try:
        out = pack_velf(data, st)
    except RelpackError as e:
        # "error:" so vita.py's build-log grep shows the reason, not just ninja's FAILED line.
        print(f"relpack: error: {a.input}: {e}", file=sys.stderr)
        return 1
    tmp = a.output + ".tmp"
    with open(tmp, "wb") as fh:
        fh.write(out)
    import os
    os.replace(tmp, a.output)
    if a.stats:
        with open(a.stats, "w", encoding="utf-8") as fh:
            json.dump(st, fh, indent=1)
    print(summary(st))
    return 0


if __name__ == "__main__":
    sys.exit(main())
