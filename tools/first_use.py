"""First-use lists (runtime/player/first_use.h): made from RADICAL_FIRST_USE_TRACE traces of a port's routes.

    python -I tools/first_use.py make <trace.tsv>... -o <list.txt> [--phases load,run]
    python -I tools/first_use.py audit <trace.tsv>... [--min-ms 5] [--phases run] [--scene NAME]
    python -I tools/first_use.py lazy <trace.tsv>... [--after FRAME] [--scene NAME] [--fail]

make: merges the traces into the list a port ships (as <data>/radical-first-use.txt, or wherever RADICAL_FIRST_USE
points). Per scene, every object and texture the routes loaded after the scene's own objects were in (the phases:
"load" is the rest of the scene's load, Awake/OnEnable and prewarm; "run" is the game's frames after it), once, in
the order of first use: the earliest frame any trace used it in, then that trace's order. An object any trace loaded
at the top level (depth 0) is a root. A root of a class whose load runs no managed code (PRELOADABLE: textures,
sprites, materials, meshes, clips, ...) is L, which the engine loads during the scene's load; any other root (a
prefab's GameObject, a MonoBehaviour, a ScriptableObject, or one a trace saw bring a ScriptableObject in) is S: its
bytes are read ahead and the game loads it at the usual moment. Objects every trace loaded during the scene's own
load aren't listed (the load loads them itself); textures are, flagged P (their texels are read ahead while the load
decodes others). Each line carries the class and serialized size the routes saw, which the engine checks before it
uses the line. Audio banks the routes first opened on a game frame ("bank": an FMOD bank's header table, named by its
path under StreamingAssets) are listed too, and the engine opens them during the scene's load. Scene files' own
objects are never in a trace. The output is the same for the same traces. make
refuses traces that load objects but read no texels (a renderer that never uploads textures, such as the null device:
the list would have no texture lines) unless --allow-no-textures.

audit: the top-level first-use loads of at least --min-ms ms (default 5), with the time spent reading files, per
scene: what a scene's first uses cost on the machine the trace was made on (a console's trace for the Vita).
"""
import argparse
import sys
from pathlib import Path

COLS = ["seq", "frame", "phase", "scene", "depth", "kind", "file", "path_id", "class", "size", "ms", "io_ms", "name"]

# Classes whose load runs no managed code and reaches no object that does (runtime/player/first_use.cpp
# preloadable_class): only roots of these are loaded ahead (L). Any other root (a prefab's GameObject, a MonoBehaviour,
# a ScriptableObject) can run constructors, field initializers, OnAfterDeserialize or OnEnable, which may see the game's
# state of another moment: read ahead only (S).
PRELOADABLE = {21: "Material", 28: "Texture2D", 43: "Mesh", 48: "Shader", 49: "TextAsset", 62: "PhysicsMaterial2D",
               74: "AnimationClip", 89: "Cubemap", 91: "AnimatorController", 115: "MonoScript", 117: "Texture3D",
               213: "Sprite", 221: "AnimatorOverrideController"}


def read_trace(path):
    rows = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            parts = line.rstrip("\n").split("\t")
            if len(parts) < len(COLS) - 1:
                continue
            parts += [""] * (len(COLS) - len(parts))
            r = dict(zip(COLS, parts[: len(COLS)]))
            try:
                r["seq"] = int(r["seq"])
                r["frame"] = int(r["frame"])
                r["depth"] = int(r["depth"])
                r["path_id"] = int(r["path_id"])
                r["class"] = int(r["class"])
                r["size"] = int(r["size"])
                r["ms"] = float(r["ms"])
                r["io_ms"] = float(r["io_ms"])
            except ValueError:
                continue
            rows.append(r)
    rows.sort(key=lambda r: r["seq"])
    return rows


