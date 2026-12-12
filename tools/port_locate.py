"""How a game port's tools find Radical and the port's other checkouts, and check that the Radical found is one they can
use. Taken from xob0t/t2d-radical's and xob0t/rubinite-radical's scripts/locate.py (both MIT), which each carried a
copy of it.

A port keeps a small scripts/locate.py that finds Radical's checkout, loads this file from it and describes itself:

    import importlib.util, os, sys
    from pathlib import Path

    REPO = Path(__file__).resolve().parents[1]
    WORK = REPO / "work"
    API = {"pipeline": 4, "run_harness": 3, "vita_target": 10, "port_helpers": 1}

    def _radical_root():
        given = os.environ.get("RADICAL_ROOT") or os.environ.get("RADICAL")
        if given:
            return Path(given).resolve()
        for parent in REPO.parents:
            for cand in (parent / "radical", parent / "projects" / "radical"):
                if (cand / "tools" / "recovered" / "build.py").is_file():
                    return cand.resolve()
        sys.exit(f"can't find radical: set RADICAL_ROOT to its checkout (looked next to {REPO} and in each "
                 "parent's projects/)")

    _file = _radical_root() / "tools" / "port_locate.py"
    if not _file.is_file():
        sys.exit(f"{_file.parents[1]} has no tools/port_locate.py: it is older than the Radical this repo needs; "
                 "update it")
    _spec = importlib.util.spec_from_file_location("port_locate", _file)
    port_locate = importlib.util.module_from_spec(_spec)
    _spec.loader.exec_module(port_locate)

    LOCATOR = port_locate.Locator(REPO, API, checkouts=[
        port_locate.Checkout("t2d-no-fate-vita", env="T2D_PORT", aliases=("T2D_VITA_PORT",),
                             marker="tools/downgrade/repairs/Engine.cs")])
    radical, radical_tools, sources = LOCATOR.radical, LOCATOR.radical_tools, LOCATOR.sources
    git_revision, exe_status = port_locate.git_revision, port_locate.exe_status

    def port():
        return LOCATOR.checkout("t2d-no-fate-vita")

The bootstrap's own search only picks the checkout; Locator.radical() then checks it as below, and reports RADICAL
set beside a different RADICAL_ROOT. Loading the file by path, not by putting Radical's tools/ on sys.path, keeps
Radical's tool folders (coverage, audio, ...) from shadowing installed packages.

What Locator does:
- Radical (xob0t/radical): RADICAL_ROOT, or else a checkout named `radical` found by going up from the port's repo and
  trying <folder>/radical and <folder>/projects/radical, so a worktree under <base>/worktrees/<port>/<name> or
  <projects>/<port>/.claude/worktrees/<name> finds <base>/projects/radical. RADICAL is a deprecated alias of
  RADICAL_ROOT: taken with a warning when RADICAL_ROOT isn't set, and an error when both name different checkouts.
- Each other checkout the port names (Checkout): its variable, its deprecated aliases (the same rules), or else a
  folder of its name found the same way. A required one that can't be found is an error; an optional one is None.
- A checkout counts only if it holds the file that marks it, so a worktree folder of the same name isn't taken for it.
- Before a tool uses Radical: Radical's tools/api.json must have each API version the tool needs equal to the port's
  (`API`); it is "written for" that version. Radical's build/radical.exe must be up to date with that checkout's
  sources (`ninja -n` in build/ has nothing to do; without ninja or build.ninja, newer than every source in runtime/
  and hosts/). It prints which checkout it took, its git revision and its versions to stderr, once per process.

Every failure raises LocateError, a SystemExit whose code is the message: a script stops with it printed, and a test
can catch it.
"""

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

RADICAL_MARKER = "tools/recovered/build.py"
RADICAL_ENV = "RADICAL_ROOT"
RADICAL_ALIASES = ("RADICAL",)
# Which API a tools/<subdir> folder is covered by (Radical's tools/api.json); any other folder is "pipeline".
TOOL_APIS = {"coverage": "run_harness", "recovered": "pipeline", "scene-cuts": "scene_cuts"}


class LocateError(SystemExit):
    """A checkout that can't be found or can't be used. SystemExit, so a script stops with the message printed."""

    def __str__(self):
        return str(self.code)


class Checkout:
    """A checkout a port's tools use besides Radical: found by `env` (or a deprecated alias in `aliases`), else by a
    folder named `name` beside the port's repo or one of its parents (and in their projects/). It counts only if it
    holds `marker`, a file path relative to it. required=False: None when it can't be found."""

    def __init__(self, name, env, marker, aliases=(), required=True):
        self.name = name
        self.env = env
        self.marker = marker
        self.aliases = tuple(aliases)
        self.required = required


