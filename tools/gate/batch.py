"""Run one full main integration batch and isolate changed routes. See docs/gate.md."""
import argparse
import datetime as dt
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import gate  # noqa: E402


def differences(report, expected):
    """Infrastructure failures and missing evidence never become bisection decisions."""
    rows = report["rows"]
    failed = [c for c in report["meta"].get("checks") or [] if c["status"] != "PASS"]
    if failed:  # a build or a test that fails is an error to fix, not a route to bisect
        raise ValueError("failed checks: " + "; ".join(f"{c['check']} {c.get('game', '')}".strip() for c in failed))
    keys = {(r["game"], r["route"]) for r in rows}
    if not keys or keys != expected or len(keys) != len(rows) or report["meta"].get("mismatches"):
        raise ValueError("incomplete batch or cache mismatch")
    if any(r["status"] not in ("PASS", "DIFF") or r.get("coverage") == "reduced" for r in rows):
        raise ValueError("failed or reduced gate")
    return {(r["game"], r["route"]) for r in rows if r["status"] == "DIFF"}


def isolate(commits, changed, check):
    """Find a passing -> differing edge per route. Share midpoint runs across routes."""
    edges = {}

    def visit(lo, hi, routes):
        if not routes:
            return
        if hi == lo + 1:
            for game, name in sorted(routes):
                edges[f"{game}/{name}"] = commits[hi]
            return
        mid = (lo + hi) // 2
        moved = check(commits[mid], routes)
        visit(lo, mid, moved)
        visit(mid, hi, routes - moved)

    visit(0, len(commits) - 1, changed)
    return edges


def integrate(commits, routes, check, on_confirmed=None):
    changed = check(commits[-1], routes)
    if not changed:
        return {}
    if check(commits[-1], changed, fresh=True) != changed:
        raise ValueError("a difference did not reproduce, investigate determinism")
    if on_confirmed:
        on_confirmed()
    return isolate(commits, changed, check)


def run_batch(folder, commits, registry, ports, on_confirmed=None):
    routes = {(g, n) for g, entry in registry.items() for n, r in entry["routes"].items()
              if "full" in r["tier"].split()}
    sequence = 0

    def check(candidate, selected, fresh=False):
        nonlocal sequence
        sequence += 1
        out = folder / f"{sequence:03d}-{candidate[:10]}"
        # Route names are scoped to games. Select exactly the requested pairs, even for shared names.
        games = sorted({g for g, _ in selected})
        names = {n for _, n in selected}
        if selected != routes and any((g, n) not in selected for g in games for n in names
                                      if n in registry[g]["routes"]):
            return set().union(*(check(candidate, {k for k in selected if k[0] == g}, fresh) for g in games))
        cmd = [sys.executable, "-I", str(HERE / "gate.py"), "--tier", "full", "--base", commits[0],
               "--candidate", candidate, "--out", str(out), "--games", ",".join(games)]
        if selected != routes:
            cmd += ["--routes", ",".join(sorted(names))]
        if fresh:
            cmd += ["--no-base-cache"]
        for game in games:
            cmd += ["--port-ref", f"{game}={ports[game]}"]
        rc = subprocess.run(cmd, cwd=gate.REPO).returncode
        report = json.loads((out / "report.json").read_text(encoding="utf-8"))
        changed = differences(report, selected)
        if rc != int(bool(changed)):
            raise ValueError(f"unexpected gate exit {rc}")
        return changed

    return integrate(commits, routes, check, on_confirmed)


