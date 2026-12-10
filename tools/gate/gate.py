"""A/B an engine change against a base on every registered game's routes, and say PASS, DIFF or FAIL for each.

    python -I tools/gate/gate.py [--candidate WORKTREE|<ref>|<path>] [--base origin/main] [--tier fast|full]
                                 [--games rubinite,t2d,...] [--routes name,...] [--jobs 2] [--colab] [--post <pr>]
    python -I tools/gate/gate.py --list

Each side (base, candidate) gets its own radical.exe, built in the gate's own Radical worktree and cached by the
source trees it is built from, so an unchanged side is never rebuilt. A game whose runtime the port builds (dn2cpp)
gets its GameAssembly built from the port's commit with that side's Radical, cached by the port's tree and the
Radical trees that go into it (runtime/dn2cpp, the pipeline, the dn2cpp patch): when the change doesn't touch them,
both sides run the same GameAssembly. Every route then runs on both sides, hidden, silent, with --frames and the
game's deterministic settings (RADICAL_FIXED_DT, ...), at most --jobs radical.exe at a time, each in an empty folder.

The two runs of a route are compared on: exit code, exception count, the game's trace lines (Rubinite's RUB_DET and
RUB_TRACE), the engine state hash (RADICAL_STATE_HASH=1, <work>/run/state.tsv; tools/state_diff.py), screenshots at
the route's frames byte for byte, and the boss's death frame. The report (report.md, report.json in the run folder)
gives each route PASS, DIFF (both ran, the runs differ; first differing frame) or FAIL (a run failed). Exit 0 only when
every route passes.

The registry is tools/gate/games.json, plus the local config's gate.games (private ports, per-machine entries); the
port checkouts are the local config's gate.ports.<game>, else <folder>/<port> beside Radical's main checkout. See
docs/gate.md. Standard library only.
"""

import argparse
import concurrent.futures as cf
import datetime as dt
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(REPO / "tools"))
import local_config  # noqa: E402

IDLE = 0x00000040 | 0x08000000 if os.name == "nt" else 0  # IDLE_PRIORITY_CLASS | CREATE_NO_WINDOW
EXE = "radical.exe" if os.name == "nt" else "radical"
# Radical's trees a radical.exe is built from, and the ones a port's dn2cpp GameAssembly is built from.
EXE_INPUTS = ("CMakeLists.txt", "runtime", "hosts")
GA_INPUTS = ("runtime/dn2cpp", "runtime/scripting/il2cpp_api.h", "tools/recovered", "tools/dn2cpp-radical",
             "tools/api.json", "tools/port_locate.py")
EXC = re.compile(r"^E .*(exception|Exception)")
STATE = re.compile(r"\bf=(\d+)\s+h=(\S+)")
FRAME = re.compile(r"\bf=(\d+)\b")
SHOT = re.compile(r"shot-(\d+)")


def log(msg):
    print(f"[gate {time.strftime('%H:%M:%S')}] {msg}", flush=True)


def git(cwd, *args, env=None, check=True):
    r = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True, env=env)
    if check and r.returncode:
        raise SystemExit(f"git {' '.join(args)} in {cwd} failed: {r.stderr.strip()}")
    return r.stdout.strip()


def main_checkout(repo):
    return Path(git(repo, "rev-parse", "--path-format=absolute", "--git-common-dir")).parent


# ---------------------------------------------------------------- configuration

def cache_dir(cfg):
    given = local_config.get("gate.cache", config=cfg)
    if given:
        return local_config.expand(given)
    if os.name == "nt":
        return Path(os.environ.get("LOCALAPPDATA") or Path.home() / "AppData" / "Local") / "radical" / "gate-cache"
    return Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "radical" / "gate-cache"


def worktree_root(cfg, checkout):
    """Where the gate keeps its own worktrees: gate.worktrees, else <base>/worktrees when checkouts are in
    <base>/projects, else the gate cache."""
    given = local_config.get("gate.worktrees", config=cfg)
    if given:
        return local_config.expand(given)
    if checkout.parent.name == "projects":
        return checkout.parent.parent / "worktrees"
    return cache_dir(cfg) / "worktrees"


def load_registry(cfg):
    reg = json.loads((HERE / "games.json").read_text(encoding="utf-8"))["games"]
    extra = local_config.get("gate.games", {}, config=cfg) or {}
    for name, entry in extra.items():
        reg[name] = {**reg.get(name, {}), **entry}
    return reg


def port_checkout(cfg, game, entry, radical_main):
    given = local_config.get(f"gate.ports.{game}", config=cfg) or entry.get("port_path")
    p = local_config.expand(given) if given else radical_main.parent / entry["port"]
    if not (p / ".git").exists():
        raise SystemExit(f"{game}: no port checkout at {p}; set gate.ports.{game} in the local config "
                         f"({local_config.path()}, docs/gate.md)")
    return p