def git_revision(path):
    """The checkout's HEAD, with "+changes" if its tracked files differ from it; None if git can't say."""
    if path is None:
        return None
    try:
        rev = subprocess.run(["git", "-C", str(path), "rev-parse", "--short=12", "HEAD"], capture_output=True,
                             text=True, timeout=30).stdout.strip()
        dirty = subprocess.run(["git", "-C", str(path), "status", "--porcelain", "--untracked-files=no"],
                               capture_output=True, text=True, timeout=30).stdout.strip()
    except (OSError, subprocess.TimeoutExpired):
        return None
    return (rev + ("+changes" if dirty else "")) if rev else None


def radical_api(root, want=None):
    """Radical's tools/api.json as a dict. LocateError if there is none (a Radical older than the game-pack pipeline)
    or it isn't JSON. want: the port's versions, named in the message."""
    f = Path(root) / "tools" / "api.json"
    if not f.is_file():
        needs = ", ".join(f"{k} {v}" for k, v in sorted((want or {}).items()))
        raise LocateError(f"{root} has no tools/api.json: it is older than the Radical this repo needs"
                          + (f" ({needs})" if needs else "") + "; update it")
    try:
        api = json.loads(f.read_text(encoding="utf-8"))
    except ValueError as e:
        raise LocateError(f"{f}: {e}")
    if not isinstance(api, dict):
        raise LocateError(f"{f}: not a JSON object")
    return api


def check_api(root, needs, want):
    """Radical's api.json, after checking that for each key in needs it has the version in want. A key the port
    doesn't list in want is a bug in the port (LocateError too)."""
    api = radical_api(root, want)
    for k in needs:
        if k not in want:
            raise LocateError(f"this repo's locate.py names no {k} API version; add it to API")
        if api.get(k) != want[k]:
            have = api.get(k)
            raise LocateError(f"Radical at {root} has {k} API {'none' if have is None else have}; this repo is "
                              f"written for {want[k]}. Use a Radical checkout of that version, or update this repo")
    return api


def exe_status(root):
    """(up to date, why) for Radical's build/radical.exe against its checkout's sources: `ninja -n` in build/ must
    have no work to do. Without a build/build.ninja or ninja, the exe's time is compared with the newest source's."""
    root = Path(root)
    exe = root / "build" / "radical.exe"
    if not exe.is_file():
        return False, f"no {exe}: build Radical (cmake -G Ninja -B build && cmake --build build)"
    ninja = shutil.which("ninja")
    if ninja and (root / "build" / "build.ninja").is_file():
        try:
            r = subprocess.run([ninja, "-C", str(root / "build"), "-n"], capture_output=True, text=True, timeout=120)
        except (OSError, subprocess.TimeoutExpired) as e:
            return False, f"ninja -n in {root / 'build'} failed ({e})"
        if r.returncode != 0:
            return False, f"ninja -n in {root / 'build'} failed: {(r.stdout + r.stderr).strip().splitlines()[-1:]}"
        if "no work to do" in r.stdout:
            return True, "up to date (ninja -n: no work to do)"
        steps = [line for line in r.stdout.splitlines() if line.startswith("[")]
        return False, f"{exe} is older than its sources: ninja -n in {root / 'build'} would run {len(steps)} steps"
    newest = max((f.stat().st_mtime for d in ("runtime", "hosts") if (root / d).is_dir()
                  for f in (root / d).rglob("*") if f.is_file() and f.suffix in (".cpp", ".h", ".c", ".cmake")),
                 default=0)
    newest = max([newest] + [(root / f).stat().st_mtime for f in ("CMakeLists.txt",) if (root / f).is_file()])
    if exe.stat().st_mtime < newest:
        return False, f"{exe} is older than a source in runtime/ or hosts/ (no ninja to ask)"
    return True, "newer than every source in runtime/ and hosts/ (no ninja to ask)"


