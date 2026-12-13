"""A game pack: what a game's port gives Radical's recovered-IL pipeline (tools/recovered/build.py). Its manifest,
game-pack.json, and the format are described in docs/game-pack.md.

    python -I tools/recovered/pack.py <pack folder or game-pack.json>     # loads and checks it, prints a summary

load() reads the manifest and checks it fully before anything runs: duplicate keys, unknown keys, missing keys, wrong
types, names that aren't single Windows file names, globs that match nothing, files that don't exist, malformed hashes
and inconsistent assemblies are all errors (PackError).

The pack names the game's files only by where they are in the install. The build identity check verifies the
install's binary and metadata against the SHA-256 pairs in game.builds, independent of store.
"""

import hashlib
import json
import os
import re
import sys
from pathlib import Path, PureWindowsPath

MANIFEST = "game-pack.json"
FORMAT = 1
SCRIPTING_MODES = ("il2cpp", "mono")
TOOLS = ("rewind", "signatures", "engine", "cecil", "unity")
HEX64 = re.compile(r"^[0-9a-f]{64}$")
VAR = re.compile(r"\$\{([A-Za-z_][A-Za-z0-9_]*)\}")
# Where a Unity IL2CPP player keeps its metadata, under its <name>_Data folder.
METADATA_IN_DATA = ("il2cpp_data", "Metadata", "global-metadata.dat")
# Single Windows file names: an assembly name (its file is <name>.dll), a reference's file name, a native module
# prefix, a rule prefix and a pass's class name.
ASSEMBLY = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.\-]*$")
REFERENCE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.\-]*\.dll$", re.IGNORECASE)
NATIVE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.\-]*$")
RULE_PREFIX = re.compile(r"^[A-Za-z0-9_]+$")
PASS = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)*$")
# The Vita target (build.py --arch armv7): a VPK title ID, title (param.sfo STITLE max_len is 52 bytes incl. NUL),
# and a folder on the Vita's own storage.
TITLE_ID = re.compile(r"^[A-Z]{4}[0-9]{5}$")
VITA_TITLE_MAX_BYTES = 51
# What Application.platform answers on the Vita (UnityEngine.RuntimePlatform's names of the players the game's code may
# have been written for; the Vita host maps them to Unity's numbers).
VITA_PLATFORMS = ("WindowsPlayer", "LinuxPlayer", "OSXPlayer", "Android")
VITA_DIR = re.compile(r"^(ux0|uma0|imc0|grw0|ur0):[A-Za-z0-9_\-]+(/[A-Za-z0-9_\-][A-Za-z0-9_.\-]*)*$")
# Default Vita environment variables (vita.env -> `env NAME=VALUE` lines in radical-game.txt).
# hosts/vita/game_main.cpp reads radical-game.txt with a 1024-byte fgets buffer and trims trailing space/tab.
VITA_ENV_NAME = re.compile(r"^[A-Z_][A-Z0-9_]*$")
VITA_CONFIG_LINE_MAX_BYTES = 1022  # `env NAME=VALUE` plus '\n' and NUL fits in game_main.cpp's char line[1024]
# Texture-pack manifest selection/pinning belongs in vita.texture_pack: tools/vita-console/run.py pins the SHA-256 of
# vita.texture_pack unless --env overrides it, so overriding RADICAL_TEXTURE_PACK* in vita.env conflicts with run.py.
VITA_ENV_FORBIDDEN_TEXTURE_PACK = frozenset(("RADICAL_TEXTURE_PACK", "RADICAL_TEXTURE_PACK_SHA256"))
# Where a pack's files go on the Vita: inside ux0:radical-data (docs/game-pack.md, "vita"). Radical's VPKs are safe,
# since the kernel gives VM threads, which the GC needs, only to a safe eboot, and a safe eboot sees ux0:app, the
# system's folders and the other devices' roots as missing (0x80010002; docs/vita-gc.md, "What a safe eboot can
# open"). It can open ux0:data too, but that is where saves and run settings go, and on Vita3K each instance has its own.
VITA_ROOT = "ux0:radical-data/"
# A game's Cg programs for the Vita (docs/vita-shaders.md, "The manifest"): the manifest's first line, and the limits
# runtime/render/program_source.cpp holds it to.
CG_HEADER = "radical-cg-programs 1"
CG_MANIFEST = "cg-programs.txt"  # its name in the package and the VPK (app0:cg/cg-programs.txt)
CG_NAME = re.compile(r"^[A-Za-z0-9_.\-]+(/[A-Za-z0-9_.\-]+)*$")
CG_KEYWORD = re.compile(r"^[A-Za-z0-9_]{1,128}$")
CG_MAX_MANIFEST = 1 << 20
CG_MAX_SOURCE = 256 << 10
CG_MAX_PROGRAMS = 4096
DEVICES = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"} | {f"{d}{i}" for d in ("COM", "LPT") for i in range(10)}
UNSAFE = set('<>:"/\\|?*') | {chr(c) for c in range(32)}


class PackError(Exception):
    pass


