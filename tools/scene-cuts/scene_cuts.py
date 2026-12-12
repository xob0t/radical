"""Scene cuts: a game's level files without the inactive subtrees nothing can ever activate or read
(docs/scene-cuts.md).

Every object of a scene costs load time and memory from its load to its unload, active or not, and scenes often
carry inactive copies, prototypes and leftovers no code, clip or event can reach. This proves, ahead of time, which
inactive subtrees are dead and writes the level files without them. The engine loads the smaller files as they are.

An inactive GameObject R and everything under it is dead when all of these hold:

- references: no object outside the subtree references R or anything under it. Every object of the scene but the
  hierarchy's own links is searched for local PPtrs (file id 0 and the path id of an object of the scene) at every
  4-byte-aligned offset: a script's fields have no type tree in a player build, and Unity's serialization aligns every
  PPtr to 4 bytes. Any match counts, so a false match only keeps more. R's entry in its parent's m_Children is the only
  reference that doesn't count. That covers script fields, UnityEvent targets (SetActive calls included), timeline
  bindings and exposed references, sub-emitters, joints, the scene's settings objects;
- clips: no Animator, legacy Animation or timeline that can play on an ancestor A of R has a clip binding m_IsActive
  on R's path from A (the binding's CRC32 path). An Animator's clips are every clip its controller (or override
  controller) reaches, a legacy Animation's every clip it holds, and a director's timeline's clips count for every
  Animator the director references. An Animator a script can give another controller (the rules' animator_swappers),
  and every ancestor when the game's code adds Animators at run time (adds_animators), gets every clip of the game;
- names: no sibling of R has R's name, so no lookup by name or path (Transform.Find, an Animator's binding by path)
  resolves differently without R;
- the port's review of the game's code (the rules): no hierarchy walker (a class whose code reaches inactive
  children: GetChild, Transform.Find, childCount, a foreach over a Transform, GetComponent(s)InChildren with
  includeInactive) sits on R or an ancestor (self_walkers), or sits there or references one of them, directly or
  through up to n references (ref_walkers: {class: n}); no sibling-index user is a sibling of R (sibling_index); no
  class whose loading has effects beyond itself is under R (keep_classes); R isn't one of keep_paths or under one.

The first three are proofs from the data. The rules are the port's, since only the game's code knows them, and the
IL scan (Walkers.cs, built and run by `scan`) lists every call site they must cover: `check` fails when a site's
class isn't classified, so a game update can't add a walker unnoticed.

The scene's other objects keep their path ids, so nothing outside the level files changes.

    python -I -B tools/scene-cuts/scene_cuts.py scan --csc <csc.exe> --cecil <Mono.Cecil.dll> --out walkers.tsv <dll>...
    python -I -B tools/scene-cuts/scene_cuts.py check <rules.json> <walkers.tsv>
    python -I -B tools/scene-cuts/scene_cuts.py report <Game_Data> --rules <rules.json> [--scenes level23,...]
    python -I -B tools/scene-cuts/scene_cuts.py write <Game_Data> --rules <rules.json> --out <dir> [--scenes ...]

`write` puts each cut level file in <out>/files/<name> and writes <out>/scene-cuts.json: per file the game file's size
and SHA-256, the cut copy's, the objects before and after, and the cut subtrees' paths. Each written file is read back
and checked (verify). Serialized file format 22 (Unity 2022 and later) only.
"""

import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import zlib
from collections import Counter, defaultdict
from pathlib import Path

