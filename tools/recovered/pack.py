"""A game pack: what a game's port gives Radical's recovered-IL pipeline (tools/recovered/build.py). Its manifest,
game-pack.json, and the format are described in docs/game-pack.md.

    python -I tools/recovered/pack.py <pack folder or game-pack.json>     # loads and checks it, prints a summary

load() reads the manifest and checks it fully before anything runs: unknown keys, missing keys, wrong types, globs that
match nothing, files that don't exist, malformed hashes and inconsistent assemblies are all errors (PackError).
"""

import json
import os
import re
import sys
from pathlib import Path, PureWindowsPath

MANIFEST = "game-pack.json"
FORMAT = 1
TOOLS = ("rewind", "signatures", "engine", "cecil", "unity")
HEX64 = re.compile(r"^[0-9a-f]{64}$")
VAR = re.compile(r"\$\{([A-Za-z_][A-Za-z0-9_]*)\}")


class PackError(Exception):
    pass


class Replacement:
    def __init__(self, sources, references, bound_by):
        self.sources = sources        # [Path], C# files compiled into the assembly, in order
        self.references = references  # [str], file names looked up in Unity's class libraries and engine modules
        self.bound_by = bound_by      # [str], pack assemblies whose references into this one must bind (Bind.cs)


class Assembly:
    def __init__(self, name, rules, passes, forbid, forbid_native, replacement):
        self.name = name
        self.rules = rules                  # "*", a rule-name prefix, or None (no rules)
        self.passes = passes                # [str], pass classes run after the engine, in order
        self.forbid = forbid                # [str], assemblies the written IL must not name
        self.forbid_native = forbid_native  # [str], native module prefixes it must not P/Invoke
        self.replacement = replacement      # Replacement or None


class Pack:
    def __init__(self):
        self.dir = None
        self.manifest = None
        self.name = None
        self.install = None      # Path or None: where the game usually is
        self.binary = None       # relative to the install
        self.metadata = None     # relative to the install
        self.steam_api = None    # relative to the install
        self.builds = {}         # {(sha256 of binary, sha256 of metadata): name}
        self.toolchain = {}      # {key in TOOLS: Path}
        self.rules = []          # [Path], rule sources, in order
        self.pass_sources = []   # [Path], other C# sources compiled into the driver (passes and their helpers)
        self.gate = None         # Path or None
        self.assemblies = []     # [Assembly], in order; the link roots

    def assembly(self, name):
        return next((a for a in self.assemblies if a.name == name), None)

    def names(self):
        return [a.name for a in self.assemblies]

    def driver_args(self, asm, forbid_only=False):
        """The driver's options for one assembly: its rules, passes and forbidden assemblies (RecoveredRepairs.cs)."""
        out = []
        if not forbid_only:
            if asm.rules is None:
                out += ["--rules", "-"]
            else:
                out += ["--rules", asm.rules]
                if asm.rules == "*":
                    for other in self.assemblies:
                        if other.rules not in (None, "*"):
                            out += ["--rules-except", other.rules]
            for p in asm.passes:
                out += ["--pass", p]
        for f in asm.forbid:
            out += ["--forbid", f]
        for n in asm.forbid_native:
            out += ["--forbid-native", n]
        return out


def expand(value, env, where):
    """${NAME} replaced by the environment variable NAME; PackError if it isn't set."""
    def sub(m):
        v = env.get(m.group(1))
        if not v:
            raise PackError(f"{where}: ${{{m.group(1)}}} is not set in the environment")
        return v
    return VAR.sub(sub, value)


def _take(obj, where, required, optional=()):
    if not isinstance(obj, dict):
        raise PackError(f"{where}: expected an object")
    unknown = sorted(set(obj) - set(required) - set(optional))
    if unknown:
        raise PackError(f"{where}: unknown key {', '.join(unknown)}")
    missing = [k for k in required if k not in obj]
    if missing:
        raise PackError(f"{where}: missing {', '.join(missing)}")
    return obj


def _str(obj, key, where):
    v = obj[key]
    if not isinstance(v, str) or not v:
        raise PackError(f"{where}.{key}: expected a non-empty string")
    return v


def _strs(obj, key, where, default=()):
    v = obj.get(key, list(default))
    if not isinstance(v, list) or not all(isinstance(x, str) and x for x in v):
        raise PackError(f"{where}.{key}: expected a list of non-empty strings")
    return v


def _path(pack, value, env, where, must_exist=True):
    p = Path(expand(value, env, where))
    if not p.is_absolute():
        p = pack.dir / p
    p = p.resolve()
    if must_exist and not p.exists():
        raise PackError(f"{where}: {p} doesn't exist")
    return p


def _glob(pack, value, env, where):
    """A path whose last part may hold * or ?: every match, sorted; PackError if none."""
    p = Path(expand(value, env, where))
    if not p.is_absolute():
        p = pack.dir / p
    if any(c in str(p.parent) for c in "*?["):
        raise PackError(f"{where}: only the last part of {value} may be a pattern")
    hits = sorted(p.parent.resolve().glob(p.name)) if any(c in p.name for c in "*?[") else [p.resolve()]
    hits = [h for h in hits if h.is_file()]
    if not hits:
        raise PackError(f"{where}: {value} matches no file")
    return hits


def _relative(value, where):
    """A path inside the game install: relative, with no .. part."""
    p = PureWindowsPath(value)
    if p.is_absolute() or p.drive or ".." in p.parts:
        raise PackError(f"{where}: {value} must be a path inside the game install")
    return Path(*p.parts)