class Replacement:
    def __init__(self, sources, references, bound_by, unsafe=False, new_assembly=False):
        self.sources = sources            # [Path], C# files compiled into the assembly, in order
        self.references = references      # [str], file names looked up in Unity's class libraries and engine modules
        self.bound_by = bound_by          # [str], pack assemblies whose references into this one must bind (Bind.cs)
        self.unsafe = unsafe              # bool: pass -unsafe+ to csc when compiling the replacement
        self.new_assembly = new_assembly  # bool: port-added assembly with no shipped copy in Managed/


class Assembly:
    def __init__(self, name, rules, passes, forbid, forbid_native, replacement):
        self.name = name
        self.rules = rules                  # "*", a rule-name prefix, or None (no rules)
        self.passes = passes                # [str], pass classes run after the engine, in order
        self.forbid = forbid                # [str], assemblies the written IL must not name
        self.forbid_native = forbid_native  # [str], native module prefixes it must not P/Invoke
        self.replacement = replacement      # Replacement or None


class Vita:
    def __init__(self, title_id, title, data, platform, texture_pack=None, gc_time_slice_ms=None, short_title=None,
                 cg_programs=None, cg_files=(), env=None, data_stage_sha256=None, texture_subst_sha256=None,
                 texture_pack_sha256=None):
        self.title_id = title_id        # the VPK's title ID, four capital letters and five digits
        self.title = title              # the VPK's name (param.sfo TITLE, and default STITLE)
        self.short_title = short_title  # optional param.sfo STITLE (home-screen bubble label), or None
        self.data = data                # where the port stages the game's data folder on the Vita (ux0:...)
        self.platform = platform        # Application.platform there: one of VITA_PLATFORMS
        self.texture_pack = texture_pack  # the texture pack's manifest on the Vita (ux0:.../manifest.bin), or None
        self.data_stage_sha256 = data_stage_sha256            # optional pinned .radical-stage SHA-256
        self.texture_subst_sha256 = texture_subst_sha256      # optional pinned texture substitution manifest SHA-256
        self.texture_pack_sha256 = texture_pack_sha256        # optional pinned texture pack manifest SHA-256
        # The GC the game shipped with: Unity's incremental time slice in ms, 0 for none (its GC stops the world), or
        # None for the vpk stage's default (tools/recovered/vita.py)
        self.gc_time_slice_ms = gc_time_slice_ms
        # The game's Cg programs (docs/vita-shaders.md): the manifest in the pack (a Path), or None, and the files it
        # names as [(name, Path)], each name relative to the manifest's folder, in the manifest's order, once each
        self.cg_programs = cg_programs
        self.cg_files = list(cg_files)
        # Default Vita environment variables (emitted as `env NAME=VALUE` lines in radical-game.txt, sorted by name).
        self.env = dict(sorted(env.items())) if env else {}


class Pack:
    def __init__(self):
        self.dir = None
        self.manifest = None
        self.name = None
        self.digest = None       # SHA-256 over the manifest and every file it lists, in order (content_digest)
        self.env = None          # the environment ${NAME} is taken from
        self.install_value = None  # game.install as written, or None; see install()
        self.scripting = "il2cpp"  # "il2cpp" (default) or "mono"
        self.binary = None       # relative to the install (required for il2cpp, optional for mono)
        self.metadata = None     # relative to the install: <data>/il2cpp_data/Metadata/global-metadata.dat (il2cpp)
        self.managed_dir = None  # relative to the install: <data>/Managed (mono)
        self.data = None         # relative to the install: the Unity data folder
        self.builds = {}         # il2cpp: {(binary_sha, meta_sha): name}; mono: {tuple((rel, sha), ...): name}
        self.toolchain_values = {}  # {key in TOOLS: the value as written}; see tool()
        self.rules = []          # [Path], rule sources, in order
        self.pass_sources = []   # [Path], other C# sources compiled into the driver (passes and their helpers)
        self.gate = None         # Path or None
        self.assemblies = []     # [Assembly], in order; the link roots
        self.vita = None         # Vita or None: what the armv7 target's package and VPK need
        self.keep_ui_toolkit = False  # bool: keep UnityEngine.UIElements interop in dn2cpp builds

    @property
    def is_mono(self):
        return self.scripting == "mono"

    def assembly(self, name):
        return next((a for a in self.assemblies if a.name == name), None)

    def names(self):
        return [a.name for a in self.assemblies]

    def install(self):
        """The usual install folder (game.install, relative to the pack folder), or None. ${NAME} in it is read only
        here, so a --game on the command line needs none of its variables."""
        if self.install_value is None:
            return None
        return _path(self, self.install_value, self.env, "game.install", must_exist=False)

    def tool(self, key):
        """The pack's toolchain.<key> as a Path, or None. ${NAME} in it is read only here, so a tool given on the
        command line, or one no stage that runs needs, needs none of its variables."""
        if key not in self.toolchain_values:
            return None
        return _path(self, self.toolchain_values[key], self.env, f"toolchain.{key}", must_exist=False)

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


def _no_duplicates(pairs):
    out = {}
    for k, v in pairs:
        if k in out:
            raise PackError(f"key {k!r} appears twice in one object")
        out[k] = v
    return out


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