FORMAT = 1
GAME_OBJECT, TRANSFORM, RECT_TRANSFORM, MONO_BEHAVIOUR, MONO_SCRIPT = 1, 4, 224, 114, 115
ANIMATION_CLIP, ANIMATOR, ANIMATION, DIRECTOR = 74, 95, 111, 320
CONTROLLER, OVERRIDE_CONTROLLER = 91, 221
TRANSFORMS = (TRANSFORM, RECT_TRANSFORM)
# What a clip set is followed through: controllers, override controllers, and MonoBehaviours (timelines, their tracks
# and playable assets are MonoBehaviour assets).
CLIP_GRAPH = (CONTROLLER, OVERRIDE_CONTROLLER, MONO_BEHAVIOUR)
ACTIVE_ATTR = zlib.crc32(b"m_IsActive")
# A GenericBinding on a GameObject's m_IsActive: path (u32), attribute, script PPtr (null), typeID 1 (GameObject).
ACTIVE_BINDING = re.compile(re.escape(struct.pack("<I", ACTIVE_ATTR) + b"\0" * 12 + struct.pack("<i", GAME_OBJECT)))
# Transform and RectTransform: m_GameObject (12), m_LocalRotation (16), m_LocalPosition (12), m_LocalScale (12),
# m_Children (i32 count, 12 bytes each), m_Father (12).
CHILDREN_AT = 52
HEADER = 48  # format 22's header
RECORD = struct.Struct("<qQIi")  # format 22's object record: path id, start, size, type index
CLASS_NAMES = {1: "GameObject", 4: "Transform", 224: "RectTransform", 114: "MonoBehaviour", 212: "SpriteRenderer",
               222: "CanvasRenderer", 223: "Canvas", 198: "ParticleSystem", 199: "ParticleSystemRenderer",
               95: "Animator", 58: "CircleCollider2D", 61: "BoxCollider2D", 60: "PolygonCollider2D",
               50: "Rigidbody2D", 82: "AudioSource", 96: "TrailRenderer", 120: "LineRenderer", 331: "SpriteMask"}
RULE_KEYS = {"format", "comment", "adds_animators", "animator_swappers", "self_walkers", "ref_walkers",
             "sibling_index", "keep_classes", "keep_paths", "reviewed"}
SCAN_KINDS = ("walk", "sibling", "global", "animation", "load")


class CutError(Exception):
    pass


def _unitypy():
    import UnityPy

    return UnityPy


def _one_file(env_or_path):
    env = _unitypy().load(env_or_path if isinstance(env_or_path, (bytes, bytearray)) else str(env_or_path))
    files = list(env.files.values())
    if len(files) != 1 or not hasattr(files[0], "objects"):
        raise CutError(f"{env_or_path if not isinstance(env_or_path, (bytes, bytearray)) else '<bytes>'}: "
                       "not one serialized file")
    return files[0]