def runs_game_code(rows):
    """For each depth-0 row's seq: whether its load, or a load nested in it, was a ScriptableObject's ("so"). Kept for
    the record; what decides L is the root's class (PRELOADABLE), since a load nests only what wasn't loaded yet."""
    out = {}
    root = None
    for r in rows:  # by seq: a root's nested loads begin after it and before the next root
        if r["depth"] == 0:
            root = r["seq"]
            out.setdefault(root, False)
        if root is not None and r["kind"] == "so":
            out[root] = True
    return out


def row_kind(r):
    """The list's kind for a trace row: tex (texels read), var (a shader variant), bank (an audio bank's first open),
    obj (any object); None for rows the list doesn't carry ("io": a read no load accounts for)."""
    k = r["kind"]
    if k in ("tex", "var", "bank"):
        return k
    if k in ("obj", "so"):
        return "obj"
    return None


def make(traces, phases):
    # scene -> key -> [order, root, game code, class, name, in load, size]
    scenes = {}
    for ti, path in enumerate(traces):
        rows = read_trace(path)
        code = runs_game_code(rows)
        for rank, r in enumerate(rows):
            if r["phase"] not in phases or not r["scene"]:
                continue
            kind = row_kind(r)
            if kind is None:
                continue
            # A variant is the shader object's, one per pass, stage and keywords (the size and name columns).
            key = (kind, r["file"], r["path_id"]) + ((r["size"], r["name"]) if kind == "var" else ())
            entry = scenes.setdefault(r["scene"], {}).get(key)
            order = (r["frame"], ti, rank)
            root = r["depth"] == 0 or kind in ("var", "bank")
            game_code = root and code.get(r["seq"], False)
            in_load = r["phase"] == "load"
            if entry is None:
                scenes[r["scene"]][key] = [order, root, game_code, r["class"], r["name"], in_load, r["size"]]
            else:
                entry[0] = min(entry[0], order)
                entry[1] = entry[1] or root
                entry[2] = entry[2] or game_code
                entry[5] = entry[5] and in_load
    out = []
    for scene in sorted(scenes):
        items = sorted(scenes[scene].items(), key=lambda kv: kv[1][0])
        for (kind, file, path_id, *_), (order, root, game_code, cls, name, in_load, size) in items:
            # Only a root of a class that runs no managed code is loaded ahead; any other root's bytes are read ahead.
            # A bank runs no game code when opened: always opened ahead.
            flags = ("L" if (cls in PRELOADABLE or kind == "bank") and not game_code else "S") if root else "-"
            # First loaded during the scene's own load on every route: that load loads it itself. Such an object
            # isn't listed; such a texture is (P), its texels read ahead while the load decodes others.
            if in_load:
                if kind != "tex":  # an object, variant or bank the load itself loads, warms or opens
                    continue
                flags += "P"
            out.append((scene, kind, file, path_id, flags, cls, size, name))
    return out


def traces_without_textures(traces):
    """The traces that load objects but read no texture's texels: made where textures are never uploaded (the null
    renderer, a device-less Linux or Colab run). A list made from them has no texture lines, so every texture a scene
    first draws in play is read and decoded on a visible frame."""
    out = []
    for path in traces:
        rows = read_trace(path)
        if rows and not any(r["kind"] == "tex" for r in rows):
            out.append(path)
    return out


def cmd_make(a):
    phases = set(a.phases.split(","))
    bare = traces_without_textures(a.traces)
    if bare and not a.allow_no_textures:
        sys.exit("first_use.py make: no texture reads in " + ", ".join(map(str, bare)) + ": these traces were made "
                 "where textures are never uploaded (the null renderer?), so the list would leave every texture's first "
                 "read to the game. Trace on a device that draws, or pass --allow-no-textures")
    rows = make(a.traces, phases)
    lines = ["# radical first-use v1",
             "# scene\tkind\tfile\tpath_id\tflags (L: load ahead, S: read ahead only; P: in the scene's own load)\tclass\t"
             "size\tname (the engine checks class and size; the name is for reading)",
             "# made by tools/first_use.py from: " + ", ".join("/".join(Path(t).parts[-2:]) for t in a.traces)]
    for scene, kind, file, path_id, flags, cls, size, name in rows:
        # A variant's name is its stage and keywords, which the engine reads whole; others' are for reading.
        name = name.replace("\t", " ") if kind == "var" else name.replace("\t", " ")[:80]
        lines.append(f"{scene}\t{kind}\t{file}\t{path_id}\t{flags}\t{cls}\t{size}\t{name}")
    Path(a.output).write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    per = {}
    for r in rows:
        per[r[0]] = per.get(r[0], 0) + 1
    print(f"{a.output}: {len(rows)} entries, " + ", ".join(f"{s} {n}" for s, n in sorted(per.items())))