class Locator:
    """A port's view of Radical and its other checkouts. repo: the port's repo root. api: {key: version} the port is
    written for (keys of Radical's tools/api.json). checkouts: [Checkout]. env: the environment (default os.environ);
    stream: where the checkout report and deprecation warnings go (default stderr)."""

    def __init__(self, repo, api, checkouts=(), env=None, stream=None):
        self.repo = Path(repo).resolve()
        self.api = dict(api)
        self.checkouts = {c.name: c for c in checkouts}
        self.env = os.environ if env is None else env
        self.stream = stream
        self._reported = set()

    def _say(self, text):
        print(text, file=self.stream if self.stream is not None else sys.stderr, flush=True)

    def from_env(self, var, aliases, what):
        """(value, variable) for a checkout the environment names, or (None, None). A deprecated alias is taken with a
        warning when var isn't set; an alias naming another checkout than var is an error."""
        value = self.env.get(var) or None
        for old in aliases:
            old_value = self.env.get(old)
            if not old_value:
                continue
            if value and Path(value).resolve() != Path(old_value).resolve():
                raise LocateError(f"{var}={value} and {old}={old_value} name two {what} checkouts. {old} is a "
                                  f"deprecated alias of {var}: unset it")
            if not value:
                if old not in self._reported:
                    self._reported.add(old)
                    self._say(f"{old} is deprecated: set {var} to the {what} checkout instead")
                return old_value, old
        return (value, var) if value else (None, None)

    def find(self, name, var, marker, aliases=(), required=True, what=None):
        """The checkout: the environment's (it must hold marker), else a folder `name` holding marker beside the repo
        or one of its parents, or in their projects/. None if not found and not required."""
        given, used = self.from_env(var, aliases, what or name)
        if given:
            p = Path(given).resolve()
            if not (p / marker).is_file():
                raise LocateError(f"{used}={given}: no {marker} there")
            return p
        for parent in self.repo.parents:
            for cand in (parent / name, parent / "projects" / name):
                if (cand / marker).is_file():
                    return cand.resolve()
        if not required:
            return None
        raise LocateError(f"can't find {name}: set {var} to its checkout (looked next to {self.repo} and in each "
                          "parent's projects/)")

    def radical_root(self):
        """Radical's checkout, found but not checked."""
        return self.find("radical", RADICAL_ENV, RADICAL_MARKER, RADICAL_ALIASES, what="Radical")

    def radical(self, needs=("pipeline",), exe=True, root=None):
        """Radical's root, checked: the API versions in needs, and (exe) that build/radical.exe is current. root: this
        checkout instead of the one found. Prints which checkout it is, once per process."""
        if root is not None:
            root = Path(root).resolve()
            if not (root / RADICAL_MARKER).is_file():
                raise LocateError(f"{root}: no {RADICAL_MARKER} there")
        else:
            root = self.radical_root()
        checked = tuple(needs)
        if "port_helpers" in self.api and "port_helpers" not in checked:
            checked = (*checked, "port_helpers")
        api = check_api(root, checked, self.api)
        status = ""
        if exe:
            ok, why = exe_status(root)
            if not ok:
                raise LocateError(f"Radical at {root}: {why}. Rebuild it: cmake --build {root / 'build'}")
            status = f"; build/radical.exe {why}"
        if root not in self._reported:
            self._reported.add(root)
            versions = ", ".join(f"{k} API {api.get(k)}" for k in sorted(self.api))
            self._say(f"radical: {root} (git {git_revision(root) or 'unknown'}, {versions}{status})")
        return root

    def radical_tools(self, *subdirs, exe=True, needs=None):
        """Puts Radical's tools/<subdir> folders on sys.path (for `import common`, `import build` and so on) and returns
        Radical's root, checked as radical() says: the API each folder is covered by (TOOL_APIS), plus any in needs."""
        merged = sorted({TOOL_APIS.get(s, "pipeline") for s in subdirs} | set(needs or ()))
        root = self.radical(needs=tuple(merged), exe=exe)
        for s in subdirs:
            path = str(root / "tools" / s)
            if path not in sys.path:
                sys.path.insert(0, path)
        return root

    def checkout(self, name, required=None):
        """One of the port's other checkouts, by its Checkout name. required: overrides the Checkout's."""
        c = self.checkouts.get(name)
        if c is None:
            raise LocateError(f"this repo's locate.py names no checkout {name}")
        return self.find(c.name, c.env, c.marker, c.aliases, c.required if required is None else required)

    def game(self, var, default):
        """The game's install folder: the environment's var, else default (a path, or a list of candidates: the first
        that is a folder, else the first). Not checked: build.py checks the install against the pack's builds."""
        given = self.env.get(var)
        if given:
            return Path(given).resolve()
        candidates = [Path(d) for d in (default if isinstance(default, (list, tuple)) else [default])]
        if not candidates:
            raise LocateError(f"no default path given for {var}")
        return next((c for c in candidates if c.is_dir()), candidates[0])

    def sources(self, repo_name=None):
        """What a build or run here used, for its record: this repo's revision, Radical's (path, git and api.json) and
        each other checkout's that is found (path and git)."""
        root = self.radical_root()
        info = {repo_name or self.repo.name: git_revision(self.repo),
                "radical": {"path": str(root), "git": git_revision(root), "api": radical_api(root, self.api)}}
        for c in self.checkouts.values():
            p = self.checkout(c.name)
            if p is not None:
                info[c.name] = {"path": str(p), "git": git_revision(p)}
        return info