def safe_file_name(s):
    """Whether s is one Windows file name: no separator, drive, stream or wildcard, no device name, and no trailing dot
    or space."""
    if not s or s in (".", "..") or any(c in UNSAFE for c in s) or s[-1] in ". ":
        return False
    return s.split(".")[0].rstrip(" ").upper() not in DEVICES


def _names(values, pattern, where, what, unique=True):
    """Each value one Windows file name matching pattern; with unique, no two the same ignoring case."""
    seen = {}
    for v in values:
        if not pattern.fullmatch(v) or not safe_file_name(v):
            raise PackError(f"{where}: {v!r} is not {what}")
        if unique and v.lower() in seen:
            raise PackError(f"{where}: {v} and {seen[v.lower()]} are the same name")
        seen[v.lower()] = v
    return values


def _path(pack, value, env, where, must_exist=True):
    p = Path(expand(value, env, where))
    if not p.is_absolute():
        if PureWindowsPath(p).anchor:
            raise PackError(f"{where}: {value} is rooted but not absolute; give a full path or one relative to the pack")
        p = pack.dir / p
    p = p.resolve()
    if must_exist and not p.exists():
        raise PackError(f"{where}: {p} doesn't exist")
    return p


def _glob(pack, value, env, where):
    """A path whose last part may hold * or ?: every match, sorted; PackError if none."""
    p = Path(expand(value, env, where))
    if not p.is_absolute():
        if PureWindowsPath(p).anchor:
            raise PackError(f"{where}: {value} is rooted but not absolute; give a full path or one relative to the pack")
        p = pack.dir / p
    if any(c in str(p.parent) for c in "*?["):
        raise PackError(f"{where}: only the last part of {value} may be a pattern")
    hits = sorted(p.parent.resolve().glob(p.name)) if any(c in p.name for c in "*?[") else [p.resolve()]
    hits = [h for h in hits if h.is_file()]
    if not hits:
        raise PackError(f"{where}: {value} matches no file")
    return hits


def _relative(value, where):
    """A path inside the game install: relative and unanchored (no drive, no leading separator, no \\\\server), each
    part one Windows file name (so no .., no stream, no device)."""
    p = PureWindowsPath(value)
    if p.anchor or p.drive or p.root:
        raise PackError(f"{where}: {value} must be a path inside the game install, relative to it")
    parts = p.parts
    if not parts or not all(safe_file_name(x) for x in parts):
        raise PackError(f"{where}: {value} must be a path inside the game install, each part a plain file name")
    return Path(*parts)


def _data_folder(metadata, where):
    """The Unity data folder (<name>_Data) that holds the metadata at <data>/il2cpp_data/Metadata/global-metadata.dat."""
    parts = metadata.parts
    tail = tuple(x.lower() for x in parts[-3:])
    if len(parts) < 4 or tail != tuple(x.lower() for x in METADATA_IN_DATA) or not parts[-4].lower().endswith("_data"):
        raise PackError(f"{where}: {metadata} is not <name>_Data/{'/'.join(METADATA_IN_DATA)}, where Unity's IL2CPP "
                        f"players keep it")
    return Path(*parts[:-3])


def _mono_data_folder(managed_dir, where):
    """The Unity data folder (<name>_Data) that holds the Managed assemblies at <data>/Managed."""
    parts = managed_dir.parts
    if len(parts) < 2 or parts[-1].lower() != "managed" or not parts[-2].lower().endswith("_data"):
        raise PackError(f"{where}: {managed_dir} is not <name>_Data/Managed, where Unity's Mono players keep it")
    return Path(*parts[:-1])


def validate_vita_env(raw, where="vita.env"):
    """Validates a vita.env table (NAME -> string value) and returns a new dict sorted by name.

    Names must match [A-Z_][A-Z0-9_]* (RADICAL_* or any game-declared prefix), excluding RADICAL_TEXTURE_PACK and
    RADICAL_TEXTURE_PACK_SHA256 (use vita.texture_pack instead). Values must be valid UTF-8 single-line strings with
    no control/line-break characters, no trailing spaces/tabs (trimmed by game_main.cpp's read_config), and short
    enough that `env NAME=VALUE\\n` fits in game_main.cpp's 1024-byte line buffer.
    """
    if not isinstance(raw, dict):
        raise PackError(f"{where}: expected an object mapping variable names to string values")
    out = {}
    for k, val in raw.items():
        if not isinstance(k, str) or not VITA_ENV_NAME.fullmatch(k):
            raise PackError(f"{where}: {k!r} is not a valid environment variable name ([A-Z_][A-Z0-9_]*)")
        if k in VITA_ENV_FORBIDDEN_TEXTURE_PACK:
            raise PackError(
                f"{where}.{k}: set vita.texture_pack instead of {k} in vita.env "
                "(tools/vita-console/run.py pins the texture-pack manifest SHA-256 from vita.texture_pack)"
            )
        if not isinstance(val, str):
            raise PackError(f"{where}.{k}: expected a string value")
        if any(ord(c) < 32 or ord(c) == 0x7F or c in "\u0085\u2028\u2029" for c in val):
            raise PackError(f"{where}.{k}: value must not contain newlines or control characters")
        if val != val.rstrip(" \t"):
            raise PackError(f"{where}.{k}: value must not have trailing whitespace (trimmed by radical-game.txt)")
        line = f"env {k}={val}"
        try:
            encoded = line.encode("utf-8")
        except UnicodeEncodeError:
            raise PackError(f"{where}.{k}: value is not valid UTF-8") from None
        if len(encoded) > VITA_CONFIG_LINE_MAX_BYTES:
            raise PackError(
                f"{where}.{k}: `env {k}=...` exceeds {VITA_CONFIG_LINE_MAX_BYTES} UTF-8 bytes "
                "(radical-game.txt line limit)"
            )
        out[k] = val
    return dict(sorted(out.items()))


