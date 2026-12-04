"""A content-keyed object cache shared by every checkout and worktree on a machine (dn2cpp PC builds).

The key is the SHA-256 of everything that decides an object's bytes: the compiler's identity, the flags (without
include paths, which differ between worktrees), the target, a digest of the headers' contents, and the source's
contents. Entries live in <root>/<key[:2]>/<key>.o. A fetch copies the entry out and touches it; a store writes a
temporary file beside the entry and renames it into place, so builds running at the same time never see a partial
entry (two builds storing the same key write the same bytes; the last rename wins). prune() deletes the least
recently used entries until the cache is under its cap.

Where it lives: RADICAL_OBJ_CACHE, else the local config's "obj_cache" (docs/local-config.md), else
%LOCALAPPDATA%\\radical\\cache\\dn2cpp-obj on Windows or ${XDG_CACHE_HOME:-~/.cache}/radical/dn2cpp-obj elsewhere.
RADICAL_OBJ_CACHE=off turns it off. The cap: RADICAL_OBJ_CACHE_GB, else the config's "obj_cache_gb", else 20 GiB.
"""

import hashlib
import os
import shutil
import time
import uuid
from pathlib import Path

DEFAULT_GB = 20


def default_root(env=None):
    env = os.environ if env is None else env
    if os.name == "nt" and env.get("LOCALAPPDATA"):
        return Path(env["LOCALAPPDATA"]) / "radical" / "cache" / "dn2cpp-obj"
    base = env.get("XDG_CACHE_HOME") or str(Path.home() / ".cache")
    return Path(base) / "radical" / "dn2cpp-obj"


def from_settings(env=None, config=None):
    """The cache the environment and local config ask for, or None when it is turned off."""
    env = os.environ if env is None else env
    config = config or {}
    where = env.get("RADICAL_OBJ_CACHE") or config.get("obj_cache") or ""
    if where.lower() in ("off", "0", "none"):
        return None
    root = Path(where) if where else default_root(env)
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


class ObjCache:
    def __init__(self, root, max_bytes):
        self.root = Path(root)
        self.max_bytes = max_bytes
        self.hits = 0
        self.stores = 0

    def path(self, k):
        return self.root / k[:2] / f"{k}.o"

    def fetch(self, k, dest):
        """Copies the entry for k to dest; False if there is none."""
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
        """Puts a copy of src under k: written beside the entry, then renamed into place."""
        dst = self.path(k)
        try:
            dst.parent.mkdir(parents=True, exist_ok=True)
            tmp = dst.parent / f".{dst.name}.{os.getpid()}.{uuid.uuid4().hex}.tmp"
            shutil.copyfile(src, tmp)
            os.replace(tmp, dst)
            self.stores += 1
        except OSError:
            pass  # a cache that can't be written is only slower

    def prune(self):
        """Deletes the least recently used entries until the cache holds at most 80 % of its cap (once it is over
        the cap), and temporary files left by builds that died. Returns the bytes removed."""
        if not self.root.is_dir():
            return 0
        entries = []
        total = 0
        removed = 0
        for f in self.root.glob("*/*"):
            try:
                st = f.stat()
            except OSError:
                continue
            if f.name.endswith(".tmp"):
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
