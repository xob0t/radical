"""A content-keyed object cache shared by every checkout and worktree on a machine (dn2cpp PC builds).

A unit's object depends on the compiler, the flags, the unit's own contents and the contents of every file the
compiler read for it. The first three make the unit's base key (key()); the files are only known once it has been
compiled, from its depfile (-MMD), so for each base key the cache keeps a manifest: the variants compiled so far,
each a list of dependencies (by label: a path below a root the build names, so worktrees share them) with the
SHA-256 of their contents, and the key of the object they gave. lookup() returns the object of the variant whose
dependencies all still hash the same here; record() stores a new one (as ccache's direct mode does).

Entries live in <root>/radical-dn2cpp-obj/<key[:2]>/<key>.o and <base[:2]>/<base>.json, in a directory the cache
created itself and marked with a .radical-objcache file: a configured root that is a shared folder is never
written outside that directory, and prune() deletes nothing but this cache's own entries and temporaries. A store
writes a temporary file beside the entry and renames it into place, so builds running at the same time never see
a partial entry. prune() deletes the least recently used entries until the cache is under its cap.

Where it lives: RADICAL_OBJ_CACHE, else the local config's "obj_cache" (docs/local-config.md; environment variables
and ~ are expanded), else %LOCALAPPDATA%\\radical\\cache on Windows or ${XDG_CACHE_HOME:-~/.cache}/radical
elsewhere. RADICAL_OBJ_CACHE=off turns it off. The cap: RADICAL_OBJ_CACHE_GB, else the config's "obj_cache_gb",
else 20 GiB.
"""

import hashlib
import json
import os
import re
import shutil
import threading
import time
import uuid
from pathlib import Path

DEFAULT_GB = 20
SUBDIR = "radical-dn2cpp-obj"
MARKER = ".radical-objcache"
VARIANTS = 4  # per base key: a unit's last few dependency sets (two branches built in turn)

_ENTRY = re.compile(r"[0-9a-f]{64}\.(o|json)")
_TEMP = re.compile(r"\.([0-9a-f]{64})\.(o|json)\.\d+\.[0-9a-f]{32}\.tmp")


def default_root(env=None):
    env = os.environ if env is None else env
    if os.name == "nt" and env.get("LOCALAPPDATA"):
        return Path(env["LOCALAPPDATA"]) / "radical" / "cache"
    base = env.get("XDG_CACHE_HOME") or str(Path.home() / ".cache")
    return Path(base) / "radical"


def expand(where, env):
    """A configured path with $VAR, ${VAR}, %VAR% (from env) and ~ expanded."""
    def var(m):
        name = m.group(1) or m.group(2) or m.group(3)
        return env.get(name, m.group(0))
    where = re.sub(r"\$\{(\w+)\}|\$(\w+)|%(\w+)%", var, where)
    if where.startswith("~"):
        home = env.get("USERPROFILE") or env.get("HOME") or str(Path.home())
        where = home + where[1:]
    return where


def from_settings(env=None, config=None):
    """The cache the environment and local config ask for, or None when it is turned off."""
    env = os.environ if env is None else env
    config = config or {}
    where = str(env.get("RADICAL_OBJ_CACHE") or config.get("obj_cache") or "")
    if where.lower() in ("off", "0", "none"):
        return None
    root = Path(expand(where, env)) if where else default_root(env)
    gb = env.get("RADICAL_OBJ_CACHE_GB") or config.get("obj_cache_gb") or DEFAULT_GB
    try:
        gb = float(gb)
    except (TypeError, ValueError):
        gb = DEFAULT_GB
    return ObjCache(root, int(gb * 2**30))


def key(*parts):
    """SHA-256 over the parts (str or bytes), each length-prefixed so no two lists collide."""
    h = hashlib.sha256()
    for p in parts:
        b = p if isinstance(p, bytes) else str(p).encode("utf-8")
        h.update(len(b).to_bytes(8, "little"))
        h.update(b)
    return h.hexdigest()


