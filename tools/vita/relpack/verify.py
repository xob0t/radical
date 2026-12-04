#!/usr/bin/env python3
"""The oracle for relpack: a packed .velf must load to the same bytes as the original.

    python3 -I tools/vita/relpack/verify.py <original.velf> <packed.velf> [--layouts N] [--seed S] [--foreign]

1. Structure: the ELF header, the program headers and every loadable segment's bytes are the original's; only the
   relocation table (its size, the section headers' offset) differs.
2. Relocations: every relocation the packed table makes (under each loader model, the segment and addend of
   formats 6-9 read from the word in memory) is one of the original's, and every original one it doesn't make is a
   same-segment PC-relative one that leaves its word as linked. So each in-memory addend is the link-time address.
3. Images: the original and the packed table, applied to the segments at the link address and at N random load
   addresses, under both loader models (psp2rela's kernel and Vita3K's), give byte-identical segments.

--foreign compares a table another tool wrote (psp2rela's output, which also moves segments and splits the table):
only check 3, each .velf's segments relocated from its own bytes.
"""

import argparse
import collections
import random
import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import relpack  # noqa: E402
from relpack import M32, MODELS, Layout, RelpackError, Velf, apply_table  # noqa: E402


def layouts(velf, n, seed):
    """The link layout, then n random load layouts (4 KiB-aligned bases, random gaps, one with the order swapped)."""
    loads = velf.loads()
    segs = sorted(loads)
    out = [("link", {s: loads[s][0] for s in segs})]
    rng = random.Random(seed)
    for k in range(n):
        order = list(segs)
        if k % 3 == 2:
            order.reverse()
        total = sum((loads[s][2] + 0xFFF) & ~0xFFF for s in segs) + len(segs) * (16 << 20)
        base = 0x81000000 + rng.randrange(0, max(1, (0x60000000 - total) >> 12)) * 0x1000
        bases = {}
        for s in order:
            bases[s] = base
            base = ((base + loads[s][2] + 0xFFF) & ~0xFFF) + rng.randrange(0, 4096) * 0x1000
        out.append((f"random{k}", bases))
    return out


def check_structure(orig, packed):
    errors = []
    if orig.data[:0x20] != packed.data[:0x20] or orig.data[0x24:0x34] != packed.data[0x24:0x34]:
        errors.append("ELF header differs (beyond e_shoff)")
    if len(orig.phdrs) != len(packed.phdrs):
        errors.append("program header count differs")
        return errors
    for i, (a, b) in enumerate(zip(orig.phdrs, packed.phdrs)):
        if a[0] == relpack.PT_SCE_RELA:
            if b[0] != a[0] or b[2:4] != a[2:4] or b[5:] != a[5:]:
                errors.append(f"relocation phdr {i} differs beyond offset and size")
        elif a != b:
            errors.append(f"phdr {i} differs: {a} vs {b}")
    for s, (vaddr, filesz, memsz, off) in orig.loads().items():
        if orig.image(s) != packed.image(s):
            errors.append(f"segment {s} bytes differ")
    if len(orig.shdrs) != len(packed.shdrs):
        errors.append("section count differs")
    else:
        for i, (a, b) in enumerate(zip(orig.shdrs, packed.shdrs)):
            if a[:4] != b[:4] or a[6:] != b[6:]:
                errors.append(f"section {i} differs beyond offset and size")
            elif a[1] not in (8, relpack.SHT_SCE_RELA) and a[5] and \
                    orig.data[a[4]:a[4] + a[5]] != packed.data[b[4]:b[4] + b[5]]:
                errors.append(f"section {i} bytes differ")
    return errors