def expand_vars(value, ctx):
    return value.format(**ctx) if isinstance(value, str) else value


# ---------------------------------------------------------------- locking

class FileLock:
    """An exclusive lock on a file, released when the process dies (msvcrt / fcntl)."""

    def __init__(self, path):
        self.path = Path(path)
        self.path.parent.mkdir(parents=True, exist_ok=True)

    def __enter__(self):
        self.f = open(self.path, "a+b")
        waited = False
        while True:
            try:
                if os.name == "nt":
                    import msvcrt
                    self.f.seek(0)
                    msvcrt.locking(self.f.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(self.f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return self
            except OSError:
                if not waited:
                    log(f"waiting for {self.path.name} (another gate is building)")
                    waited = True
                time.sleep(2)

    def __exit__(self, *exc):
        try:
            if os.name == "nt":
                import msvcrt
                self.f.seek(0)
                msvcrt.locking(self.f.fileno(), msvcrt.LK_UNLCK, 1)
        finally:
            self.f.close()


# ---------------------------------------------------------------- sides

def side_commit(spec, repo):
    """(commit, label) for a side: WORKTREE (this checkout as it is, uncommitted and untracked files included), a path
    to another checkout (the same), or a ref."""
    path = Path(spec) if spec not in ("WORKTREE", "HEAD") else (REPO if spec == "WORKTREE" else None)
    if path is not None and path.is_dir():
        head = git(path, "rev-parse", "HEAD")
        idx = Path(git(path, "rev-parse", "--path-format=absolute", "--git-dir")) / "gate-index"
        env = dict(os.environ, GIT_INDEX_FILE=str(idx))
        try:
            git(path, "read-tree", "HEAD", env=env)
            git(path, "add", "-A", env=env)
            tree = git(path, "write-tree", env=env)
        finally:
            idx.unlink(missing_ok=True)
        if tree == git(path, "rev-parse", "HEAD^{tree}"):
            return head, f"{head[:10]} ({path.name})"
        commit = git(path, "commit-tree", tree, "-p", head, "-m", "gate: worktree snapshot")
        return commit, f"{head[:10]}+uncommitted ({path.name})"
    commit = git(repo, "rev-parse", f"{spec}^{{commit}}")
    return commit, f"{commit[:10]} ({spec})"


def subtree_key(repo, commit, paths, *extra):
    h = hashlib.sha256()
    for p in paths:
        oid = git(repo, "rev-parse", f"{commit}:{p}", check=False) or "-"
        h.update(f"{p}={oid}\n".encode())
    for e in extra:
        h.update(f"{e}\n".encode())
    return h.hexdigest()


def ensure_worktree(owner, where, commit):
    """A detached worktree of `owner` at `where`, checked out at `commit` (made when missing)."""
    if not (where / ".git").exists():
        where.parent.mkdir(parents=True, exist_ok=True)
        log(f"making the gate's worktree {where}")
        git(owner, "worktree", "add", "--detach", str(where), commit)
    else:
        git(where, "reset", "-q", "--hard")
        git(where, "checkout", "-q", "--detach", commit)
    return where


def run_logged(cmd, cwd, logfile, env=None):
    with open(logfile, "ab") as f:
        f.write(f"\n$ {' '.join(map(str, cmd))}\n".encode())
        f.flush()
        return subprocess.run([str(c) for c in cmd], cwd=cwd, stdout=f, stderr=subprocess.STDOUT, env=env,
                              creationflags=IDLE).returncode


class Builder:
    def __init__(self, cfg, args, registry, radical_main):
        self.cfg, self.args, self.reg, self.radical_main = cfg, args, registry, radical_main
        self.cache = cache_dir(cfg)
        self.wt_root = worktree_root(cfg, radical_main)
        self.src = self.wt_root / "radical" / "gate-src"
        self.build_log = None

    def exe(self, commit):
        key = subtree_key(REPO, commit, EXE_INPUTS, "exe", self.args.build_type)
        out = self.cache / "radical" / key[:16]
        if (out / EXE).is_file():
            log(f"radical.exe {commit[:10]}: cached ({key[:12]})")
            return out / EXE
        ensure_worktree(REPO, self.src, commit)
        bdir = self.src / "build"
        log(f"building radical.exe at {commit[:10]} in {self.src} (log {self.build_log})")
        if not (bdir / "build.ninja").is_file():
            if run_logged(["cmake", "-G", "Ninja", "-B", "build", f"-DCMAKE_BUILD_TYPE={self.args.build_type}"],
                          self.src, self.build_log):
                raise SystemExit(f"cmake configure failed; see {self.build_log}")
        if run_logged(["cmake", "--build", "build", "--target", "radical", "-j", str(self.args.build_jobs)],
                      self.src, self.build_log):
            raise SystemExit(f"radical.exe build at {commit[:10]} failed; see {self.build_log}")
        tmp = out.with_name(out.name + ".tmp")
        shutil.rmtree(tmp, ignore_errors=True)
        tmp.mkdir(parents=True)
        shutil.copy2(bdir / EXE, tmp / EXE)
        (tmp / "key.json").write_text(json.dumps({"commit": commit, "key": key}) + "\n", encoding="utf-8")
        shutil.rmtree(out, ignore_errors=True)
        tmp.rename(out)
        return out / EXE

    def dn2cpp(self, commit):
        """A dn2cpp checkout pinned for `commit`: the pinned base with that commit's dn2cpp-radical.patch applied, one
        per patch, in the gate cache (never another checkout's work/dn2cpp, which may be at another patch)."""
        patch = subprocess.run(["git", "show", f"{commit}:tools/dn2cpp-radical/dn2cpp-radical.patch"], cwd=REPO,
                               capture_output=True, check=True).stdout
        base = re.search(r'DN2CPP_BASE = "([0-9a-f]{40})"', git(REPO, "show", f"{commit}:tools/recovered/vita.py"))[1]
        key = hashlib.sha256(base.encode() + b"\n" + patch).hexdigest()[:16]
        where = self.cache / "dn2cpp" / key
        ready = where.with_name(key + ".ready")  # outside the checkout: the pin check reads untracked files
        if ready.is_file():
            return where
        shutil.rmtree(where, ignore_errors=True)
        src = self.radical_main / "work" / "dn2cpp"
        origin = str(src) if (src / ".git").exists() else "https://github.com/takuma-komatsu/dn2cpp"
        log(f"making a dn2cpp checkout at {base[:10]} + the patch of {commit[:10]} in {where}")
        where.parent.mkdir(parents=True, exist_ok=True)
        git(where.parent, "clone", "-q", "-c", "core.autocrlf=false", "--no-checkout", origin, str(where))
        git(where, "checkout", "-q", "--detach", base)
        pfile = where.parent / f"{key}.patch"
        pfile.write_bytes(patch)
        git(where, "apply", "--whitespace=nowarn", str(pfile))
        pfile.unlink()
        ready.write_text(commit + "\n", encoding="utf-8")
        return where

    def game_assembly(self, game, entry, port, port_commit, commit):
        rt = entry["runtime"]
        if rt["kind"] == "prebuilt":
            ga = port / rt["game_assembly"]
            if not (ga / "GameAssembly.dll").is_file():
                raise SystemExit(f"{game}: no prebuilt {ga / 'GameAssembly.dll'}; build it in {port} (docs/gate.md)")
            return {"dir": ga, "il2cpp_data": port / rt["il2cpp_data"] if rt.get("il2cpp_data") else None,
                    "key": "prebuilt", "env": {s["env"]: str(port / s["path"]) for s in rt.get("staged", [])}}
        # `staged`: files the port's build writes beside the GameAssembly that its runs need (Rubinite's FMOD events
        # table: without it the routes play differently). Kept with the GameAssembly, passed as their variables.
        # `keep`: other build outputs kept with it, under <entry>/port/<the same path>: the linked assemblies the
        # Colab tool builds its own GameAssembly from, so a Colab run never reads the gate's port worktree, which
        # another gate may be rebuilding.
        key = subtree_key(REPO, commit, GA_INPUTS, game, git(port, "rev-parse", f"{port_commit}^{{tree}}"),
                          json.dumps({k: v for k, v in rt.items() if k not in ("staged", "keep")}, sort_keys=True))
        out = self.cache / "ga" / game / key[:16]
        staged = rt.get("staged", []) + [{"env": None, "path": k} for k in rt.get("keep", [])]
        ga = {"dir": out, "il2cpp_data": None, "key": key[:16],
              "env": {s["env"]: str(out / "staged" / s["env"]) for s in staged if s["env"]},
              "kept": out / "port"}
        pwt = self.wt_root / entry["port"] / "gate-src"
        if (out / "GameAssembly.dll").is_file():
            missing = [s for s in staged if not self.staged_path(out, s).exists()]
            if missing and (pwt / ".git").exists() and git(pwt, "rev-parse", "HEAD") == port_commit \
                    and all((pwt / s["path"]).exists() for s in missing):
                self.stage(missing, pwt, out)  # an entry cached before `staged`/`keep` listed them
                missing = []
            if not missing:
                log(f"{game} GameAssembly for {commit[:10]}: cached ({key[:12]})")
                return ga
        ensure_worktree(REPO, self.src, commit)
        pwt = ensure_worktree(port, pwt, port_commit)
        env = dict(os.environ, RADICAL_ROOT=str(self.src), RADICAL_DN2CPP_ROOT=str(self.dn2cpp(commit)))
        env.pop("RADICAL", None)
        ctx = {"python": sys.executable, "port": str(port), "port_wt": str(pwt), "radical": str(self.src)}
        env.update({k: expand_vars(v, ctx) for k, v in rt.get("build_env", {}).items()})
        cmd = [expand_vars(c, ctx) for c in rt["build"]]
        log(f"building {game}'s GameAssembly (Radical {commit[:10]}, port {port_commit[:10]}) in {pwt} "
            f"(log {self.build_log})")
        t0 = time.time()
        if run_logged(cmd, pwt, self.build_log, env=env):
            raise SystemExit(f"{game}: GameAssembly build failed; see {self.build_log}")
        log(f"{game} GameAssembly built in {time.time() - t0:.0f} s")
        src = pwt / rt["game_assembly"]
        tmp = out.with_name(out.name + ".tmp")
        shutil.rmtree(tmp, ignore_errors=True)
        tmp.mkdir(parents=True)
        for f in src.iterdir():
            if f.is_file():
                shutil.copy2(f, tmp / f.name)
        self.stage(staged, pwt, tmp)
        shutil.rmtree(out, ignore_errors=True)
        tmp.rename(out)
        return ga

    @staticmethod
    def staged_path(dest, s):
        return dest / "staged" / s["env"] if s.get("env") else dest / "port" / s["path"]

    @staticmethod
    def stage(items, pwt, dest):
        for s in items:
            src, to = pwt / s["path"], Builder.staged_path(dest, s)
            if not src.exists():
                if s.get("optional"):
                    continue
                raise SystemExit(f"the port's build wrote no {src}; the routes need it ({s['env'] or 'keep'})")
            to.parent.mkdir(parents=True, exist_ok=True)
            shutil.rmtree(to, ignore_errors=True) if to.is_dir() else to.unlink(missing_ok=True)
            (shutil.copytree if src.is_dir() else shutil.copy2)(src, to)


# ---------------------------------------------------------------- runs

def game_install(entry, port):
    gi = entry.get("game_install", {})
    if gi.get("path"):
        return local_config.expand(gi["path"])
    pack = json.loads((port / gi["pack"]).read_text(encoding="utf-8"))
    return Path(pack["game"]["install"])


def calls_allow(calls):
    m = re.search(r'RADICAL_TEST_CALLS_ALLOW="([^"]+)"', Path(calls).read_text(encoding="utf-8"))
    return m.group(1) if m else None


def run_route(job):
    """Runs one route on one side into job['out'] (emptied first). Returns the run's facts."""
    out = Path(job["out"])
    shutil.rmtree(out, ignore_errors=True)
    work = out / "work"
    work.mkdir(parents=True)
    ctx = {"out": str(out), "work": str(work), "port": str(job["port"])}
    env = dict(os.environ)
    for k in ("RADICAL_INPUT_SCRIPT", "RADICAL_TEST_CALLS", "RADICAL_TEST_CALLS_ALLOW", "RADICAL_RENDER_SHOT"):
        env.pop(k, None)
    env.update(RADICAL_WINDOW="hidden", RADICAL_AUDIO="null", RADICAL_STATE_HASH="1")
    env.update({k: v for k, v in job["ga"].get("env", {}).items() if Path(v).exists()})
    env.update({k: expand_vars(str(v), ctx) for k, v in job["env"].items()})
    r = job["route"]
    if r.get("input"):
        env["RADICAL_INPUT_SCRIPT"] = str(job["port"] / r["input"])
    if r.get("calls"):
        calls = job["port"] / r["calls"]
        env["RADICAL_TEST_CALLS"] = str(calls)
        allow = r.get("calls_allow") or calls_allow(calls)
        if allow:
            env["RADICAL_TEST_CALLS_ALLOW"] = allow
    if r.get("shots"):
        env["RADICAL_RENDER_SHOT"] = ",".join(str(s) for s in r["shots"])
    cmd = [str(job["exe"]), "--game", str(job["install"]), "--game-assembly", str(job["ga"]["dir"] / "GameAssembly.dll")]
    if job["ga"].get("il2cpp_data"):
        cmd += ["--il2cpp-data", str(job["ga"]["il2cpp_data"])]
    cmd += ["--work", str(work), "--schemas", str(job["schemas"]), "--frames", str(r["frames"])]
    if r.get("args"):
        cmd += ["--"] + [expand_vars(str(a), ctx) for a in r["args"]]
    (out / "cmd.json").write_text(json.dumps({"cmd": cmd, "env": {k: env[k] for k in env if k.startswith("RADICAL_")
                                                     or k in job["env"] or k in job["ga"].get("env", {})}}, indent=1) + "\n", encoding="utf-8")
    t0 = time.time()
    timeout = max(900, r["frames"] * 0.1)
    with open(out / "stdout.txt", "wb") as so:
        try:
            rc = subprocess.run(cmd, cwd=out, env=env, stdout=so, stderr=subprocess.STDOUT, creationflags=IDLE,
                                timeout=timeout).returncode
        except subprocess.TimeoutExpired:
            rc = "timeout"
    facts = collect(out, job)
    facts.update(rc=rc, seconds=round(time.time() - t0, 1))
    log(f"{job['game']}/{job['name']} {job['side']}: exit {rc} in {facts['seconds']} s")
    return facts


def collect(out, job):
    work = out / "work"
    logf = work / "run" / "radical.log"
    lines = logf.read_text(encoding="utf-8", errors="replace").splitlines() if logf.is_file() else []
    prefixes = job["traces"]
    traces = []
    for ln in lines:
        for p in prefixes:
            i = ln.find(p)
            if i >= 0:
                traces.append(ln[i:])
                break
    death = None
    if job.get("death_prefix"):
        for t in traces:
            if t.startswith(job["death_prefix"]) and ("dead=True" in t or "dead=true" in t):
                m = FRAME.search(t)
                if m:
                    death = int(m.group(1))
                    break
    state = []
    for cand in (work / "run" / "state.tsv", work / "state.tsv"):
        if cand.is_file():
            for ln in cand.read_text(encoding="utf-8", errors="replace").splitlines():
                m = STATE.search(ln)
                if m:
                    state.append((int(m.group(1)), m.group(2)))
            break
    shots = {}
    for d in [work / "render"] + [out / s for s in job["route"].get("shot_dirs", [])]:
        if d.is_dir():
            for png in sorted(d.rglob("*.png")):
                shots[str(png.relative_to(d)).replace("\\", "/")] = hashlib.sha256(png.read_bytes()).hexdigest()
    return {"exceptions": sum(1 for ln in lines if EXC.search(ln)), "log_lines": len(lines), "traces": traces,
            "death": death, "state": state, "shots": shots}


def shot_frame(name):
    m = SHOT.search(name)
    return int(m.group(1)) if m else None


def compare(base, cand, route):
    """PASS / DIFF / FAIL, the first differing frame, and notes, for one route's two runs."""
    notes, firsts = [], []
    status = "PASS"
    for side, f in (("base", base), ("candidate", cand)):
        if f["rc"] != 0:
            status = "FAIL"
            notes.append(f"{side} exit {f['rc']}")
        if not f["log_lines"]:
            status = "FAIL"
            notes.append(f"{side} wrote no radical.log")
    if base["exceptions"] != cand["exceptions"]:
        notes.append(f"exceptions {base['exceptions']}→{cand['exceptions']}")
    tb, tc = base["traces"], cand["traces"]
    if tb != tc:
        for i in range(max(len(tb), len(tc))):
            a = tb[i] if i < len(tb) else None
            b = tc[i] if i < len(tc) else None
            if a != b:
                m = FRAME.search(a or b or "")
                f = int(m.group(1)) if m else None
                if f is not None:
                    firsts.append(f)
                notes.append(f"traces part at line {i + 1}" + (f" (f={f})" if f is not None else "")
                             + f", {len(tb)}→{len(tc)} lines")
                break
    sb, sc = dict(base["state"]), dict(cand["state"])
    if sb or sc:
        if not (sb and sc):
            notes.append("state hash on one side only")
        else:
            diff = [f for f in sorted(set(sb) & set(sc)) if sb[f] != sc[f]]
            if diff:
                firsts.append(diff[0])
                notes.append(f"state hash differs from f={diff[0]}")
            elif set(sb) != set(sc):
                notes.append(f"state hash frames {len(sb)}→{len(sc)}")
    shots_b, shots_c = base["shots"], cand["shots"]
    bad = sorted(n for n in set(shots_b) | set(shots_c) if shots_b.get(n) != shots_c.get(n))
    if bad:
        fr = [shot_frame(n) for n in bad if shot_frame(n) is not None]
        if fr:
            firsts.append(min(fr))
        notes.append(f"{len(bad)}/{len(set(shots_b) | set(shots_c))} shots differ ({', '.join(bad[:3])}"
                     + (", ..." if len(bad) > 3 else "") + ")")
    want = set(route.get("shots") or [])
    got = {shot_frame(n) for n in set(shots_b) | set(shots_c)}
    if want - got:
        notes.append(f"no shot at {', '.join(str(f) for f in sorted(want - got))}")
    if base["death"] != cand["death"]:
        notes.append(f"death frame {base['death']}→{cand['death']}")
        if base["death"] and cand["death"]:
            firsts.append(min(base["death"], cand["death"]))
    expect = route.get("death")
    if expect and base["death"] != expect:
        notes.append(f"base death {base['death']} ≠ baseline {expect}")
    differs = (tb != tc or bad or base["death"] != cand["death"] or base["exceptions"] != cand["exceptions"]
               or (sb and sc and any(sb[f] != sc[f] for f in set(sb) & set(sc))))
    if status == "PASS" and differs:
        status = "DIFF"
    return {"status": status, "first": min(firsts) if firsts else None, "notes": notes,
            "death": (base["death"], cand["death"]), "expect_death": expect}


# ---------------------------------------------------------------- colab

def colab_route(job):
    """One route A/B'd on Colab (colab_build.py run --ab), as the local rows."""
    tool = Path(os.environ.get("LOCALAPPDATA", "")) / "radical" / "colab_build.py"
    out = Path(job["out"])
    shutil.rmtree(out, ignore_errors=True)
    r = job["route"]
    cmd = [sys.executable, "-I", str(tool), "run", str(job["port_wt"]), "--radical", str(job["radical"]),
           "--ab", "--base-ref", job["base_ref"], "--pr-ref", job["cand_ref"], "--no-dxvk",
           "--frames", str(r["frames"]), "--fixed-dt", job["env"].get("RADICAL_FIXED_DT", "1"), "--out", str(out)]
    if r.get("input"):
        cmd += ["--route", str(job["port_wt"] / r["input"])]
    if r.get("calls"):
        cmd += ["--calls", str(job["port_wt"] / r["calls"])]
    for k, v in job["env"].items():
        if k not in ("RADICAL_FIXED_DT", "RADICAL_SYSTEM_LANGUAGE"):
            cmd += ["--env", f"{k}={v}"]
    cmd += ["--env", "RADICAL_STATE_HASH=1"]
    for k, v in job.get("staged", {}).items():  # the port's staged build outputs (Rubinite's FMOD events table)
        cmd += ["--upload-env", f"{k}={v}"]
    for p in job["traces"]:
        cmd += ["--trace-prefix", p]
    if job.get("linked"):
        cmd += ["--linked", str(job["linked"])]
    env = {k: v for k, v in os.environ.items() if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}
    env["PYTHONIOENCODING"] = "utf-8"  # its log goes to a file; a console code page can't print what it logs
    out.mkdir(parents=True, exist_ok=True)
    with open(out.parent / f"{out.name}-colab.log", "wb") as so:
        rc = subprocess.run(cmd, env=env, stdout=so, stderr=subprocess.STDOUT).returncode
    rep_p = out / "ab-report.json"
    if not rep_p.is_file():
        return {"status": "FAIL", "first": None, "notes": [f"colab exit {rc}, no ab-report.json"], "death": (None, None),
                "expect_death": r.get("death")}
    rep = json.loads(rep_p.read_text(encoding="utf-8"))
    notes, firsts, status = [], [], "PASS"
    for side in ("base", "pr"):
        if rep[side].get("rc") != 0:
            status = "FAIL"
            notes.append(f"{side} exit {rep[side].get('rc')}")
    ftd = rep.get("first_trace_diff")
    if not rep.get("traces_identical", True) and ftd:
        m = FRAME.search(ftd.get("base") or ftd.get("pr") or "")
        if m:
            firsts.append(int(m.group(1)))
        notes.append(f"traces part at line {ftd.get('line', 0) + 1}" + (f" (f={m.group(1)})" if m else ""))
    bad = [s["shot"] for s in rep.get("shot_results", []) if s.get("status") != "identical"]
    if bad:
        fr = [shot_frame(n) for n in bad if shot_frame(n) is not None]
        if fr:
            firsts.append(min(fr))
        notes.append(f"{len(bad)} shots differ")
    d = rep.get("death_frame", {})
    death = (d.get("base"), d.get("pr"))
    if death[0] != death[1]:
        notes.append(f"death frame {death[0]}→{death[1]}")
    if r.get("death") and death[0] != r["death"]:
        notes.append(f"base death {death[0]} ≠ baseline {r['death']}")
    notes.append("colab (Linux, null renderer)")
    if status == "PASS" and (bad or not rep.get("traces_identical", True) or death[0] != death[1]):
        status = "DIFF"
    return {"status": status, "first": min(firsts) if firsts else None, "notes": notes, "death": death,
            "expect_death": r.get("death")}


# ---------------------------------------------------------------- report

def report_md(rows, meta):
    out = [f"### Engine gate: {meta['candidate']} vs {meta['base']} ({meta['tier']} tier)", "",
           "| Game | Route | Frames | Result | First diff | Death (base → cand) | Notes |",
           "|---|---|---:|---|---:|---|---|"]
    for r in rows:
        d = r["death"]
        death = "" if d == (None, None) else (f"{d[0]}" if d[0] == d[1] else f"{d[0]} → {d[1]}")
        out.append(f"| {r['game']} | {r['route']} | {r['frames']} | **{r['status']}** | {'' if r['first'] is None else r['first']} | {death} | "
                   f"{'; '.join(r['notes'])} |")
    counts = {s: sum(1 for r in rows if r["status"] == s) for s in ("PASS", "DIFF", "FAIL")}
    out += ["", f"{counts['PASS']} pass, {counts['DIFF']} diff, {counts['FAIL']} fail. Runtime: {meta['runtime']}. "
            f"Generated by `tools/gate/gate.py` ({meta['elapsed']})."]
    return "\n".join(out) + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--candidate", default="WORKTREE", help="WORKTREE (this checkout, uncommitted included), a ref, "
                    "or a path to another Radical checkout")
    ap.add_argument("--base", default="origin/main", help="a ref (default origin/main)")
    ap.add_argument("--tier", choices=("fast", "full"), default="fast")
    ap.add_argument("--games", help="comma-separated (default: every registered game)")
    ap.add_argument("--routes", help="comma-separated route names (default: the tier's)")
    ap.add_argument("--jobs", type=int, default=2, help="radical.exe runs at a time (default 2)")
    ap.add_argument("--build-jobs", type=int, default=8)
    ap.add_argument("--build-type", default="RelWithDebInfo")
    ap.add_argument("--port-ref", action="append", default=[], metavar="GAME=REF",
                    help="the port commit to build and run a game from (default: the port checkout's HEAD)")
    ap.add_argument("--schemas", type=Path, help="typetree schemas (default: <Radical main checkout>/work/typetrees)")
    ap.add_argument("--out", type=Path, help="run folder (default: work/gate/<stamp>)")
    ap.add_argument("--colab", action="store_true", help="A/B the games that support it on Colab "
                    "(colab_build.py run --ab); the rest run here")
    ap.add_argument("--post", metavar="PR", help="comment the report on this PR (gh pr comment)")
    ap.add_argument("--list", action="store_true", help="print the registered games and routes and exit")
    a = ap.parse_args(argv)
    t_start = time.time()
    for stream in (sys.stdout, sys.stderr):  # the table has arrows; a Windows console may be cp1251/cp1252
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    cfg = local_config.load()
    reg = load_registry(cfg)
    if a.list:
        for g, e in reg.items():
            for rn, r in e.get("routes", {}).items():
                print(f"{g:<10} {rn:<18} {r.get('tier', ''):<10} {r['frames']:>6} frames"
                      + (f"  death {r['death']}" if r.get("death") else ""))
        return 0
    games = a.games.split(",") if a.games else list(reg)
    for g in games:
        if g not in reg:
            raise SystemExit(f"unknown game {g}; registered: {', '.join(reg)}")
    want_routes = set(a.routes.split(",")) if a.routes else None
    port_refs = dict(x.split("=", 1) for x in a.port_ref)

    radical_main = main_checkout(REPO)
    schemas = a.schemas or radical_main / "work" / "typetrees"
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    out = (a.out or REPO / "work" / "gate" / stamp).resolve()
    out.mkdir(parents=True, exist_ok=True)
    schemas = schemas.resolve()
    b = Builder(cfg, a, reg, radical_main)
    b.build_log = out / "build.log"

    base_commit, base_label = side_commit(a.base, REPO)
    cand_commit, cand_label = side_commit(a.candidate, REPO)
    log(f"base {base_label}, candidate {cand_label}, tier {a.tier}, games {', '.join(games)}; out {out}")

    # Routes and ports.
    plan = []
    for g in games:
        e = reg[g]
        port = port_checkout(cfg, g, e, radical_main)
        pref = port_refs.get(g) or e.get("port_ref") or "HEAD"
        pcommit = git(port, "rev-parse", f"{pref}^{{commit}}")
        routes = {n: r for n, r in e.get("routes", {}).items()
                  if (n in want_routes if want_routes else a.tier in r.get("tier", "").split())}
        if routes:
            plan.append((g, e, port, pcommit, routes, pref))
    if not plan:
        raise SystemExit("no routes selected")

    colab_games = {g for g, e, *_ in plan if a.colab and e.get("colab")}
    # A route's files (input, calls) come from the port checkout as it is (uncommitted edits included), or, when a
    # port ref is given, from a worktree of the port at that commit: the checkout's own files may not have them yet.
    route_roots = {}
    for g, e, port, pc, _, pref in plan:
        if pref == "HEAD":
            route_roots[g] = port
        else:
            view = b.wt_root / e["port"] / f"gate-{pc[:12]}"
            if not (view / ".git").exists():
                ensure_worktree(port, view, pc)
            route_roots[g] = view
    plan = [p[:5] for p in plan]
    sides = {"base": base_commit, "candidate": cand_commit}
    built = {}
    with FileLock(b.cache / "build.lock"):
        for side, commit in sides.items():
            local_games = [p for p in plan if p[0] not in colab_games]
            if not local_games:
                break
            exe = b.exe(commit)
            gas = {g: b.game_assembly(g, e, port, pc, commit) for g, e, port, pc, _ in local_games}
            built[side] = (exe, gas)
        colab_info = {}
        for g, e, port, pc, _ in plan:
            if g not in colab_games:
                continue
            # The Colab tool builds its own GameAssembly from the linked assemblies kept with the base side's cached
            # one (built here once), and reads the pack and routes from a worktree of the port at that commit that
            # nothing rebuilds: the gate's gate-src worktree may be reset or rebuilt by another gate meanwhile.
            ga = b.game_assembly(g, e, port, pc, base_commit)
            rt = e.get("runtime", {})
            linked = ga["kept"] / rt["colab_linked"] if rt.get("colab_linked") else None
            if linked is not None and not linked.is_dir():
                raise SystemExit(f"{g}: no {linked}; the port's build didn't write {rt['colab_linked']}")
            view = b.wt_root / e["port"] / f"gate-{pc[:12]}"
            if not (view / ".git").exists():
                ensure_worktree(port, view, pc)
            colab_info[g] = {"port_wt": view, "linked": linked,
                             "staged": {k: v for k, v in ga["env"].items() if Path(v).exists()}}
    runtime = ", ".join(f"{g} GA {built['base'][1][g]['key']}" + (
        "" if built['base'][1][g]['key'] == built['candidate'][1][g]['key'] else f"→{built['candidate'][1][g]['key']}")
        for g, *_ in plan if g not in colab_games) or "colab"

    jobs, colab_jobs = [], []
    for g, e, port, pc, routes in plan:
        for rn, r in routes.items():
            if g in colab_games:
                colab_jobs.append({"game": g, "name": rn, "route": r, "env": e.get("env", {}),
                                   "traces": e.get("traces", []), **colab_info[g],
                                   "radical": REPO if a.candidate == "WORKTREE" else (
                                       Path(a.candidate) if Path(a.candidate).is_dir() else REPO),
                                   "base_ref": base_commit,
                                   "cand_ref": "WORKTREE" if (a.candidate == "WORKTREE" or Path(a.candidate).is_dir())
                                   else cand_commit,
                                   "out": out / g / rn / "colab"})
                continue
            install = game_install(e, port)
            for side in sides:
                exe, gas = built[side]
                jobs.append({"game": g, "name": rn, "side": side, "route": r, "exe": exe, "ga": gas[g],
                             "install": install, "port": route_roots[g], "schemas": schemas, "env": e.get("env", {}),
                             "traces": e.get("traces", []), "death_prefix": e.get("death"),
                             "out": out / g / rn / side})
    # Longest routes first, so the two sides of a route run side by side and the tail is short.
    jobs.sort(key=lambda j: (-j["route"]["frames"], j["game"], j["name"], j["side"]))
    facts = {}
    results = {}
    with cf.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        futs = {pool.submit(run_route, j): j for j in jobs}
        cfuts = {pool.submit(colab_route, j): j for j in colab_jobs} if colab_jobs else {}
        for fut in cf.as_completed(list(futs) + list(cfuts)):
            j = futs.get(fut) or cfuts[fut]
            try:
                res = fut.result()
            except Exception as ex:  # a crash in the gate itself is a FAIL for that route
                res = {"rc": f"gate error: {ex}", "exceptions": 0, "log_lines": 0, "traces": [], "death": None,
                       "state": [], "shots": {}} if fut in futs else {
                    "status": "FAIL", "first": None, "notes": [f"gate error: {ex}"], "death": (None, None)}
            if fut in futs:
                facts[(j["game"], j["name"], j["side"])] = res
            else:
                results[(j["game"], j["name"])] = res

    rows = []
    for g, e, port, pc, routes in plan:
        for rn, r in routes.items():
            if (g, rn) not in results:
                results[(g, rn)] = compare(facts[(g, rn, "base")], facts[(g, rn, "candidate")], r)
            res = results[(g, rn)]
            rows.append({"game": g, "route": rn, "frames": r["frames"], **res})
    elapsed = f"{(time.time() - t_start) / 60:.1f} min"
    meta = {"base": base_label, "candidate": cand_label, "tier": a.tier, "runtime": runtime, "elapsed": elapsed}
    md = report_md(rows, meta)
    (out / "report.md").write_text(md, encoding="utf-8")
    (out / "report.json").write_text(json.dumps({"meta": meta, "rows": rows}, indent=1, default=str) + "\n",
                                     encoding="utf-8")
    print(md)
    log(f"report: {out / 'report.md'}")
    if a.post:
        r = subprocess.run(["gh", "pr", "comment", a.post, "--body-file", str(out / "report.md")], cwd=REPO)
        if r.returncode:
            log("gh pr comment failed")
    # TODO(nightly/bisect): a mode that gates main's last N merges nightly and bisects a DIFF to the first commit that
    # moves a route (reusing the cached radical.exe per commit), writing the report to a dashboard issue.
    return 0 if all(r["status"] == "PASS" for r in rows) else 1


if __name__ == "__main__":
    sys.exit(main())