def pptrs(raw, start, ids_by_file):
    """(file id, path id) of every 4-aligned PPtr in raw[start:] whose target exists: ids_by_file[file id] is the
    sorted numpy array of that file's path ids."""
    import numpy as np

    body = raw[start:start + (len(raw) - start) // 4 * 4]
    if len(body) < 12:
        return set()
    a = np.frombuffer(body, dtype="<i4")
    fids = a[:-2]
    lo = a[1:-1].astype(np.int64) & 0xFFFFFFFF
    hi = a[2:].astype(np.int64)
    pids = lo | (hi << 32)
    out = set()
    for fid, ids in ids_by_file.items():
        at = np.nonzero(fids == fid)[0]
        if not len(at):
            continue
        cand = pids[at]
        for p in cand[np.isin(cand, ids)]:
            out.add((fid, int(p)))
    return out


class DataFiles:
    """The game's serialized files, opened on first use: class ids, raw bytes, externals."""

    def __init__(self, data_dir):
        self.data_dir = Path(data_dir)
        self.files = {}
        self.ids = {}
        self.clip_hashes = {}
        self.closure_cache = {}
        self.scripts = {}

    def path_of(self, name):
        name = name.replace("\\", "/")
        if name.lower().startswith("library/"):
            name = "Resources/" + name.split("/", 1)[1]
        p = self.data_dir / name
        if not p.is_file():
            p = self.data_dir / Path(name).name
        return p

    def file(self, name):
        key = Path(name).name if not name.lower().startswith(("library/", "resources/")) else name
        if key not in self.files:
            p = self.path_of(name)
            self.files[key] = _one_file(p) if p.is_file() else None
        return self.files[key]

    def externals(self, name):
        sf = self.file(name)
        return [e.path for e in sf.externals] if sf is not None else []

    def ids_by_file(self, name):
        """{file id: sorted path ids} for the files a PPtr in `name` can name (0: itself)."""
        import numpy as np

        if name not in self.ids:
            out = {}
            for fid, ext in enumerate([name] + self.externals(name)):
                sf = self.file(ext)
                if sf is not None:
                    a = np.fromiter(sf.objects.keys(), dtype=np.int64)
                    a.sort()
                    out[fid] = a
            self.ids[name] = out
        return self.ids[name]

    def resolve(self, name, fid):
        return name if fid == 0 else self.externals(name)[fid - 1]

    def script_name(self, from_file, fid, pid):
        """The class ("Namespace.Class") of the MonoScript a PPtr in from_file names."""
        if fid <= 0:
            return None
        target = self.resolve(from_file, fid)
        key = (Path(target).name, pid)
        if key not in self.scripts:
            sf = self.file(target)
            o = sf.objects.get(pid) if sf is not None else None
            if o is None or o.class_id != MONO_SCRIPT:
                self.scripts[key] = None
            else:
                t = o.read_typetree()
                ns = t.get("m_Namespace") or ""
                self.scripts[key] = (ns + "." if ns else "") + t["m_ClassName"]
        return self.scripts[key]

    def active_hashes_of_clip(self, name, pid):
        key = (Path(name).name, pid)
        if key not in self.clip_hashes:
            raw = bytes(self.file(name).objects[pid].get_raw_data())
            self.clip_hashes[key] = frozenset(
                struct.unpack_from("<I", raw, m.start() - 4)[0] for m in ACTIVE_BINDING.finditer(raw) if m.start() >= 4)
        return self.clip_hashes[key]

    def clip_closure(self, name, raw, start):
        """The m_IsActive path hashes of every clip the object (its bytes `raw`, in file `name`) reaches through
        controllers, override controllers and MonoBehaviour assets (timelines), in any file but a level."""
        out = set()
        seen = set()
        stack = [(name, fid, pid) for fid, pid in pptrs(raw, start, self.ids_by_file(name))]
        while stack:
            frm, fid, pid = stack.pop()
            target = self.resolve(frm, fid)
            tkey = (Path(target).name, pid)
            if tkey in seen or Path(target).name.startswith("level"):
                continue
            seen.add(tkey)
            if tkey in self.closure_cache:
                out |= self.closure_cache[tkey]
                continue
            sf = self.file(target)
            o = sf.objects.get(pid) if sf is not None else None
            if o is None:
                continue
            if o.class_id == ANIMATION_CLIP:
                out |= self.active_hashes_of_clip(target, pid)
            elif o.class_id in CLIP_GRAPH:
                body = bytes(o.get_raw_data())
                for f2, p2 in pptrs(body, 0, self.ids_by_file(target)):
                    stack.append((target, f2, p2))
        return out

    def all_active_hashes(self):
        """Every m_IsActive path hash of every clip in the game's serialized files (the bytes searched whole, so a
        clip anywhere counts)."""
        if "*" not in self.clip_hashes:
            out = set()
            for p in serialized_files(self.data_dir):
                data = p.read_bytes()
                for m in ACTIVE_BINDING.finditer(data):
                    if m.start() >= 4:
                        out.add(struct.unpack_from("<I", data, m.start() - 4)[0])
            for p in self.data_dir.rglob("*"):
                if p.is_file() and p.suffix in (".bundle", ".unity3d", ".ab"):
                    raise CutError(f"{p}: asset bundles aren't searched for clips")
            self.clip_hashes["*"] = frozenset(out)
        return self.clip_hashes["*"]


def serialized_files(data_dir):
    """The data folder's serialized files (levels, shared assets, resources, the game managers)."""
    out = []
    for p in sorted(Path(data_dir).iterdir()):
        if not p.is_file() or p.suffix in (".resS", ".resource", ".json", ".info", ".config", ".txt"):
            continue
        if p.name.startswith(("level", "sharedassets", "resources.assets")) or p.name in (
                "globalgamemanagers", "globalgamemanagers.assets"):
            out.append(p)
    res = Path(data_dir) / "Resources"
    if res.is_dir():
        out.extend(sorted(x for x in res.iterdir() if x.is_file() and not x.suffix))
    return out


class Level:
    """A scene file: its objects' bytes, the hierarchy, each component's GameObject and each object's local
    references."""

    def __init__(self, path, data=None):
        import numpy as np

        self.file = Path(path)
        self.data = self.file.read_bytes() if data is None else data
        sf = self.sf = _one_file(self.data)
        self.version = sf.header.version
        self.externals = [e.path for e in sf.externals]
        self.objs = sf.objects
        self.cls = {pid: o.class_id for pid, o in self.objs.items()}
        self.raw = {pid: bytes(o.get_raw_data()) for pid, o in self.objs.items()}
        self.prefab_parts = any(c == 1001 for c in self.cls.values()) or any(
            getattr(o, "is_stripped", False) for o in self.objs.values())
        self.name, self.active, self.components = {}, {}, {}
        self.owner = {}  # component -> its GameObject
        self.father, self.children, self.transform_of, self.go_of = {}, {}, {}, {}
        for pid, c in self.cls.items():
            if c == GAME_OBJECT:
                t = self.objs[pid].read_typetree()
                self.name[pid] = t["m_Name"]
                self.active[pid] = bool(t["m_IsActive"])
                comps = [x["component"]["m_PathID"] for x in t["m_Component"] if x["component"]["m_FileID"] == 0]
                self.components[pid] = comps
                for comp in comps:
                    self.owner[comp] = pid
            elif c in TRANSFORMS:
                raw = self.raw[pid]
                n = struct.unpack_from("<i", raw, CHILDREN_AT)[0]
                kids = [struct.unpack_from("<iq", raw, CHILDREN_AT + 4 + 12 * i) for i in range(n)]
                self.children[pid] = [k for f, k in kids if f == 0 and k]
                f, father = struct.unpack_from("<iq", raw, CHILDREN_AT + 4 + 12 * n)
                self.father[pid] = father if f == 0 else 0
        for go, comps in self.components.items():
            for comp in comps:
                if self.cls.get(comp) in TRANSFORMS:
                    self.transform_of[go] = comp
                    self.go_of[comp] = go
                    break
        ids = np.fromiter(self.cls.keys(), dtype=np.int64)
        ids.sort()
        self.refs = {}
        for pid, raw in self.raw.items():
            c = self.cls[pid]
            if c == GAME_OBJECT or c in TRANSFORMS:
                continue
            found = {p for _, p in pptrs(raw, 12 if pid in self.owner else 0, {0: ids})} - {pid}
            if found:
                self.refs[pid] = found
        self.incoming = defaultdict(set)  # target -> GameObjects (0: none) of the objects referencing it
        for pid, targets in self.refs.items():
            src = self.owner.get(pid, 0)
            for t in targets:
                self.incoming[t].add(src)
        self.script = {}

    def name_scripts(self, files):
        name = self.file.name
        for pid, c in self.cls.items():
            if c == MONO_BEHAVIOUR:
                f, p = struct.unpack_from("<iq", self.raw[pid], 16)  # m_Script after m_GameObject and m_Enabled
                self.script[pid] = files.script_name(name, f, p) if f > 0 else None

    def go_of_object(self, pid):
        return pid if self.cls.get(pid) == GAME_OBJECT else self.owner.get(pid)

    def parent_go(self, go):
        return self.go_of.get(self.father.get(self.transform_of.get(go), 0))

    def child_gos(self, go):
        return [self.go_of[t] for t in self.children.get(self.transform_of.get(go), ()) if t in self.go_of]

    def ancestors(self, go):
        out, p = [], self.parent_go(go)
        while p is not None:
            out.append(p)
            p = self.parent_go(p)
        return out

    def subtree(self, go):
        out, stack = [], [go]
        while stack:
            g = stack.pop()
            out.append(g)
            stack.extend(self.child_gos(g))
        return out

    def objects_of(self, gos):
        out = []
        for g in gos:
            out.append(g)
            out.extend(self.components.get(g, ()))
        return out

    def roots(self):
        return [g for g, t in self.transform_of.items() if not self.father.get(t)]

    def path(self, go):
        names = []
        while go is not None:
            names.append(self.name.get(go, "?"))
            go = self.parent_go(go)
        return "/".join(reversed(names))


def load_rules(path):
    """The port's rules, a JSON object (docs/scene-cuts.md): format 1; adds_animators (bool, default true);
    animator_swappers, self_walkers, sibling_index, keep_classes: lists of classes; ref_walkers: {class: depth};
    keep_paths: ["<level file>:<path from the root>"]; reviewed: {"<kind> <class>": why}. Classes are full names
    ("Namespace.Class", or "Class" with no namespace)."""
    rules = json.loads(Path(path).read_text(encoding="utf-8"))
    if not isinstance(rules, dict) or rules.get("format") != FORMAT or set(rules) - RULE_KEYS:
        raise CutError(f"{path}: not a format {FORMAT} rules file (unknown keys {sorted(set(rules) - RULE_KEYS)})")
    out = {"adds_animators": bool(rules.get("adds_animators", True))}
    for k in ("animator_swappers", "self_walkers", "sibling_index", "keep_classes", "keep_paths"):
        v = rules.get(k, [])
        if not isinstance(v, list) or not all(isinstance(x, str) for x in v):
            raise CutError(f"{path}: {k} is not a list of names")
        out[k] = set(v)
    rw = rules.get("ref_walkers", {})
    if not isinstance(rw, dict) or not all(isinstance(v, int) and v >= 1 for v in rw.values()):
        raise CutError(f"{path}: ref_walkers is not {{class: depth >= 1}}")
    out["ref_walkers"] = dict(rw)
    reviewed = rules.get("reviewed", {})
    if not isinstance(reviewed, dict) or not all(isinstance(v, str) and v.strip() for v in reviewed.values()):
        raise CutError(f"{path}: reviewed is not {{\"<kind> <class>\": why}}")
    for k in reviewed:
        if k.split(" ", 1)[0] not in SCAN_KINDS or " " not in k:
            raise CutError(f"{path}: reviewed key {k!r} is not \"<kind> <class>\"")
    out["reviewed"] = dict(reviewed)
    return out


def check(rules, walkers_tsv):
    """The sites the IL scan found that the rules don't cover: [(kind, class, line)]."""
    covered = {
        "walk": rules["self_walkers"] | set(rules["ref_walkers"]),
        "sibling": rules["sibling_index"],
        "global": set(),
        "animation": rules["animator_swappers"],
        "load": rules["keep_classes"],
    }
    missing = []
    for line in Path(walkers_tsv).read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        parts = line.split("\t")
        if len(parts) != 6 or parts[0] not in SCAN_KINDS:
            raise CutError(f"{walkers_tsv}: bad line {line!r}")
        kind, _, cls = parts[0], parts[1], parts[2]
        if cls in covered[kind] or f"{kind} {cls}" in rules["reviewed"]:
            continue
        missing.append((kind, cls, line))
    return missing


def clip_sets(level, files, rules):
    """GameObject -> the m_IsActive path hashes its Animator, legacy Animation or the timelines bound to them can
    play, from the GameObject."""
    out = defaultdict(set)
    name = level.file.name
    everything = None
    for pid, c in level.cls.items():
        if c in (ANIMATOR, ANIMATION) and pid in level.owner:
            out[level.owner[pid]] |= files.clip_closure(name, level.raw[pid], 12)
    for pid, c in level.cls.items():
        if c != DIRECTOR:
            continue
        hashes = files.clip_closure(name, level.raw[pid], 12)
        for t in level.refs.get(pid, ()):
            go = level.go_of_object(t)
            if go is not None and any(level.cls.get(x) in (ANIMATOR, ANIMATION) for x in level.components.get(go, ())):
                out[go] |= hashes
    for pid, cls in level.script.items():
        if cls in rules["animator_swappers"]:
            for t in level.refs.get(pid, ()) | {pid}:
                go = level.go_of_object(t)
                if go is not None and any(level.cls.get(x) == ANIMATOR for x in level.components.get(go, ())):
                    everything = everything or files.all_active_hashes()
                    out[go] |= everything
    return out


def removable(level, files, rules, blockers=None):
    """The tops of the inactive subtrees nothing can activate or read, and a Counter of why the other inactive ones
    stay (blockers, if given, gets (GameObject, reason, what) for each)."""
    if rules["adds_animators"]:
        every = files.all_active_hashes()
        animates = defaultdict(lambda: every)
    else:
        animates = clip_sets(level, files, rules)
    walkers = defaultdict(set)  # GameObject -> walker behaviours that can reach below it
    numbered = set()  # parents whose children a sibling-index user numbers
    keep_class_gos = set()
    for pid, cls in level.script.items():
        go = level.owner.get(pid)
        if go is None or cls is None:
            continue
        if cls in rules["self_walkers"] or cls in rules["ref_walkers"]:
            walkers[go].add(pid)
        depth = rules["ref_walkers"].get(cls, 0)
        frontier, seen = {pid}, {pid}
        for _ in range(depth):
            nxt = set()
            for o in frontier:
                for t in level.refs.get(o, ()):
                    tgo = level.go_of_object(t)
                    if tgo is not None:
                        walkers[tgo].add(pid)
                    for x in [t] + (level.components.get(t, []) if level.cls.get(t) == GAME_OBJECT else []):
                        if x not in seen:
                            seen.add(x)
                            nxt.add(x)
            frontier = nxt
        if cls in rules["sibling_index"]:
            numbered.add(level.parent_go(go))
        if cls in rules["keep_classes"]:
            keep_class_gos.add(go)
    # A PlayableDirector's control tracks reach below their source objects, its exposed references (Timeline's
    # ControlPlayableAsset takes their children's particle systems and directors, inactive ones too). Its track
    # bindings only reach the bound object (a reference) and, for an Animator, its clips' paths (clip_sets).
    for pid, c in level.cls.items():
        if c == DIRECTOR:
            for _, ref in level.objs[pid].read_typetree()["m_ExposedReferences"]["m_References"]:
                tgo = level.go_of_object(ref["m_PathID"]) if ref["m_FileID"] == 0 else None
                if tgo is not None:
                    walkers[tgo].add(pid)
    keep_paths = {p.split(":", 1)[1] for p in rules["keep_paths"] if p.split(":", 1)[0] == level.file.name}
    roots = level.roots()
    kept = Counter()
    result = []

    def why(go):
        parent = level.parent_go(go)
        siblings = level.child_gos(parent) if parent is not None else roots
        name = level.name.get(go)
        if any(s != go and level.name.get(s) == name for s in siblings):
            return "same name", parent
        rel = [name]
        for a in level.ancestors(go):
            hashes = animates.get(a) if not rules["adds_animators"] else animates[a]
            if hashes and zlib.crc32("/".join(reversed(rel)).encode("utf-8")) in hashes:
                return "clip", a
            rel.append(level.name.get(a, ""))
        if parent in numbered:
            return "sibling index", parent
        gos = level.subtree(go)
        inside = set(gos)
        for g in [go] + level.ancestors(go):
            for w in walkers.get(g, ()):
                if level.owner.get(w) not in inside:
                    return "walker", w
        hit = inside & keep_class_gos
        if hit:
            return "keep class", next(iter(hit))
        p = level.path(go)
        if any(p == k or p.startswith(k + "/") for k in keep_paths):
            return "keep path", go
        for o in level.objects_of(gos):
            for src in level.incoming.get(o, ()):
                if src not in inside:
                    return "referenced", src
        return None

    stack = list(reversed(roots))
    while stack:
        go = stack.pop()
        if not level.active.get(go, True):
            w = why(go)
            if w is None:
                result.append(go)
                continue
            kept[w[0]] += 1
            if blockers is not None:
                blockers.append((go, *w))
        stack.extend(reversed(level.child_gos(go)))
    return result, kept


def cut(level, tops):
    """The level file's bytes without the subtrees under tops, and the path ids that went. The other objects keep
    their path ids, bytes and order; each cut subtree's top leaves its parent's m_Children."""
    if level.version != 22:
        raise CutError(f"{level.file}: serialized file format {level.version}, not 22")
    data = level.data
    meta_size, file_size, data_offset = struct.unpack_from(">IQQ", data, 20)
    if data[16] != 0 or file_size != len(data) or data_offset != level.sf.header.data_offset:
        raise CutError(f"{level.file}: a header this tool doesn't know")
    drop = set()
    for go in tops:
        drop.update(level.objects_of(level.subtree(go)))
    unparent = defaultdict(set)  # parent transform -> child transforms leaving its m_Children
    for go in tops:
        t = level.transform_of[go]
        if level.father.get(t):
            unparent[level.father[t]].add(t)
    objs = list(level.objs.values())
    # The object table: count, then one record per object, in table order, back to back.
    meta = data[HEADER:HEADER + meta_size]
    recs = [RECORD.pack(o.path_id, o.byte_start - data_offset, o.byte_size, o.type_id) for o in objs]
    first = meta.find(recs[0])
    if first < 4 or meta.find(recs[0], first + 1) >= 0:
        raise CutError(f"{level.file}: the object table isn't where this tool looks")
    table = b"".join(recs)
    # The count, then padding to align the first record (relative to the file's start).
    count_at = next((first - 4 - k for k in range(4) if first - 4 - k >= 0 and meta[first - k:first] == b"\0" * k
                     and struct.unpack_from("<i", meta, first - 4 - k)[0] == len(objs)), None)
    if meta[first:first + len(table)] != table or count_at is None:
        raise CutError(f"{level.file}: the object table isn't one contiguous run of records")
    new_raw = {}
    for t, gone in unparent.items():
        raw = level.raw[t]
        n = struct.unpack_from("<i", raw, CHILDREN_AT)[0]
        entries = [raw[CHILDREN_AT + 4 + 12 * i:CHILDREN_AT + 16 + 12 * i] for i in range(n)]
        keep = [e for e in entries if not (struct.unpack_from("<i", e)[0] == 0 and struct.unpack_from("<q", e, 4)[0] in gone)]
        if len(keep) != n - len(gone):
            raise CutError(f"{level.file}: transform {t}'s children don't list {sorted(gone)} once each")
        new_raw[t] = raw[:CHILDREN_AT] + struct.pack("<i", len(keep)) + b"".join(keep) + raw[CHILDREN_AT + 4 + 12 * n:]
    kept = [o for o in objs if o.path_id not in drop]
    starts = [o.byte_start - data_offset for o in objs]
    align = 16
    while align > 1 and any(s % align for s in starts):
        align //= 2
    body = bytearray()
    placed = {}
    for o in sorted(kept, key=lambda o: o.byte_start):
        while len(body) % align:
            body.append(0)
        b = new_raw.get(o.path_id, level.raw[o.path_id])
        placed[o.path_id] = (len(body), len(b))
        body += b
    new_table = b"".join(RECORD.pack(o.path_id, *placed[o.path_id], o.type_id) for o in kept)
    new_meta = (meta[:count_at] + struct.pack("<i", len(kept)) + meta[count_at + 4:first] + new_table
                + meta[first + len(table):])
    # The data keeps its offset: the metadata only shrinks, and the gap is padding.
    out = bytearray(data[:HEADER]) + new_meta
    out += b"\0" * (data_offset - len(out))
    out += body
    struct.pack_into(">IQQ", out, 20, len(new_meta), len(out), data_offset)
    return bytes(out), drop


def verify(level, cut_bytes, drop):
    """Reads the cut file back: every object kept is there with its class and bytes (a parent's m_Children without
    the cut children), none of the cut ones is, and nothing kept references one."""
    new = Level(level.file, cut_bytes)
    if set(new.cls) != set(level.cls) - drop:
        raise CutError(f"{level.file}: the cut file's objects aren't the kept ones")
    for pid, c in new.cls.items():
        if c != level.cls[pid]:
            raise CutError(f"{level.file} {pid}: class differs")
        if new.raw[pid] != level.raw[pid] and not (c in TRANSFORMS and
                                                   new.children[pid] == [k for k in level.children[pid] if k not in drop]):
            raise CutError(f"{level.file} {pid}: bytes differ")
    for pid, targets in new.refs.items():
        if targets & drop:
            raise CutError(f"{level.file} {pid}: references a cut object")
    for t, kids in new.children.items():
        if set(kids) & drop or new.father.get(t) in drop:
            raise CutError(f"{level.file} {t}: hierarchy names a cut object")
    for go, comps in new.components.items():
        if set(comps) & drop:
            raise CutError(f"{level.file} {go}: a component was cut from a kept GameObject")
    return new


def level_files(data_dir, scenes):
    names = sorted((p.name for p in Path(data_dir).iterdir() if re.fullmatch(r"level\d+", p.name)),
                   key=lambda n: int(n[5:]))
    if scenes:
        want = set(scenes)
        unknown = want - set(names)
        if unknown:
            raise CutError(f"no level files {sorted(unknown)}")
        names = [n for n in names if n in want]
    return [Path(data_dir) / n for n in names]


def analyse(data_dir, rules, scenes=None, verbose=0, write_to=None):
    files = DataFiles(data_dir)
    summary = []
    for path in level_files(data_dir, scenes):
        level = Level(path)
        if level.prefab_parts:
            print(f"{path.name}: has prefab instances, left alone")
            continue
        level.name_scripts(files)
        blockers = [] if verbose else None
        tops, kept = removable(level, files, rules, blockers)
        size = {go: len(level.objects_of(level.subtree(go))) for go in tops}
        n = sum(size.values())
        print(f"{path.name}: {len(level.cls)} objects, {n} cut in {len(tops)} subtrees; inactive kept: {dict(kept)}",
              flush=True)
        if verbose:
            for go in sorted(tops, key=lambda g: -size[g])[:verbose]:
                print(f"   cut {size[go]:7}  {level.path(go)}")
            for go, reason, src in sorted(blockers, key=lambda b: -len(level.objects_of(level.subtree(b[0]))))[:verbose]:
                what = level.path(src) if src in level.name else level.script.get(src) or level.cls.get(src)
                print(f"   kept {len(level.objects_of(level.subtree(go))):6} {reason:13} {level.path(go)}  <- {what}")
        entry = {"name": path.name, "objects": len(level.cls), "cut": n,
                 "subtrees": sorted((level.path(go) for go in tops))}
        if write_to is not None and tops:
            data, drop = cut(level, tops)
            verify(level, data, drop)
            out = Path(write_to) / "files" / path.name
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(data)
            entry.update(size=len(level.data), sha256=hashlib.sha256(level.data).hexdigest(),
                         cut_size=len(data), cut_sha256=hashlib.sha256(data).hexdigest())
        summary.append(entry)
    return summary


def scan(csc, cecil, dlls, out_tsv, build_dir):
    """Builds Walkers.cs (the .NET Framework csc, C# 5, against Mono.Cecil 0.10) and runs it on the assemblies."""
    build_dir = Path(build_dir)
    build_dir.mkdir(parents=True, exist_ok=True)
    exe = build_dir / "SceneWalkers.exe"
    lib = build_dir / "Mono.Cecil.dll"
    lib.write_bytes(Path(cecil).read_bytes())
    src = Path(__file__).resolve().parent / "Walkers.cs"
    subprocess.run([str(csc), "-nologo", "-langversion:5", "-optimize+", f"-out:{exe}", f"-r:{lib}", str(src)],
                   check=True)
    cmd = [str(exe)] + [str(Path(d).resolve()) for d in dlls]
    if os.name != "nt":
        cmd = ["mono"] + cmd
    result = subprocess.run(cmd, check=True, capture_output=True, text=True, encoding="utf-8")
    Path(out_tsv).write_text(result.stdout, encoding="utf-8")
    return result.stdout.count("\n")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("scan", help="list the game code's walker sites (Walkers.cs)")
    s.add_argument("--csc", required=True)
    s.add_argument("--cecil", required=True)
    s.add_argument("--out", required=True, type=Path)
    s.add_argument("--build", type=Path, help="where to build the scanner (default: beside --out)")
    s.add_argument("dlls", nargs="+")
    c = sub.add_parser("check", help="every site of a scan is covered by the rules")
    c.add_argument("rules", type=Path)
    c.add_argument("walkers", type=Path)
    for name in ("report", "write"):
        r = sub.add_parser(name)
        r.add_argument("data", type=Path, help="the game's <Game>_Data folder")
        r.add_argument("--rules", required=True, type=Path)
        r.add_argument("--scenes", help="comma-separated level files (default: every one)")
        r.add_argument("-v", "--verbose", type=int, default=0, metavar="N", help="list the N biggest cut and kept")
        if name == "write":
            r.add_argument("--out", required=True, type=Path)
    a = ap.parse_args(argv)
    try:
        if a.cmd == "scan":
            n = scan(a.csc, a.cecil, a.dlls, a.out, a.build or a.out.parent / "scene-walkers")
            print(f"{n} sites in {len(a.dlls)} assemblies: {a.out}")
            return 0
        if a.cmd == "check":
            missing = check(load_rules(a.rules), a.walkers)
            for kind, cls, line in missing:
                print(f"not covered: {kind} {cls}: {line}")
            print(f"{len(missing)} sites not covered by {a.rules}")
            return 1 if missing else 0
        rules = load_rules(a.rules)
        scenes = a.scenes.split(",") if a.scenes else None
        summary = analyse(a.data, rules, scenes, a.verbose, a.out if a.cmd == "write" else None)
        total = sum(e["objects"] for e in summary)
        gone = sum(e["cut"] for e in summary)
        print(f"{gone} of {total} objects cut in {sum(1 for e in summary if e['cut'])} scenes")
        if a.cmd == "write":
            doc = {"format": FORMAT, "rules_sha256": hashlib.sha256(a.rules.read_bytes()).hexdigest(),
                   "files": [e for e in summary if e["cut"]]}
            (a.out / "scene-cuts.json").write_text(json.dumps(doc, indent=1) + "\n", encoding="utf-8")
        return 0
    except CutError as e:
        print(f"scene_cuts: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
