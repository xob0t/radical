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

FORMAT = 2  # scene-cuts.json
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
RULES_FORMAT = 2
RULE_KEYS = {"format", "comment", "adds_animators", "animator_swappers", "self_walkers", "ref_walkers",
             "sibling_index", "keep_classes", "keep_paths", "reviewed"}
SCAN_KINDS = ("walk", "sibling", "global", "animation", "binding", "load")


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
    """The port's rules, a JSON object (docs/scene-cuts.md): format 2; adds_animators (bool, default true);
    animator_swappers: {class: "own" | "scene"}; self_walkers, sibling_index, keep_classes: lists of classes;
    ref_walkers: {class: depth}; keep_paths: ["<level file>:<path from the root>"]; reviewed: {"<kind> <class>": why}.
    Classes are full names ("Namespace.Class", or "Class" with no namespace); a rule for a class covers every class
    deriving from it. In self_walkers, ref_walkers and reviewed, "via <Helper>" stands for every MonoBehaviour the IL
    scan finds calling that helper's sites."""
    rules = json.loads(Path(path).read_text(encoding="utf-8"))
    if not isinstance(rules, dict) or rules.get("format") != RULES_FORMAT or set(rules) - RULE_KEYS:
        raise CutError(f"{path}: not a format {RULES_FORMAT} rules file "
                       f"(unknown keys {sorted(set(rules) - RULE_KEYS) if isinstance(rules, dict) else '?'})")
    out = {"adds_animators": bool(rules.get("adds_animators", True))}
    for k in ("self_walkers", "sibling_index", "keep_classes", "keep_paths"):
        v = rules.get(k, [])
        if not isinstance(v, list) or not all(isinstance(x, str) and x for x in v):
            raise CutError(f"{path}: {k} is not a list of names")
        out[k] = set(v)
    sw = rules.get("animator_swappers", {})
    if not isinstance(sw, dict) or not all(v in ("own", "scene") for v in sw.values()):
        raise CutError(f"{path}: animator_swappers is not {{class: \"own\" | \"scene\"}}")
    out["animator_swappers"] = dict(sw)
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


class Scan:
    """The IL scan (walkers.tsv): its sites, each MonoBehaviour's base classes, and which MonoBehaviours call each
    helper."""

    def __init__(self, path):
        self.sites = []  # (kind, assembly, class, method, api, on)
        self.bases = {}  # MonoBehaviour class -> its base classes
        self.owners = defaultdict(set)  # helper -> MonoBehaviours whose code calls its sites
        for line in Path(path).read_text(encoding="utf-8").splitlines():
            if not line.strip():
                continue
            parts = line.split("\t")
            if len(parts) != 6 or parts[0] not in SCAN_KINDS + ("type",):
                raise CutError(f"{path}: bad line {line!r}")
            if parts[0] == "type":
                self.bases[parts[2]] = [b for b in parts[4].split(";") if b]
                continue
            self.sites.append(tuple(parts))
            if parts[4].startswith("via "):
                self.owners[helper_of(parts[4])].add(parts[2])

    def lineage(self, cls):
        return [cls] + self.bases.get(cls, [])

    def expand(self, names):
        """The classes a rule's names cover: each name, every class deriving from one, and for "via <Helper>" every
        MonoBehaviour calling that helper (and those deriving from them)."""
        direct = set()
        for n in names:
            if n.startswith("via "):
                direct |= self.owners.get(n[4:], set())
            else:
                direct.add(n)
        out = set(direct)
        for cls, bases in self.bases.items():
            if direct & set(bases):
                out.add(cls)
        return out


def helper_of(api):
    return api[4:].split(":", 1)[0]


OWN_RECEIVERS = re.compile(r"^(self|sfield:\S+|getcomp:(self|sfield:\S+))( type=\S+)?$")


def check(rules, scan):
    """The sites of the IL scan the rules don't cover: [(kind, class, why, line)]."""
    walk = scan.expand(rules["self_walkers"] | set(rules["ref_walkers"]))
    covered = {"walk": walk, "sibling": scan.expand(rules["sibling_index"]), "global": set(), "binding": set(),
               "animation": scan.expand(set(rules["animator_swappers"])), "load": scan.expand(rules["keep_classes"])}
    reviewed = rules["reviewed"]
    missing = []
    for kind, asm, cls, method, api, on in scan.sites:
        line = "\t".join((kind, asm, cls, method, api, on))
        keys = [f"{kind} {c}" for c in scan.lineage(cls)]
        if api.startswith("via "):
            keys.append(f"{kind} via {helper_of(api)}")
        if any(k in reviewed for k in keys):
            continue
        if on.endswith("|unowned"):
            missing.append((kind, cls, "a helper's site no MonoBehaviour calls: review it", line))
            continue
        if cls not in covered[kind]:
            missing.append((kind, cls, "not covered", line))
            continue
        if kind == "animation":
            scope = next((rules["animator_swappers"][c] for c in scan.lineage(cls) if c in rules["animator_swappers"]),
                         None)
            if scope is None:  # covered through a "via" rule: the helper's reach isn't known
                scope = "scene"
            if scope == "own" and not OWN_RECEIVERS.match(on):
                missing.append((kind, cls, f"\"own\" swapper acting on {on!r}, not its own objects: make it \"scene\"",
                                line))
    return missing