def save(path, state):
    tmp = gate.private_name(path)
    tmp.write_text(json.dumps(state, indent=2) + "\n", encoding="utf-8")
    tmp.replace(path)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    action = ap.add_mutually_exclusive_group()
    action.add_argument("--init", metavar="VERIFIED_REF", help="record a known good baseline once")
    action.add_argument("--status", action="store_true", help="show the shared checkpoint without running")
    action.add_argument("--accept", metavar="FULL_SHA", help="accept a reviewed intentional difference")
    action.add_argument("--retry", action="store_true", help="recheck through current main after a fix")
    ap.add_argument("--port-ref", action="append", default=[], metavar="GAME=REF",
                    help="override a port commit for this retry (requires --retry; repeatable)")
    a = ap.parse_args(argv)
    if a.port_ref and not a.retry:
        ap.error("--port-ref requires --retry")
    port_refs = {}
    for value in a.port_ref:
        game, sep, ref = value.partition("=")
        if not sep or not game or not ref:
            ap.error(f"invalid --port-ref {value!r}; expected GAME=REF")
        port_refs[game] = ref
    if port_refs:
        cfg = gate.local_config.load()
        registry = gate.load_registry(cfg)
        for game in port_refs:
            if game not in registry:
                ap.error(f"unknown game {game}; registered: {', '.join(registry)}")
    checkout = gate.main_checkout(gate.REPO)
    root = checkout / "work" / "gate-batch"
    path = root / "state.json"
    if a.status:  # state is replaced atomically, even while a batch is running
        if not path.exists():
            raise SystemExit("initialize with --init <last verified main commit>")
        state = json.loads(path.read_text(encoding="utf-8"))
        print(json.dumps(state, indent=2))
        return int(bool(state.get("blocked")))
    lock = gate.FileLock(root / "batch.lock", "integration batch")
    if not lock.acquire(blocking=False):
        print("Another integration batch is active.")
        return 2
    try:
        state = json.loads(path.read_text(encoding="utf-8")) if path.exists() else {}
        tip = gate.git(checkout, "rev-parse", "origin/main^{commit}")
        if a.init:
            if state:
                raise SystemExit("already initialized")
            base = gate.git(checkout, "rev-parse", f"{a.init}^{{commit}}")
            if base not in gate.git(checkout, "rev-list", "--first-parent", tip).splitlines():
                raise SystemExit("baseline must be on origin/main's first-parent history")
            save(path, {"verified": base})
            print(f"Initialized at {base}")
            return 0
        if not state:
            raise SystemExit("initialize with --init <last verified main commit>")
        base = state["verified"]
        if a.accept:
            if not state.get("edges") or state.get("blocked") != a.accept:
                raise SystemExit("expected the exact blocked SHA of a confirmed difference")
            save(path, {"verified": a.accept})
            print(f"Accepted {a.accept}")
            return 0
        if state.get("blocked") and not a.retry:
            print(json.dumps(state, indent=2))
            return int(bool(state.get("blocked")))
        if base == tip:
            print(f"No new merges since {base[:10]}")
            return 0
        history = gate.git(checkout, "rev-list", "--first-parent", tip).splitlines()
        if base not in history:
            raise SystemExit("verified commit is no longer on main's first-parent history")
        commits = list(reversed(history[:history.index(base) + 1]))
        folder = root / dt.datetime.now().strftime("%Y%m%d-%H%M%S-%f")
        folder.mkdir(parents=True)
        result = {"verified": base, "blocked": tip, "reports": str(folder)}
        try:
            if not port_refs:
                cfg = gate.local_config.load()
                registry = gate.load_registry(cfg)
            ports = {g: gate.git(gate.port_checkout(cfg, g, e, checkout), "rev-parse",
                                 (port_refs.get(g) or e.get("port_ref") or "HEAD") + "^{commit}")
                     for g, e in registry.items()}
            result["ports"] = ports
            # Pause landings as soon as the difference repeats, even during a lengthy bisection.
            edges = run_batch(folder, commits, registry, ports, lambda: save(path, {**result, "bisecting": True}))
            if edges:
                result["edges"] = edges
            else:
                result = {"verified": tip, "reports": str(folder), "ports": ports}
        except (ValueError, KeyError, OSError, SystemExit) as exc:
            result["error"] = str(exc)
        save(folder / "result.json", result)
        save(path, result)
        print(json.dumps(result, indent=2))
        return int("blocked" in result)
    finally:
        lock.release()


if __name__ == "__main__":
    sys.exit(main())