def object_key(base, deps):
    """The object a base key gives with these dependencies ([label, sha256] pairs)."""
    return key(base, *[x for d in sorted(deps) for x in d])


def parse_depfile(text):
    """The prerequisites of a Make rule GCC wrote with -MD/-MMD (target: dep dep \\ ...), unescaped."""
    text = text.replace("\\\r\n", " ").replace("\\\n", " ")
    colon = text.find(": ")
    if colon < 0:
        return []
    deps, cur, i, body = [], "", 0, text[colon + 2:]
    while i < len(body):
        c = body[i]
        if c == "\\" and i + 1 < len(body) and body[i + 1] in " #":
            cur += body[i + 1]
            i += 2
            continue
        if c == "$" and body[i + 1:i + 2] == "$":
            cur += "$"
            i += 2
            continue
        if c.isspace():
            if cur:
                deps.append(cur)
            cur = ""
        else:
            cur += c
        i += 1
    if cur:
        deps.append(cur)
    return deps


class Deps:
    """A build's dependency files by label: a path below one of `roots` ([(name, path)], the most specific first)
    is "<name>:<path below it>", any other "abs:<path>". Contents are hashed once per build (thread-safe)."""

    def __init__(self, roots, sha256):
        self.roots = [(n, Path(os.path.normpath(r))) for n, r in roots]
        self.sha256 = sha256
        self.hashes = {}
        self.lock = threading.Lock()

    def label(self, path):
        path = Path(os.path.normpath(path))
        for name, root in self.roots:
            try:
                return f"{name}:{path.relative_to(root).as_posix()}"
            except ValueError:
                pass
        return f"abs:{path.as_posix()}"

    def path(self, label):
        name, _, rest = label.partition(":")
        if name == "abs":
            return Path(rest)
        for n, root in self.roots:
            if n == name:
                return root / rest
        return None

    def sha(self, path):
        k = os.path.normcase(os.path.normpath(path))
        with self.lock:
            if k in self.hashes:
                return self.hashes[k]
        try:
            h = self.sha256(path)
        except OSError:
            h = None
        with self.lock:
            self.hashes[k] = h
        return h

    def current(self, label):
        q = self.path(label)
        return self.sha(q) if q is not None else None

    def from_depfile(self, depfile, cwd, skip=None):
        """[label, sha256] of each file a GCC depfile lists (relative paths from cwd), but `skip`."""
        out, seen = [], set()
        skip = os.path.normcase(os.path.normpath(skip)) if skip else None
        for dep in parse_depfile(Path(depfile).read_text(encoding="utf-8", errors="replace")):
            q = Path(dep)
            if not q.is_absolute():
                q = Path(cwd) / q
            n = os.path.normcase(os.path.normpath(q))
            if n == skip or n in seen:
                continue
            seen.add(n)
            out.append([self.label(q), self.sha(q)])
        return out


