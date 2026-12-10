"""Tests of tools/state_diff.py on small state files written here (the format in docs/run-harness.md, "State hash").

    python -I tests/player/state_diff_test.py <radical checkout>
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..", ".."))
TOOL = os.path.join(ROOT, "tools", "state_diff.py")
failed = 0


def run(a, b):
    p = subprocess.run([sys.executable, "-I", TOOL, a, b], capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


def expect(ok, what, out=""):
    global failed
    if not ok:
        failed += 1
        print(f"FAILED: {what}\n{out}")


GLOBALS = "DETAIL f={f} s=- globals id=0 sub=0 frame_count={f} time=0.5 fixed_time=0.5 rng0=1 rng1=2 rng2=3 rng3=4 path="
GO = "DETAIL f={f} s=- go id={id} sub=0 px={px} py=2 pz=0 rx=0 ry=0 rz=0 rw=1 sx=1 sy=1 sz=1 path={path}"


def state(frames, hashes, detail=None, fixed=False):
    lines = []
    for f, h in zip(frames, hashes):
        if fixed:
            lines.append(f"FIXED f={f} s=0 h={h} n=3")
        lines.append(f"STATE f={f} h={h} n=3")
        if detail and f in detail:
            lines.append(GLOBALS.format(f=f))
            for oid, px, path in detail[f]:
                lines.append(GO.format(f=f, id=oid, px=px, path=path))
    return "\n".join(lines) + "\n"


with tempfile.TemporaryDirectory() as tmp:
    def write(name, text):
        p = os.path.join(tmp, name)
        with open(p, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        return p

    same = ["00000000000000aa", "00000000000000bb", "00000000000000cc"]
    a = write("a.tsv", state([0, 1, 2], same))
    b = write("b.tsv", state([0, 1, 2], same))
    rc, out = run(a, b)
    expect(rc == 0 and "identical: 3 records" in out, "identical runs exit 0", out)

    c = write("c.tsv", state([0, 1, 2], ["00000000000000aa", "00000000000000bf", "00000000000000cf"]))
    rc, out = run(a, c)
    expect(rc == 1 and "first difference: frame 1:" in out, "first differing frame", out)
    expect("RADICAL_STATE_HASH_DETAIL=1" in out, "asks for a dump of that frame", out)

    # Dumps on frame 1: the first differing object (in id order) and its field.
    det_a = {1: [(5, "1", "Root/Player Body"), (9, "3", "Root/Boss")]}
    det_b = {1: [(5, "1", "Root/Player Body"), (9, "3.00000024", "Root/Boss")]}
    da = write("da.tsv", state([0, 1, 2], same, det_a))
    db = write("db.tsv", state([0, 1, 2], ["00000000000000aa", "00000000000000b1", "00000000000000c1"], det_b))
    rc, out = run(da, db)
    expect(rc == 1 and "go id=9 'Root/Boss'" in out and "px: A 3  B 3.00000024" in out,
           "names the first differing object, its path with spaces and field", out)
    expect("1 of 3 objects differ" in out, "counts the differing objects", out)

    # Time differs (a globals difference): the first differing game object is named too.
    gb = write("gb.tsv", state([0, 1, 2], ["00000000000000aa", "00000000000000b4", "00000000000000c4"], det_b)
               .replace("time=0.5 fixed_time", "time=0.49 fixed_time"))
    rc, out = run(da, gb)
    expect(rc == 1 and "first differing object: globals id=0" in out and "time: A 0.5  B 0.49" in out
           and "first differing game object: go id=9 'Root/Boss'" in out and "2 of 3 objects differ" in out,
           "globals first, then the first game object", out)

    # An object only one run has.
    det_c = {1: [(5, "1", "Root/Player Body")]}
    dc = write("dc.tsv", state([0, 1, 2], ["00000000000000aa", "00000000000000b2", "00000000000000c2"], det_c))
    rc, out = run(da, dc)
    expect(rc == 1 and "go id=9 'Root/Boss' only in A" in out, "an object missing in B", out)

    # A dump only on a later frame than the first difference is still used.
    det_late_a = {2: [(5, "1", "P")]}
    det_late_b = {2: [(5, "7", "P")]}
    la = write("la.tsv", state([0, 1, 2], same, det_late_a))
    lb = write("lb.tsv", state([0, 1, 2], ["00000000000000aa", "00000000000000b3", "00000000000000c3"], det_late_b))
    rc, out = run(la, lb)
    expect(rc == 1 and "first dumped record that differs is frame 2" in out and "px: A 1  B 7" in out,
           "falls back to a later dump", out)

    # One run stops early.
    short = write("short.tsv", state([0, 1], same[:2]))
    rc, out = run(a, short)
    expect(rc == 1 and "B ends there" in out, "B shorter", out)
    rc, out = run(short, a)
    expect(rc == 1 and "A ends there" in out, "A shorter", out)

    # FixedUpdate records: a differing step is named.
    fa = write("fa.tsv", state([0, 1], same[:2], fixed=True))
    fb = write("fb.tsv", state([0, 1], same[:2], fixed=True).replace("FIXED f=1 s=0 h=00000000000000bb", "FIXED f=1 s=0 h=0000000000000011"))
    rc, out = run(fa, fb)
    expect(rc == 1 and "frame 1 FixedUpdate step 0" in out, "names the FixedUpdate step", out)

    # A run folder works as well as the file (<work>/run/state.tsv).
    os.makedirs(os.path.join(tmp, "work1", "run"))
    write(os.path.join("work1", "run", "state.tsv"), state([0, 1, 2], same))
    rc, out = run(os.path.join(tmp, "work1"), a)
    expect(rc == 0, "a --work folder as input", out)

    empty = write("empty.tsv", "")
    rc, out = run(empty, a)
    expect(rc == 2, "no STATE lines is bad input", out)

print("state_diff: " + ("all passed" if not failed else f"{failed} failed"))
sys.exit(1 if failed else 0)