def vita_env_lines(env, where="vita.env"):
    """Validated `env NAME=VALUE` lines in sorted name order, for radical-game.txt."""
    if not env:
        return []
    return [f"env {k}={val}" for k, val in validate_vita_env(env, where=where).items()]


CG_BLEND_FACTORS = ("Zero", "One", "DstColor", "SrcColor", "OneMinusDstColor", "SrcAlpha", "OneMinusSrcColor",
                    "DstAlpha", "OneMinusDstAlpha", "SrcAlphaSaturate", "OneMinusSrcAlpha")
CG_BLEND_OPS = ("Add", "Subtract", "ReverseSubtract", "Min", "Max")


CG_VERTEX_PROPS_DEFINE = "RADICAL_VERTEX_PROPS"


def cg_option_error(field):
    """Why a program line's seventh field isn't options the engine reads (program_source.cpp parse_cg_options): items,
    one space between them, each once: a blend, `blend=<src>:<dst> [blend_alpha=<src>:<dst>] [op=<op>] [op_alpha=<op>]`
    (the others need blend=), and `vertex_props=<name>[,<name>...]`, one to four property names. None when they are."""
    seen = set()
    for item in field.split(" "):
        k, eq, v = item.partition("=")
        if not eq or k not in ("blend", "blend_alpha", "op", "op_alpha", "vertex_props"):
            return f"bad item {item!r} (blend=, blend_alpha=, op=, op_alpha= or vertex_props=)"
        if k in seen:
            return f"{k} given twice"
        seen.add(k)
        if k == "vertex_props":
            names = v.split(",")
            if len(names) > 4:
                return "vertex_props names more than four properties"
            if not all(re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]{0,127}", n) for n in names):
                return f"bad vertex_props {v!r} (property names separated by ',')"
            if len(set(names)) != len(names):
                return "vertex_props names a property twice"
            continue
        if k.startswith("blend"):
            src, colon, dst = v.partition(":")
            ok = colon and src in CG_BLEND_FACTORS and dst in CG_BLEND_FACTORS
        else:
            ok = v in CG_BLEND_OPS
        if not ok:
            return f"bad {k} {v!r}"
    if seen & {"blend_alpha", "op", "op_alpha"} and "blend" not in seen:
        return "a blend needs blend=<src>:<dst>"
    return None


def cg_vertex_props(field):
    """The vertex_props a valid seventh field names ([] for none)."""
    for item in field.split(" "):
        k, _, v = item.partition("=")
        if k == "vertex_props":
            return v.split(",")
    return []


def cg_mentions(src, name):
    """Whether Cg source `src` (bytes) has `name` as a whole word (program_source.cpp mentions)."""
    return re.search(rb"(?<![A-Za-z0-9_])" + re.escape(name.encode()) + rb"(?![A-Za-z0-9_])", src) is not None