def cmd_audit(a):
    phases = set(a.phases.split(","))
    for path in a.traces:
        rows = [r for r in read_trace(path) if r["phase"] in phases and r["depth"] == 0 and r["ms"] >= a.min_ms
                and (not a.scene or r["scene"] == a.scene)]
        print(f"== {path}: {len(rows)} top-level first-use loads >= {a.min_ms:g} ms")
        for r in sorted(rows, key=lambda r: (r["scene"], r["frame"], r["seq"])):
            print(f"{r['scene']:<22} f{r['frame']:<6} {r['phase']:<5} {r['kind']} {r['ms']:8.1f} ms "
                  f"(io {r['io_ms']:7.1f}) {r['file']}:{r['path_id']} class {r['class']} {r['name'][:60]}")


def lazy_reads(rows, after=0):
    """The game's frames' storage reads (phase run, past frame `after`): top-level loads and texel reads that read
    files, shader variants made (each may read its shader's program blob), audio banks opened (their header tables),
    and reads no load accounts for (io)."""
    out = []
    for r in rows:
        if r["phase"] != "run" or r["frame"] <= after:
            continue
        if r["kind"] in ("io", "var", "bank") or (r["depth"] == 0 and r["io_ms"] > 0):
            out.append(r)
    return out


def cmd_lazy(a):
    total = 0
    for path in a.traces:
        rows = read_trace(path)
        found = [r for r in lazy_reads(rows, a.after) if not a.scene or r["scene"] == a.scene]
        total += len(found)
        per = {}
        for r in found:
            per.setdefault(r["scene"], []).append(r)
        print(f"== {path}: {len(found)} lazy reads in the game's frames"
              + (" (" + ", ".join(f"{s} {len(v)}" for s, v in sorted(per.items())) + ")" if per else ""))
        for r in found:
            print(f"{r['scene']:<22} f{r['frame']:<6} {r['kind']:<4} {r['ms']:8.2f} ms (io {r['io_ms']:7.2f}) "
                  f"{r['file']}:{r['path_id']} {r['size']} {r['name'][:70]}")
    return 1 if a.fail and total else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    m = sub.add_parser("make")
    m.add_argument("traces", nargs="+")
    m.add_argument("-o", "--output", required=True)
    m.add_argument("--phases", default="load,run")
    m.add_argument("--allow-no-textures", action="store_true",
                   help="make the list even from traces that read no texels (it will list no textures)")
    m.set_defaults(fn=cmd_make)
    u = sub.add_parser("audit")
    u.add_argument("traces", nargs="+")
    u.add_argument("--min-ms", type=float, default=5.0)
    u.add_argument("--phases", default="load,run")
    u.add_argument("--scene")
    u.set_defaults(fn=cmd_audit)
    z = sub.add_parser("lazy", help="the storage reads in the game's frames (phase run): loads and texel reads that "
                                    "read files, shader variants made, audio banks opened, and reads no load "
                                    "accounts for")
    z.add_argument("traces", nargs="+")
    z.add_argument("--after", type=int, default=0, help="only frames after this one")
    z.add_argument("--scene")
    z.add_argument("--fail", action="store_true", help="exit 1 when there is any")
    z.set_defaults(fn=cmd_lazy)
    a = ap.parse_args()
    return a.fn(a)


if __name__ == "__main__":
    sys.exit(main())