class ObjCache:
    def __init__(self, root, max_bytes):
        self.root = Path(root)
        self.dir = self.root / SUBDIR
        self.max_bytes = max_bytes
        self.hits = 0
        self.stores = 0
        self._owned = None

    def owned(self, create=False):
        """True when the cache directory is this cache's (marked). With create, makes and marks it when it doesn't
        exist yet; a directory of that name with other contents and no marker is left alone, and the cache off."""
        if self._owned:
            return True
        if (self.dir / MARKER).is_file():
            self._owned = True
            return True
        if not create:
            return False
        try:
            if self.dir.exists() and any(self.dir.iterdir()):
                return False
            self.dir.mkdir(parents=True, exist_ok=True)
            (self.dir / MARKER).write_text("radical dn2cpp object cache (tools/recovered/objcache.py)\n", encoding="utf-8")
            self._owned = True
        except OSError:
            return False
        return True

    def path(self, k):
        return self.dir / k[:2] / f"{k}.o"

    def manifest_path(self, base):
        return self.dir / base[:2] / f"{base}.json"

    def _write(self, dst, write):
        """write(tmp) beside dst, then renamed into place; the temporary file is removed whatever fails."""
        tmp = dst.parent / f".{dst.name}.{os.getpid()}.{uuid.uuid4().hex}.tmp"
        try:
            dst.parent.mkdir(parents=True, exist_ok=True)
            write(tmp)
            os.replace(tmp, dst)
            return True
        except OSError:
            try:
                tmp.unlink(missing_ok=True)
            except OSError:
                pass
            return False

    def lookup(self, base, current):
        """(object key, dependencies) of the variant of `base` whose dependencies all hash as they do here
        (current(label): the SHA-256 of that file in this build, None when it doesn't exist), or None."""
        if not self.owned():
            return None
        m = self.manifest_path(base)
        try:
            variants = json.loads(m.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return None
        for v in variants if isinstance(variants, list) else []:
            try:
                deps, k = v["deps"], v["obj"]
                if all(current(label) == sha for label, sha in deps) and self.path(k).is_file():
                    try:
                        os.utime(m)
                    except OSError:
                        pass
                    return k, [list(d) for d in deps]
            except (KeyError, TypeError, ValueError):
                continue
        return None

    def fetch(self, k, dest):
        """Copies the entry for k to dest; False if there is none."""
        if not self.owned():
            return False
        src = self.path(k)
        if not src.is_file():
            return False
        tmp = Path(f"{dest}.{uuid.uuid4().hex}.tmp")
        try:
            shutil.copyfile(src, tmp)
            os.replace(tmp, dest)
        except OSError:  # pruned by another build meanwhile, or unreadable: compile instead
            tmp.unlink(missing_ok=True)
            return False
        try:
            os.utime(src)  # recently used: pruned last
        except OSError:
            pass
        self.hits += 1
        return True

    def store(self, k, src):
        """Puts a copy of src under k."""
        if self.owned(create=True) and self._write(self.path(k), lambda tmp: shutil.copyfile(src, tmp)):
            self.stores += 1

    def record(self, base, deps, src):
        """Stores the object src compiled for `base` with these dependencies ([label, sha256] pairs) and adds the
        variant to the base key's manifest. Returns the object key."""
        k = object_key(base, deps)
        self.store(k, src)
        if not self.owned():
            return k
        m = self.manifest_path(base)
        try:
            variants = json.loads(m.read_text(encoding="utf-8"))
            if not isinstance(variants, list):
                variants = []
        except (OSError, ValueError):
            variants = []
        variants = [{"deps": sorted([list(d) for d in deps]), "obj": k}] + \
                   [v for v in variants if isinstance(v, dict) and v.get("obj") != k]
        data = json.dumps(variants[:VARIANTS]).encode("utf-8")
        self._write(m, lambda tmp: tmp.write_bytes(data))
        return k

    def prune(self):
        """Deletes the least recently used entries until the cache holds at most 80 % of its cap (once it is over
        the cap), and temporary files left by builds that died. Only this cache's own files: in its marked
        directory, in a <key[:2]> folder, named as it names them. Returns the bytes removed."""
        if not self.owned():
            return 0
        entries = []
        total = 0
        removed = 0
        for sub in self.dir.iterdir():
            if not (sub.is_dir() and re.fullmatch(r"[0-9a-f]{2}", sub.name)):
                continue
            for f in sub.iterdir():
                t = _TEMP.fullmatch(f.name)
                if not (_ENTRY.fullmatch(f.name) and f.name[:2] == sub.name) and not (t and t.group(1)[:2] == sub.name):
                    continue
                try:
                    st = f.stat()
                except OSError:
                    continue
                if t:
                    # Another build's write in progress is seconds old; a day-old one is litter.
                    if time.time() - st.st_mtime > 86400:
                        f.unlink(missing_ok=True)
                        removed += st.st_size
                    continue
                entries.append((st.st_mtime, st.st_size, f))
                total += st.st_size
        if total <= self.max_bytes:
            return removed
        entries.sort()
        target = int(self.max_bytes * 0.8)
        for _, size, f in entries:
            if total <= target:
                break
            try:
                f.unlink()
                total -= size
                removed += size
            except OSError:
                pass
        return removed