def cg_program_files(manifest, where="vita.cg_programs"):
    """The files a Cg program manifest names, as [(name, Path)], checked as the engine reads them
    (runtime/render/program_source.cpp parse_cg_programs): the header line, program lines of six tab-separated fields
    (program, shader, pass 0-255, keywords or -, vertex file, fragment file) and an optional seventh (options,
    cg_option_error; vertex_props need RADICAL_VERTEX_PROPS in the vertex file and none in the fragment file), one
    program per shader, pass and keyword
    set, and every file a plain relative name inside the manifest's folder, a regular file there, not empty, without
    NUL bytes and at most 256 KiB. PackError otherwise."""
    manifest = Path(manifest)
    if not manifest.is_file():
        raise PackError(f"{where}: {manifest} is not a file")
    data = manifest.read_bytes()
    if len(data) > CG_MAX_MANIFEST:
        raise PackError(f"{where}: {manifest} is over 1 MiB")
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        raise PackError(f"{where}: {manifest} is not UTF-8") from None
    folder = manifest.parent.resolve()
    files, seen, header, programs = {}, set(), False, 0
    for n, line in enumerate(text.replace("\r\n", "\n").split("\n"), 1):
        at = f"{where}: {manifest.name} line {n}"
        if not line or line.startswith("#"):
            continue
        if any(ord(c) < 32 and c != "\t" for c in line):
            raise PackError(f"{at}: a control character")
        if not header:
            if line != CG_HEADER:
                raise PackError(f"{at}: expected {CG_HEADER!r}")
            header = True
            continue
        f = line.split("\t")
        if len(f) not in (6, 7) or f[0] != "program":
            raise PackError(f"{at}: expected program<TAB>shader<TAB>pass<TAB>keywords<TAB>vertex file<TAB>fragment file"
                            "[<TAB>options]")
        if len(f) == 7:
            why = cg_option_error(f[6])
            if why:
                raise PackError(f"{at}: {why}")
        shader, pass_, kws = f[1], f[2], f[3]
        if not shader or len(shader) > 256 or shader != shader.strip(" "):
            raise PackError(f"{at}: bad shader name {shader!r}")
        if not re.fullmatch(r"0|[1-9][0-9]{0,2}", pass_) or int(pass_) > 255:
            raise PackError(f"{at}: pass {pass_!r} is not a number from 0 to 255")
        keywords = [] if kws == "-" else kws.split(" ")
        if not all(CG_KEYWORD.fullmatch(k) for k in keywords) or len(set(keywords)) != len(keywords):
            raise PackError(f"{at}: bad keyword list {kws!r} (names separated by one space, each once, or -)")
        key = (shader, int(pass_), tuple(sorted(keywords)))
        if key in seen:
            raise PackError(f"{at}: a second program for {shader} pass {pass_} with the same keywords")
        seen.add(key)
        for name in f[4:6]:
            if (not CG_NAME.fullmatch(name) or len(name) > 200 or any(x in (".", "..") for x in name.split("/"))
                    or name == CG_MANIFEST):
                raise PackError(f"{at}: {name!r} is not a plain relative file name (or is {CG_MANIFEST})")
            if name in files:
                continue
            path = (folder / name).resolve()
            if folder not in path.parents or not path.is_file():
                raise PackError(f"{at}: {name} is not a file inside {folder}")
            src = path.read_bytes()
            if len(src) > CG_MAX_SOURCE or b"\0" in src or not src.strip(b" \t\r\n"):
                raise PackError(f"{at}: {name} is empty, holds a NUL byte or is over 256 KiB")
            files[name] = path
        props = cg_vertex_props(f[6]) if len(f) == 7 else []
        if props:
            vsrc, fsrc = files[f[4]].read_bytes(), files[f[5]].read_bytes()
            if not cg_mentions(vsrc, CG_VERTEX_PROPS_DEFINE):
                raise PackError(f"{at}: {f[4]} has vertex_props but never tests {CG_VERTEX_PROPS_DEFINE}")
            for n in props:
                if cg_mentions(fsrc, n):
                    raise PackError(f"{at}: vertex_props {n}: {f[5]} reads it")
        programs += 1
        if programs > CG_MAX_PROGRAMS:
            raise PackError(f"{where}: more than {CG_MAX_PROGRAMS} programs")
    if not header:
        raise PackError(f"{where}: {manifest.name} has no {CG_HEADER!r} line")
    return list(files.items())


def cg_digest(entries):
    """The fingerprint of a game's Cg programs as a package and a VPK carry them under cg/: SHA-256 over each (name,
    bytes), the manifest as cg-programs.txt, in name order. The package stage records it, and the vpk stage and the web
    exporter compare it with the pack's files as they are now (cg_programs_digest), so editing or adding a Cg file
    makes them refuse a package made before, without touching the pack's digest (and the recovered IL with it)."""
    h = hashlib.sha256()
    for name, data in sorted(entries):
        h.update(f"{name}\0{len(data)}\0".encode("utf-8"))
        h.update(data)
    return h.hexdigest()


def cg_programs_digest(manifest, where="vita.cg_programs"):
    """cg_digest of the manifest at `manifest` and the files it names, as they are now (PackError if it's invalid)."""
    files = cg_program_files(manifest, where)
    return cg_digest([(CG_MANIFEST, Path(manifest).read_bytes())] + [(n, Path(f).read_bytes()) for n, f in files])


def content_digest(pack):
    """SHA-256 over the manifest's bytes and, in order, each file it lists with what it is: the pack's identity for
    the build's provenance records (build.py). Moving the pack or its toolchain doesn't change it; editing a rule,
    a pass, the gate list or a replacement source does."""
    h = hashlib.sha256()

    def add(role, data):
        h.update(f"{role}\0{len(data)}\0".encode("utf-8"))
        h.update(data)

    add("manifest", pack.manifest.read_bytes())
    for f in pack.rules:
        add("rule", f.read_bytes())
    for f in pack.pass_sources:
        add("pass", f.read_bytes())
    if pack.gate:
        add("gate", pack.gate.read_bytes())
    for a in pack.assemblies:
        if a.replacement:
            for f in a.replacement.sources:
                add(f"replacement {a.name}", f.read_bytes())
    return h.hexdigest()


