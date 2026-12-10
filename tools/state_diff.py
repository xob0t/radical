"""Compares two runs' state hashes (RADICAL_STATE_HASH, docs/run-harness.md "State hash") and says where they part.

    python -I tools/state_diff.py A B [--fields N]

A and B are state.tsv files, or a run's --work folder or its run/ folder (state.tsv inside). Prints the first frame
(or FixedUpdate step) whose hash differs, or where one run stops. When both runs dumped that record's values
(RADICAL_STATE_HASH_DETAIL=<frame>), it also prints the first differing object (in the hash's order: globals, then
GameObjects, Rigidbody2Ds and Animators by instance id), its path and the fields that differ; otherwise it says which
frame to dump. If the first differing record has no dump but a later one does, that one is compared instead.

Exit 0 when the runs match record for record, 1 when they differ, 2 on bad input.
"""
import argparse
import os
import sys


def state_file(arg):
    if os.path.isdir(arg):
        for cand in (os.path.join(arg, "state.tsv"), os.path.join(arg, "run", "state.tsv")):
            if os.path.isfile(cand):
                return cand
        sys.exit(f"state_diff: {arg}: no state.tsv in it or in its run/ folder")
    if not os.path.isfile(arg):
        sys.exit(f"state_diff: {arg}: no such file")
    return arg


def fields(tokens):
    out = {}
    for t in tokens:
        k, sep, v = t.partition("=")
        if sep:
            out[k] = v
    return out


def parse(path):
    """Returns (records, details): records is a list of (key, hash, n) in file order, key = (frame, step) with
    step -1 for a STATE line; details maps key to a list of (entry key, values, path)."""
    records, details = [], {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for lineno, line in enumerate(f, 1):
            line = line.rstrip("\r\n")
            if not line:
                continue
            kind, _, rest = line.partition(" ")
            if kind in ("STATE", "FIXED"):
                d = fields(rest.split(" "))
                try:
                    key = (int(d["f"]), int(d.get("s", "-1")) if kind == "FIXED" else -1)
                    records.append((key, d["h"], int(d["n"])))
                except (KeyError, ValueError):
                    sys.exit(f"state_diff: {path}:{lineno}: bad {kind} line: {line}")
            elif kind == "DETAIL":
                head, sep, p = rest.partition(" path=")
                if not sep:
                    sys.exit(f"state_diff: {path}:{lineno}: DETAIL line without path=: {line}")
                toks = head.split(" ")
                d = fields(toks)
                try:
                    key = (int(d["f"]), -1 if d["s"] == "-" else int(d["s"]))
                    # toks: f=, s=, <kind>, id=, sub=, values...
                    ekey = (toks[2], int(d["id"]), int(d["sub"]))
                except (KeyError, ValueError, IndexError):
                    sys.exit(f"state_diff: {path}:{lineno}: bad DETAIL line: {line}")
                values = [(t.partition("=")[0], t.partition("=")[2]) for t in toks[5:]]
                details.setdefault(key, []).append((ekey, values, p))
            # other lines (none today) are ignored, so the format can grow
    return records, details


def describe(key):
    frame, step = key
    return f"frame {frame}" if step < 0 else f"frame {frame} FixedUpdate step {step}"


def entry_name(ekey, p):
    kind, oid, sub = ekey
    name = f"{kind} id={oid}"
    if kind == "anim":
        name += f" layer={sub}"
    return name + (f" '{p}'" if p else "")


def print_entry(label, k, ea, eb, max_fields):
    if ea is None:
        print(f"  {label}: {entry_name(k, eb[2])} only in B")
        return
    if eb is None:
        print(f"  {label}: {entry_name(k, ea[2])} only in A")
        return
    print(f"  {label}: {entry_name(k, ea[2] or eb[2])}")
    if ea[2] != eb[2]:
        print(f"    path A '{ea[2]}', B '{eb[2]}'")
    vb = dict(eb[1])
    shown = 0
    for name, v in ea[1]:
        if vb.get(name) != v:
            if shown < max_fields:
                print(f"    {name}: A {v}  B {vb.get(name, '(none)')}")
            shown += 1
    if shown > max_fields:
        print(f"    ... {shown - max_fields} more fields differ")


def compare_details(da, db, max_fields):
    """Prints the first entry that differs (and, when that is the globals, the first object too); returns True if
    one did."""
    a = {e[0]: e for e in da}
    b = {e[0]: e for e in db}
    order = {"globals": 0, "go": 1, "rb2d": 2, "anim": 3}
    keys = sorted(set(a) | set(b), key=lambda k: (order.get(k[0], 9), k[1], k[2]))
    differing = [k for k in keys if a.get(k) is None or b.get(k) is None or a[k][1] != b[k][1]]
    if not differing:
        return False
    k = differing[0]
    print_entry("first differing object", k, a.get(k), b.get(k), max_fields)
    if k[0] == "globals" and len(differing) > 1:
        # Time or Random differ: say which game object they moved first, too.
        k = differing[1]
        print_entry("first differing game object", k, a.get(k), b.get(k), max_fields)
    print(f"  {len(differing)} of {len(keys)} objects differ in this record")
    return True


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--fields", type=int, default=12, help="most fields to print for the differing object")
    args = ap.parse_args(argv)
    pa, pb = state_file(args.a), state_file(args.b)
    ra, da = parse(pa)
    rb, db = parse(pb)
    if not ra or not rb:
        print(f"state_diff: {'A' if not ra else 'B'} has no STATE lines (was RADICAL_STATE_HASH set?)")
        return 2
    hb = {k: (h, n) for k, h, n in rb}
    first = None
    for i, (k, h, n) in enumerate(ra):
        other = hb.get(k)
        if other is None:
            if i >= len(rb):  # every record before matched: B stopped early
                print(f"runs match up to {describe(rb[-1][0])}; B ends there, A goes on to {describe(ra[-1][0])}")
                return 1
            first = (k, h, n, None)
            break
        if other != (h, n):
            first = (k, h, n, other)
            break
    if first is None:
        if len(rb) > len(ra):
            print(f"runs match up to {describe(ra[-1][0])}; A ends there, B goes on to {describe(rb[-1][0])}")
            return 1
        print(f"identical: {len(ra)} records, {describe(ra[0][0])} to {describe(ra[-1][0])}")
        return 0
    k, h, n, other = first
    if other is None:
        print(f"first difference: {describe(k)} is in A but not in B (a different number of FixedUpdate steps)")
    else:
        print(f"first difference: {describe(k)}: A h={h} n={n}, B h={other[0]} n={other[1]}")
    if k in da and k in db:
        if not compare_details(da[k], db[k], args.fields):
            print("  the dumps match: the hashes differ in what they cover but the dumps don't (a format change?)")
        return 1
    # The first differing record has no dump on both sides: compare the first later one that does.
    later = sorted(kk for kk in set(da) & set(db) if kk > k)
    for kk in later:
        if da[kk] != db[kk]:
            print(f"  no values dumped for {describe(k)}; the first dumped record that differs is {describe(kk)}:")
            compare_details(da[kk], db[kk], args.fields)
            break
    print(f"  to see the objects: run both again with RADICAL_STATE_HASH_DETAIL={k[0]}")
    return 1


if __name__ == "__main__":
    sys.exit(main())