def unused(rules, scan):
    """The reviewed entries no site of the scan uses (stale after a game update): [key]."""
    used = set()
    for kind, _, cls, _, api, _ in scan.sites:
        used.update(f"{kind} {c}" for c in scan.lineage(cls))
        if api.startswith("via "):
            used.add(f"{kind} via {helper_of(api)}")
    return sorted(k for k in rules["reviewed"] if k not in used)


def clip_sets(level, files, rules, scan):
    """GameObject -> the m_IsActive path hashes clips can set from it: its Animator's and legacy Animation's clips,
    the timelines bound to them, and every clip of the game for an Animator an "own" swapper can reach (its own
    hierarchy, and the objects it references and theirs)."""
    out = defaultdict(set)
    name = level.file.name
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
    own = scan.expand({c for c, v in rules["animator_swappers"].items() if v == "own"})
    everything = None
    for pid, cls in level.script.items():
        if cls not in own or pid not in level.owner:
            continue
        reach = set()
        for start in [level.owner[pid]] + [level.go_of_object(t) for t in level.refs.get(pid, ())]:
            if start is not None:
                reach.update(level.subtree(start))
                reach.update(level.ancestors(start))
        for go in reach:
            if any(level.cls.get(x) in (ANIMATOR, ANIMATION) for x in level.components.get(go, ())):
                everything = everything or files.all_active_hashes()
                out[go] |= everything
    return out


def removable(level, files, rules, scan, blockers=None):
    """The tops of the inactive subtrees nothing can activate or read, and a Counter of why the other inactive ones
    stay (blockers, if given, gets (GameObject, reason, what) for each)."""
    scene_swappers = scan.expand({c for c, v in rules["animator_swappers"].items() if v == "scene"})
    # An animation site reached through a helper ("via") acts on what the helper is given: unknown, so every clip.
    via_animation = {s[2] for s in scan.sites if s[0] == "animation" and s[4].startswith("via ")}
    if rules["adds_animators"] or scene_swappers or via_animation - scan.expand(set(rules["animator_swappers"])):
        every = files.all_active_hashes()
        animates = defaultdict(lambda: every)
        any_ancestor = True
    else:
        animates = clip_sets(level, files, rules, scan)
        any_ancestor = False
    self_walkers = scan.expand(rules["self_walkers"])
    ref_depth = {}
    for name, depth in rules["ref_walkers"].items():
        for cls in scan.expand({name}):
            ref_depth[cls] = max(ref_depth.get(cls, 0), depth)
    sibling = scan.expand(rules["sibling_index"])
    keep_classes = scan.expand(rules["keep_classes"])
    walkers = defaultdict(set)  # GameObject -> walker behaviours that can reach below it
    numbered = set()  # parents whose children a sibling-index user numbers
    keep_class_gos = set()
    for pid, cls in level.script.items():
        go = level.owner.get(pid)
        if go is None:
            continue
        if cls is None:  # a script the data names but no MonoScript resolves: nothing is known about it
            keep_class_gos.add(go)
            continue
        if cls in self_walkers or cls in ref_depth:
            walkers[go].add(pid)
        frontier, seen = {pid}, {pid}
        for _ in range(ref_depth.get(cls, 0)):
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
        if cls in sibling:
            numbered.add(level.parent_go(go))
        if cls in keep_classes:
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
            hashes = animates[a] if any_ancestor else animates.get(a)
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
        if any(p == k or k.startswith(p + "/") or p.startswith(k + "/") for k in keep_paths):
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
    # Every byte of every kept object, the hierarchy's own included, searched for the cut objects' path ids: Level's
    # references only see ids that are still there.
    hit = dangling(new.raw, drop)
    if hit:
        pid, target = hit[0]
        raise CutError(f"{level.file} {pid}: still names cut object {target} ({len(hit)} such references)")
    return new


def dangling(raw_by_pid, drop):
    """[(object, cut path id)] for every 4-aligned local PPtr to a cut object in the objects' bytes."""
    import numpy as np

    ids = np.array(sorted(drop), dtype=np.int64)
    out = []
    for pid, raw in raw_by_pid.items():
        for _, target in sorted(pptrs(raw, 0, {0: ids})):
            out.append((pid, target))
    return out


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