def load(path, env=None):
    env = os.environ if env is None else env
    path = Path(path)
    manifest = path / MANIFEST if path.is_dir() else path
    if not manifest.is_file():
        raise PackError(f"no {MANIFEST} at {path}")
    try:
        data = json.loads(manifest.read_text(encoding="utf-8"), object_pairs_hook=_no_duplicates)
    except ValueError as e:
        raise PackError(f"{manifest}: {e}")
    except PackError as e:
        raise PackError(f"{manifest}: {e}")
    pack = Pack()
    pack.env = env
    pack.manifest = manifest.resolve()
    pack.dir = pack.manifest.parent
    _take(data, "pack", ["format", "name", "game", "assemblies"],
          ["toolchain", "rules", "pass_sources", "gate", "vita", "keep_ui_toolkit"])
    if type(data["format"]) is not int or data["format"] != FORMAT:
        raise PackError(f"pack.format: {data['format']!r}; this Radical reads format {FORMAT}, an integer")
    pack.name = _str(data, "name", "pack")
    if "keep_ui_toolkit" in data:
        if type(data["keep_ui_toolkit"]) is not bool:
            raise PackError("pack.keep_ui_toolkit: expected a boolean")
        pack.keep_ui_toolkit = data["keep_ui_toolkit"]

    if not isinstance(data["game"], dict):
        raise PackError("game: expected an object")
    if "steam_api" in data["game"]:
        raise PackError("game.steam_api: Radical is store-agnostic and does not check steam_api64.dll; remove "
                        "game.steam_api from game-pack.json (docs/game-pack.md)")
    scripting = _str(data["game"], "scripting", "game") if "scripting" in data["game"] else "il2cpp"
    if scripting not in SCRIPTING_MODES:
        raise PackError(f"game.scripting: {scripting!r} is not one of {', '.join(SCRIPTING_MODES)}")
    pack.scripting = scripting
    if scripting == "mono":
        game = _take(data["game"], "game", ["managed_dir", "builds"], ["install", "scripting", "binary"])
        if "install" in game:
            pack.install_value = _str(game, "install", "game")
        if "binary" in game:
            pack.binary = _relative(_str(game, "binary", "game"), "game.binary")
        pack.managed_dir = _relative(_str(game, "managed_dir", "game"), "game.managed_dir")
        pack.data = _mono_data_folder(pack.managed_dir, "game.managed_dir")
        if not isinstance(game["builds"], list) or not game["builds"]:
            raise PackError("game.builds: expected a non-empty list")
        for i, b in enumerate(game["builds"]):
            w = f"game.builds[{i}]"
            _take(b, w, ["name"], ["files", "binary"])
            file_hashes = {}
            seen_lower = {}

            def add_hash(rel_path, digest, loc):
                if not isinstance(digest, str) or not HEX64.fullmatch(digest):
                    raise PackError(f"{loc}: must be SHA-256 in lower-case hex")
                rel_posix = rel_path.as_posix()
                low = rel_posix.lower()
                if low in seen_lower:
                    raise PackError(f"{w}: {rel_posix} and {seen_lower[low]} name the same file")
                seen_lower[low] = rel_posix
                file_hashes[rel_posix] = digest

            if "binary" in b:
                if pack.binary is None:
                    raise PackError(f"{w}.binary: game.binary must be set when a build hashes binary")
                add_hash(pack.binary, b["binary"], f"{w}.binary")
            if "files" in b:
                files_obj = b["files"]
                if not isinstance(files_obj, dict) or not files_obj:
                    raise PackError(f"{w}.files: expected a non-empty object of relative path to SHA-256")
                for rel_str, digest in files_obj.items():
                    if not isinstance(rel_str, str) or not rel_str:
                        raise PackError(f"{w}.files: expected non-empty relative path strings")
                    rel_path = _relative(rel_str, f"{w}.files")
                    add_hash(rel_path, digest, f"{w}.files[{rel_str!r}]")
            if not file_hashes:
                raise PackError(f"{w}: missing files")
            key = tuple(sorted(file_hashes.items()))
            if key in pack.builds:
                raise PackError(f"{w}: the same hashes as {pack.builds[key]}")
            pack.builds[key] = _str(b, "name", w)
    else:
        game = _take(data["game"], "game", ["binary", "metadata", "builds"], ["install", "scripting"])
        if "install" in game:
            pack.install_value = _str(game, "install", "game")
        pack.binary = _relative(_str(game, "binary", "game"), "game.binary")
        pack.metadata = _relative(_str(game, "metadata", "game"), "game.metadata")
        pack.data = _data_folder(pack.metadata, "game.metadata")
        if not isinstance(game["builds"], list) or not game["builds"]:
            raise PackError("game.builds: expected a non-empty list")
        for i, b in enumerate(game["builds"]):
            w = f"game.builds[{i}]"
            _take(b, w, ["name", "binary", "metadata"])
            key = (_str(b, "binary", w), _str(b, "metadata", w))
            if not all(HEX64.fullmatch(h) for h in key):
                raise PackError(f"{w}: binary and metadata must be SHA-256 in lower-case hex")
            if key in pack.builds:
                raise PackError(f"{w}: the same hashes as {pack.builds[key]}")
            pack.builds[key] = _str(b, "name", w)

    tc = data.get("toolchain", {})
    _take(tc, "toolchain", [], TOOLS)
    for k in TOOLS:
        if k in tc:
            pack.toolchain_values[k] = _str(tc, k, "toolchain")

    pack.rules = [f for g in _strs(data, "rules", "pack") for f in _glob(pack, g, env, "rules")]
    pack.pass_sources = [f for g in _strs(data, "pass_sources", "pack") for f in _glob(pack, g, env, "pass_sources")]
    if "gate" in data:
        pack.gate = _path(pack, _str(data, "gate", "pack"), env, "gate")
        if not pack.gate.is_file():
            raise PackError(f"gate: {pack.gate} is not a file")

    if not isinstance(data["assemblies"], list) or not data["assemblies"]:
        raise PackError("assemblies: expected a non-empty list")
    seen = {}
    for i, a in enumerate(data["assemblies"]):
        w = f"assemblies[{i}]"
        _take(a, w, ["name"], ["rules", "passes", "forbid", "forbid_native", "replacement"])
        name = _str(a, "name", w)
        _names([name], ASSEMBLY, f"{w}.name", "an assembly name (one file name, without .dll)")
        if name.lower().endswith(".dll"):
            raise PackError(f"{w}.name: {name} is a file name; give the assembly's name, without .dll")
        if name.lower() in seen:
            raise PackError(f"{w}: {name} is listed twice" + ("" if seen[name.lower()] == name else f" (as {seen[name.lower()]})"))
        seen[name.lower()] = name
        rules = _str(a, "rules", w) if "rules" in a else None
        if rules is not None and rules != "*" and not RULE_PREFIX.fullmatch(rules):
            raise PackError(f"{w}.rules: {rules!r} is not \"*\" or a rule-name prefix (letters, digits, _)")
        passes = _strs(a, "passes", w)
        for p in passes:
            if not PASS.fullmatch(p):
                raise PackError(f"{w}.passes: {p!r} is not a class name")
        forbid = _names(_strs(a, "forbid", w), ASSEMBLY, f"{w}.forbid", "an assembly name")
        native = _names(_strs(a, "forbid_native", w), NATIVE, f"{w}.forbid_native", "a native module name prefix")
        repl = None
        if "replacement" in a:
            r = _take(a["replacement"], f"{w}.replacement", ["sources", "references"],
                      ["bound_by", "unsafe", "new_assembly"])
            sources = [f for g in _strs(r, "sources", f"{w}.replacement") for f in _glob(pack, g, env, f"{w}.replacement.sources")]
            refs = _names(_strs(r, "references", f"{w}.replacement"), REFERENCE, f"{w}.replacement.references",
                          "a .dll file name")
            if not sources or not refs:
                raise PackError(f"{w}.replacement: needs sources and references")
            bound = _names(_strs(r, "bound_by", f"{w}.replacement"), ASSEMBLY, f"{w}.replacement.bound_by",
                           "an assembly name")
            unsafe = r.get("unsafe", False)
            if type(unsafe) is not bool:
                raise PackError(f"{w}.replacement.unsafe: expected a boolean")
            new_asm = r.get("new_assembly", False)
            if type(new_asm) is not bool:
                raise PackError(f"{w}.replacement.new_assembly: expected a boolean")
            repl = Replacement(sources, refs, bound, unsafe=unsafe, new_assembly=new_asm)
        pack.assemblies.append(Assembly(name, rules, passes, forbid, native, repl))
        if name.lower() in (f.lower() for f in forbid):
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
    if pack.is_mono:
        managed_prefix = pack.managed_dir.as_posix().lower() + "/"
        required_managed = [a.name for a in pack.assemblies if not (a.replacement and a.replacement.new_assembly)]
        for key, bname in pack.builds.items():
            pinned_lower = {rel.lower() for rel, _ in key}
            pinned_managed = [rel for rel, _ in key if rel.lower().startswith(managed_prefix) and rel.lower().endswith(".dll")
                              and "/" not in rel[len(managed_prefix):]]
            if not pinned_managed:
                raise PackError(f"game.builds ({bname}): Mono builds must pin Managed/*.dll inputs in files")
            missing_pins = [n for n in required_managed if (managed_prefix + n.lower() + ".dll") not in pinned_lower]
            if missing_pins:
                raise PackError(f"game.builds ({bname}): Mono build must pin every non-replaced pack assembly in files "
                                f"(missing {', '.join(missing_pins)})")
    if "vita" in data:
        v = _take(data["vita"], "vita", ["title_id", "title", "data", "platform"],
                  ["short_title", "texture_pack", "texture_pack_sha256", "texture_subst_sha256",
                   "data_stage_sha256", "gc_time_slice_ms", "cg_programs", "env"])
        tid, title, where = _str(v, "title_id", "vita"), _str(v, "title", "vita"), _str(v, "data", "vita")
        plat = _str(v, "platform", "vita")
        if plat not in VITA_PLATFORMS:
            raise PackError(f"vita.platform: {plat!r} is not one of {', '.join(VITA_PLATFORMS)}")
        if not TITLE_ID.fullmatch(tid):
            raise PackError(f"vita.title_id: {tid!r} is not four capital letters and five digits")
        if any(ord(c) < 32 or ord(c) == 0x7F or c == ";" for c in title) or len(title.encode("utf-8")) > VITA_TITLE_MAX_BYTES:
            raise PackError(f"vita.title: one line of at most {VITA_TITLE_MAX_BYTES} UTF-8 bytes, without ';' or control characters")
        short_title = _str(v, "short_title", "vita") if "short_title" in v else None
        if short_title is not None and (
            any(ord(c) < 32 or ord(c) == 0x7F or c == ";" for c in short_title)
            or len(short_title.encode("utf-8")) > VITA_TITLE_MAX_BYTES
        ):
            raise PackError(f"vita.short_title: one line of at most {VITA_TITLE_MAX_BYTES} UTF-8 bytes, without ';' or control characters")
        if not VITA_DIR.fullmatch(where) or ".." in where.split("/"):
            raise PackError(f"vita.data: {where!r} is not a folder on the Vita's storage (ux0:radical-data/<game>/Data)")
        if not where.startswith(VITA_ROOT):
            raise PackError(f"vita.data: {where!r} is not inside {VITA_ROOT} (a safe eboot can't open ux0:app or the "
                            "system's folders)")
        tp = _str(v, "texture_pack", "vita") if "texture_pack" in v else None
        if tp is not None and (not VITA_DIR.fullmatch(tp) or ".." in tp.split("/") or "/" not in tp):
            raise PackError(f"vita.texture_pack: {tp!r} is not a file in a folder on the Vita's storage "
                            "(ux0:radical-data/<game>/texture-pack/manifest.bin)")
        if tp is not None and not tp.startswith(VITA_ROOT):
            raise PackError(f"vita.texture_pack: {tp!r} is not inside {VITA_ROOT} (a safe eboot can't open ux0:app or "
                            "the system's folders)")
        gc = v.get("gc_time_slice_ms")
        if gc is not None and (isinstance(gc, bool) or not isinstance(gc, int) or not 0 <= gc <= 100):
            raise PackError(f"vita.gc_time_slice_ms: {gc!r} is not a whole number of ms from 0 (the GC stops the world) "
                            "to 100")
        cg, cg_files = None, []
        if "cg_programs" in v:
            cg = _path(pack, _str(v, "cg_programs", "vita"), env, "vita.cg_programs")
            cg_files = cg_program_files(cg)
        vita_env = validate_vita_env(v["env"]) if "env" in v else {}
        def _opt_sha256(field):
            if field not in v:
                return None
            val = _str(v, field, "vita").lower()
            if not HEX64.fullmatch(val):
                raise PackError(f"vita.{field}: {val!r} is not 64 hex digits")
            return val
        pack.vita = Vita(
            tid, title, where, plat, tp, gc, short_title=short_title, cg_programs=cg, cg_files=cg_files,
            env=vita_env,
            data_stage_sha256=_opt_sha256("data_stage_sha256"),
            texture_subst_sha256=_opt_sha256("texture_subst_sha256"),
            texture_pack_sha256=_opt_sha256("texture_pack_sha256"),
        )
    if any(a.passes for a in pack.assemblies) and not pack.pass_sources:
        raise PackError("an assembly names passes, but pass_sources lists no file")
    pack.digest = content_digest(pack)
    return pack


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    try:
        p = load(sys.argv[1])
        install = p.install()
    except PackError as e:
        sys.exit(f"bad game pack: {e}")
    print(f"{p.name}: {p.manifest}")
    print(f"  content sha256 {p.digest}")
    print(f"  game: {install or '(no default install)'}; {len(p.builds)} known build(s): {', '.join(p.builds.values())}")
    if p.is_mono:
        print(f"  scripting: mono; managed_dir: {p.managed_dir}" + (f"; binary: {p.binary}" if p.binary else ""))
    else:
        print(f"  checked: {p.binary}, {p.metadata}")
    print(f"  toolchain: {', '.join(sorted(p.toolchain_values)) or 'none'}")
    print(f"  {len(p.rules)} rule files, {len(p.pass_sources)} pass files, gate list: {p.gate or 'none'}"
          + ("; keep_ui_toolkit: true" if p.keep_ui_toolkit else ""))
    if p.vita:
        print(f"  vita: {p.vita.title_id} \"{p.vita.title}\""
              + (f" (short \"{p.vita.short_title}\")" if p.vita.short_title else "")
              + f", data {p.vita.data}, Application.platform {p.vita.platform}"
              + (f", texture pack {p.vita.texture_pack}" if p.vita.texture_pack else "")
              + (f", {len(p.vita.cg_files)} Cg files from {p.vita.cg_programs}" if p.vita.cg_programs else "")
              + (f", GC time slice {p.vita.gc_time_slice_ms} ms" if p.vita.gc_time_slice_ms is not None else "")
              + (f", env {', '.join(f'{k}={val}' for k, val in p.vita.env.items())}" if p.vita.env else ""))
    for a in p.assemblies:
        extra = f"replaced by {len(a.replacement.sources)} files" if a.replacement else ""
        print(f"  {a.name}: rules {a.rules or 'none'}; passes {', '.join(a.passes) or 'none'}; "
              f"forbids {', '.join(a.forbid) or 'nothing'} {extra}".rstrip())


if __name__ == "__main__":
    main()