def load(path, env=None):
    env = os.environ if env is None else env
    path = Path(path)
    manifest = path / MANIFEST if path.is_dir() else path
    if not manifest.is_file():
        raise PackError(f"no {MANIFEST} at {path}")
    try:
        data = json.loads(manifest.read_text(encoding="utf-8"))
    except ValueError as e:
        raise PackError(f"{manifest}: {e}")
    pack = Pack()
    pack.manifest = manifest.resolve()
    pack.dir = pack.manifest.parent
    _take(data, "pack", ["format", "name", "game", "assemblies"], ["toolchain", "rules", "pass_sources", "gate"])
    if data["format"] != FORMAT:
        raise PackError(f"pack.format: {data['format']!r}; this Radical reads format {FORMAT}")
    pack.name = _str(data, "name", "pack")

    game = _take(data["game"], "game", ["binary", "metadata", "steam_api", "builds"], ["install"])
    if "install" in game:
        pack.install = Path(expand(_str(game, "install", "game"), env, "game.install"))
    pack.binary = _relative(_str(game, "binary", "game"), "game.binary")
    pack.metadata = _relative(_str(game, "metadata", "game"), "game.metadata")
    pack.steam_api = _relative(_str(game, "steam_api", "game"), "game.steam_api")
    if not isinstance(game["builds"], list) or not game["builds"]:
        raise PackError("game.builds: expected a non-empty list")
    for i, b in enumerate(game["builds"]):
        w = f"game.builds[{i}]"
        _take(b, w, ["name", "binary", "metadata"])
        key = (_str(b, "binary", w), _str(b, "metadata", w))
        if not all(HEX64.match(h) for h in key):
            raise PackError(f"{w}: binary and metadata must be SHA-256 in lower-case hex")
        if key in pack.builds:
            raise PackError(f"{w}: the same hashes as {pack.builds[key]}")
        pack.builds[key] = _str(b, "name", w)

    tc = data.get("toolchain", {})
    _take(tc, "toolchain", [], TOOLS)
    for k in TOOLS:
        if k in tc:
            pack.toolchain[k] = _path(pack, _str(tc, k, "toolchain"), env, f"toolchain.{k}", must_exist=False)

    pack.rules = [f for g in _strs(data, "rules", "pack") for f in _glob(pack, g, env, "rules")]
    pack.pass_sources = [f for g in _strs(data, "pass_sources", "pack") for f in _glob(pack, g, env, "pass_sources")]
    if "gate" in data:
        pack.gate = _path(pack, _str(data, "gate", "pack"), env, "gate")

    if not isinstance(data["assemblies"], list) or not data["assemblies"]:
        raise PackError("assemblies: expected a non-empty list")
    for i, a in enumerate(data["assemblies"]):
        w = f"assemblies[{i}]"
        _take(a, w, ["name"], ["rules", "passes", "forbid", "forbid_native", "replacement"])
        name = _str(a, "name", w)
        if pack.assembly(name):
            raise PackError(f"{w}: {name} is listed twice")
        rules = _str(a, "rules", w) if "rules" in a else None
        repl = None
        if "replacement" in a:
            r = _take(a["replacement"], f"{w}.replacement", ["sources", "references"], ["bound_by"])
            sources = [f for g in _strs(r, "sources", f"{w}.replacement") for f in _glob(pack, g, env, f"{w}.replacement.sources")]
            refs = _strs(r, "references", f"{w}.replacement")
            if not sources or not refs:
                raise PackError(f"{w}.replacement: needs sources and references")
            repl = Replacement(sources, refs, _strs(r, "bound_by", f"{w}.replacement"))
        pack.assemblies.append(Assembly(name, rules, _strs(a, "passes", w), _strs(a, "forbid", w),
                                        _strs(a, "forbid_native", w), repl))
        if name in pack.assemblies[-1].forbid:
            raise PackError(f"{w}: {name} forbids itself")
    if sum(1 for a in pack.assemblies if a.rules == "*") > 1:
        raise PackError("assemblies: only one may take the rules no prefix claims (\"*\")")
    prefixes = [a.rules for a in pack.assemblies if a.rules not in (None, "*")]
    if len(set(prefixes)) != len(prefixes):
        raise PackError("assemblies: two assemblies take the same rule prefix")
    for a in pack.assemblies:
        if a.replacement:
            for b in a.replacement.bound_by:
                other = pack.assembly(b)
                if not other or other is a:
                    raise PackError(f"{a.name}.replacement.bound_by: {b} is not another assembly of the pack")
    if any(a.passes for a in pack.assemblies) and not pack.pass_sources:
        raise PackError("an assembly names passes, but pass_sources lists no file")
    return pack


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    try:
        p = load(sys.argv[1])
    except PackError as e:
        sys.exit(f"bad game pack: {e}")
    print(f"{p.name}: {p.manifest}")
    print(f"  game: {p.install or '(no default install)'}; {len(p.builds)} known build(s): {', '.join(p.builds.values())}")
    print(f"  toolchain: {', '.join(sorted(p.toolchain)) or 'none'}")
    print(f"  {len(p.rules)} rule files, {len(p.pass_sources)} pass files, gate list: {p.gate or 'none'}")
    for a in p.assemblies:
        extra = f"replaced by {len(a.replacement.sources)} files" if a.replacement else ""
        print(f"  {a.name}: rules {a.rules or 'none'}; passes {', '.join(a.passes) or 'none'}; "
              f"forbids {', '.join(a.forbid) or 'nothing'} {extra}".rstrip())


if __name__ == "__main__":
    main()