def analyse(data_dir, rules, scan, scenes=None, verbose=0, write_to=None):
    files = DataFiles(data_dir)
    summary = []
    for path in level_files(data_dir, scenes):
        level = Level(path)
        if level.prefab_parts:
            print(f"{path.name}: has prefab instances, left alone")
            continue
        level.name_scripts(files)
        blockers = [] if verbose else None
        tops, kept = removable(level, files, rules, scan, blockers)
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


def file_sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def input_digests(data_dir, rules_path, walkers_path, extra=None):
    """What a cut is proven from, by SHA-256: this tool, the rules, the IL scan, every serialized file of the game's
    data (the levels, and the assets whose clips, controllers, timelines and scripts the proof reads), and any extra
    inputs the caller names (the assemblies the scan read)."""
    here = Path(__file__).resolve().parent
    out = {"tool/scene_cuts.py": file_sha256(here / "scene_cuts.py"), "tool/Walkers.cs": file_sha256(here / "Walkers.cs"),
           "rules": file_sha256(rules_path), "walkers": file_sha256(walkers_path)}
    from concurrent.futures import ThreadPoolExecutor

    paths = serialized_files(data_dir)
    with ThreadPoolExecutor(max_workers=8) as pool:
        for p, d in zip(paths, pool.map(file_sha256, paths)):
            out["data/" + p.relative_to(data_dir).as_posix()] = d
    out.update(extra or {})
    return out


def stale_inputs(doc, current):
    """The proof inputs that differ between a scene-cuts.json and now: [name]."""
    recorded = doc.get("inputs") or {}
    return sorted(k for k in set(recorded) | set(current) if recorded.get(k) != current.get(k))


def write(data_dir, rules_path, walkers_path, out, scenes=None, extra_inputs=None, verbose=0):
    """Writes <out>/files/ and <out>/scene-cuts.json afresh: whatever an earlier write left there goes first, so
    the folder holds exactly the files the manifest lists. Refuses when the rules don't cover the scan."""
    rules = load_rules(rules_path)
    scan_ = Scan(walkers_path)
    missing = check(rules, scan_)
    if missing:
        raise CutError(f"{len(missing)} sites of the IL scan aren't covered by {rules_path}:\n  "
                       + "\n  ".join(f"{why}: {line}" for _, _, why, line in missing[:40]))
    out = Path(out)
    reset_output(out)
    summary = analyse(data_dir, rules, scan_, scenes, verbose, write_to=out)
    doc = {"format": FORMAT, "inputs": input_digests(data_dir, rules_path, walkers_path, extra_inputs),
           "files": [e for e in summary if e["cut"]]}
    (out / "scene-cuts.json").write_text(json.dumps(doc, indent=1) + "\n", encoding="utf-8")
    return doc


def reset_output(out):
    import shutil

    out = Path(out)
    (out / "scene-cuts.json").unlink(missing_ok=True)
    shutil.rmtree(out / "files", ignore_errors=True)
    if (out / "files").exists():
        raise CutError(f"{out / 'files'}: can't remove the earlier cut files")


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
        r.add_argument("--walkers", required=True, type=Path, help="the IL scan (scan's output)")
        r.add_argument("--scenes", help="comma-separated level files (default: every one)")
        r.add_argument("-v", "--verbose", type=int, default=0, metavar="N", help="list the N biggest cut and kept")
        if name == "write":
            r.add_argument("--out", required=True, type=Path)
    a = ap.parse_args(argv)
    try:
        if a.cmd == "scan":
            n = scan(a.csc, a.cecil, a.dlls, a.out, a.build or a.out.parent / "scene-walkers")
            print(f"{n} lines from {len(a.dlls)} assemblies: {a.out}")
            return 0
        if a.cmd == "check":
            missing = check(load_rules(a.rules), Scan(a.walkers))
            for kind, cls, why, line in missing:
                print(f"{why}: {line}")
            print(f"{len(missing)} sites not covered by {a.rules}")
            for k in unused(load_rules(a.rules), Scan(a.walkers)):
                print(f"warning: reviewed {k!r} matches no site of the scan")
            return 1 if missing else 0
        scenes = a.scenes.split(",") if a.scenes else None
        if a.cmd == "write":
            doc = write(a.data, a.rules, a.walkers, a.out, scenes, verbose=a.verbose)
            summary = doc["files"]
        else:
            rules, scan_ = load_rules(a.rules), Scan(a.walkers)
            missing = check(rules, scan_)
            if missing:
                print(f"warning: {len(missing)} sites of the scan aren't covered (check lists them); report only")
            summary = analyse(a.data, rules, scan_, scenes, a.verbose)
        total = sum(e["objects"] for e in summary)
        gone = sum(e["cut"] for e in summary)
        print(f"{gone} of {total} objects cut in {sum(1 for e in summary if e['cut'])} scenes")
        return 0
    except CutError as e:
        print(f"scene_cuts: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