def check_relocations(orig, packed, model):
    """Check 2. Returns (errors, figures)."""
    errors = []
    loads = orig.loads()
    link = Layout(loads, {s: v[0] for s, v in loads.items()})
    images = {s: orig.image(s) for s in loads}
    (ri,) = orig.rel_phdrs()
    original = relpack.decode_type0(orig.rel_table(ri))
    norm = lambda e: (e[0], e[1], relpack.R_ARM_ABS32 if e[2] == relpack.R_ARM_TARGET1 else e[2], e[3], e[4])
    want = collections.Counter(norm(e) for e in original)
    resolved = []
    (pi,) = packed.rel_phdrs()
    table = packed.rel_table(pi)
    work = {s: packed.image(s) for s in loads}
    apply_table(table, work, Layout(loads, {s: v[0] for s, v in loads.items()}), model, resolved)
    got = collections.Counter(norm(e) for e in resolved)
    fmt = relpack.format_counts(table)
    from_memory = sum(1 for _ in resolved) - sum(
        {0: 1, 1: 1, 2: 1, 3: 2}.get(f, 0) * n for f, n in fmt.items())
    extra = got - want
    if extra:
        errors.append(f"{sum(extra.values())} relocations not in the original, e.g. {list(extra)[:3]}")
    missing = want - got
    dropped = collections.Counter()
    for e, n in missing.items():
        seg, off, code, symseg, addend = e
        if code in (relpack.R_ARM_NONE, relpack.R_ARM_V4BX):
            dropped["NONE"] += n
            continue
        if code not in relpack.PCREL_CODES or symseg != seg:
            errors.append(f"dropped a relocation that isn't same-segment PC-relative: {e}")
            continue
        if not relpack._unchanged_at_link(e, link, images):
            errors.append(f"dropped a PC-relative relocation that changes its word: {e}")
            continue
        dropped[relpack.CODE_NAMES.get(code, code)] += n
    if len(errors) > 20:
        errors = errors[:20] + [f"... {len(errors) - 20} more"]
    return errors, dict(resolved=len(resolved), from_memory=from_memory, dropped=dict(dropped))


def relocated(velf, bases, model):
    loads = velf.loads()
    images = {s: velf.image(s) for s in loads}
    lay = Layout(loads, bases)
    for ri in velf.rel_phdrs():
        apply_table(velf.rel_table(ri), images, lay, model)
    return images


def check_images(orig, packed, lays, models, log):
    errors = []
    for name, bases in lays:
        for model in models:
            t0 = time.monotonic()
            a = relocated(orig, bases, model)
            b = relocated(packed, bases, model)
            same = True
            for s in a:
                if a[s] != b[s]:
                    same = False
                    diff = next(i for i in range(len(a[s])) if a[s][i] != b[s][i])
                    nd = sum(1 for i in range(0, len(a[s]), 4) if a[s][i:i + 4] != b[s][i:i + 4])
                    errors.append(f"{name}/{model}: segment {s} differs at {diff:#x} ({nd} words)")
            bs = " ".join(f"{s}@{v:#010x}" for s, v in sorted(bases.items()))
            log(f"  images {name:8} {model:6} {bs}: {'identical' if same else 'DIFFERENT'} "
                f"({time.monotonic() - t0:.1f} s)")
    return errors


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("original")
    ap.add_argument("packed")
    ap.add_argument("--layouts", type=int, default=3, help="random load layouts besides the link one (default 3)")
    ap.add_argument("--seed", type=int, default=None)
    ap.add_argument("--foreign", action="store_true", help="only compare the relocated images (psp2rela output)")
    a = ap.parse_args(argv)
    seed = a.seed if a.seed is not None else random.randrange(1 << 30)
    log = lambda m: print(m, flush=True)
    orig = Velf(Path(a.original).read_bytes())
    packed = Velf(Path(a.packed).read_bytes())
    errors = []
    try:
        if not a.foreign:
            errs = check_structure(orig, packed)
            log(f"structure: {'ok' if not errs else 'FAILED'}")
            errors += errs
            for model in MODELS:
                errs, fig = check_relocations(orig, packed, model)
                log(f"relocations ({model}): {fig['resolved']} made, {fig['from_memory']} with the addend from "
                    f"memory, dropped {fig['dropped']}: {'ok' if not errs else 'FAILED'}")
                errors += [f"{model}: {e}" for e in errs]
        log(f"images (seed {seed}):")
        errors += check_images(orig, packed, layouts(orig, a.layouts, seed), MODELS, log)
    except RelpackError as e:
        errors.append(f"loader error: {e}")
    for e in errors:
        log(f"ERROR {e}")
    log("verify: PASS" if not errors else f"verify: FAIL ({len(errors)} errors)")
    return 0 if not errors else 1


if __name__ == "__main__":
    sys.exit(main())
