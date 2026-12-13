"""Tests of tools/gate/gate.py's cache and lock helpers, the parts several gates on one PC share (docs/gate.md,
"Several gates at once"), and of --replay's verdict.

    python -I tests/tools/gate_test.py <radical checkout>
"""
import json
import os
import subprocess
import sys
import tempfile
import textwrap
import threading
import time
from pathlib import Path

ROOT = Path(os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).resolve().parents[2]))
sys.path.insert(0, str(ROOT / "tools" / "gate"))
import gate  # noqa: E402

failed = 0


def expect(ok, what):
    global failed
    if not ok:
        failed += 1
        print(f"FAILED: {what}")


def files(root):
    return {p.relative_to(root).as_posix(): p.read_text() for p in sorted(root.rglob("*")) if p.is_file()}


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)

    # publish: a new entry appears whole; publishing over an existing one only adds what it lacks.
    out = tmp / "cache" / "entry"
    out.parent.mkdir()
    t = gate.private_name(out)
    (t / "staged").mkdir(parents=True)
    (t / "GameAssembly.dll").write_text("one")
    (t / "staged" / "A").write_text("a")
    gate.publish(t, out)
    expect(files(out) == {"GameAssembly.dll": "one", "staged/A": "a"} and not t.exists(), "publish a new entry")
    t = gate.private_name(out)
    (t / "staged").mkdir(parents=True)
    (t / "GameAssembly.dll").write_text("two")
    (t / "staged" / "A").write_text("changed")
    (t / "staged" / "B").write_text("b")
    gate.publish(t, out)
    expect(files(out) == {"GameAssembly.dll": "one", "staged/A": "a", "staged/B": "b"} and not t.exists(),
           f"publish over an entry keeps what it has and adds what it lacks: {files(out)}")

    # copy_item: a folder copied in whole; a second copy over it leaves the first.
    src = tmp / "src"
    (src / "sub").mkdir(parents=True)
    (src / "sub" / "f").write_text("f")
    to = out / "port" / "linked"
    gate.copy_item(src, to)
    (src / "sub" / "f").write_text("g")
    gate.copy_item(src, to)
    expect((to / "sub" / "f").read_text() == "f", "copy_item never rewrites a published item")
    expect(not any(p.name.startswith("linked.tmp-") for p in to.parent.iterdir()), "copy_item leaves no private copy")

    # game_build_id: changes with the game's files, not with logs at the root.
    game = tmp / "Game"
    (game / "Game_Data" / "Managed").mkdir(parents=True)
    (game / "Game.exe").write_text("exe")
    (game / "Game_Data" / "level0").write_text("level")
    (game / "Game_Data" / "Managed" / "Assembly-CSharp.dll").write_text("v1")
    first = gate.game_build_id(game)
    (game / "Mod.log").write_text("a log")
    expect(gate.game_build_id(game) == first, "a log at the game's root doesn't change its build id")
    (game / "Game_Data" / "Managed" / "Assembly-CSharp.dll").write_text("v2 longer")
    expect(gate.game_build_id(game) != first, "an updated assembly changes the build id")

    # FileLock: reentrant in a process, names its holder to another, and is free once released.
    lock = gate.FileLock(tmp / "build.lock", "the test")
    probe = textwrap.dedent(f"""
        import msvcrt, os, sys
        f = open({str(tmp / 'build.lock')!r}, 'a+b'); f.seek(0)
        try:
            msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1); print('free')
        except OSError:
            print('held')
    """) if os.name == "nt" else textwrap.dedent(f"""
        import fcntl
        f = open({str(tmp / 'build.lock')!r}, 'a+b')
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB); print('free')
        except OSError:
            print('held')
    """)

    def other():
        return subprocess.run([sys.executable, "-I", "-c", probe], capture_output=True, text=True).stdout.strip()

    with lock:
        with lock:
            expect(other() == "held", "the lock is held while nested")
        expect(other() == "held", "the lock stays held after the inner release")
        lock.note("testing")
        expect(f"pid {os.getpid()} in " in lock.holder() and "testing" in lock.holder(), f"the holder is named: {lock.holder()}")
    expect(other() == "free", "the lock is free after the outer release")
    expect("too old" in lock.holder(), "a released lock names no holder")

    # unless: a gate waiting on another stops waiting once what it wanted exists.
    hold = textwrap.dedent(f"""
        import sys, time
        sys.path.insert(0, {str(ROOT / 'tools' / 'gate')!r})
        import gate
        with gate.FileLock({str(tmp / 'build.lock')!r}, 'the other gate'):
            print('held', flush=True)
            time.sleep(20)
    """)
    holder = subprocess.Popen([sys.executable, "-I", "-c", hold], stdout=subprocess.PIPE, text=True)
    try:
        expect(holder.stdout.readline().strip() == "held", "another process holds the lock")
        marker = tmp / "built"
        threading.Timer(1.0, marker.write_text, ("x",)).start()
        t0 = time.time()
        with lock.unless(marker.exists) as held:
            expect(not held and time.time() - t0 < 10, "unless() returns unheld once the entry exists")
        expect(lock.depth == 0 and lock.f is None, "unless() unheld leaves nothing open")
    finally:
        holder.kill()
        holder.wait()

    # run_base_env: nothing that steers Radical or a registered game leaks in from the shell.
    os.environ.update(RADICAL_GC_INCREMENTAL="0", RUBINITE_STATIC_SPRITES="1", GATE_TEST_KEEP="1")
    env = gate.run_base_env(("RADICAL_", "RUBINITE_"))
    expect("RADICAL_GC_INCREMENTAL" not in env and "RUBINITE_STATIC_SPRITES" not in env and "GATE_TEST_KEEP" in env,
           "a run's environment drops RADICAL_* and the games' variables, and keeps the rest")

    # replay_result: identical runs pass; a run whose boss dies later is a DIFF naming that run and the deaths.
    def facts(death, h="aa"):
        return {"rc": 0, "log_lines": 10, "exceptions": 0, "traces": [f"RUB_TRACE f={death} dead=True"],
                "death": death, "state": [(1, "00"), (2, h)], "shots": {}}
    route = {"death": 6017}
    same = {("g", "r", f"run{i}"): facts(6017) for i in (1, 2, 3)}
    res = gate.replay_result(same, "g", "r", route, 3)
    expect(res["status"] == "PASS" and res["death"] == (6017, 6017), f"three identical runs pass: {res}")
    moved = dict(same)
    moved[("g", "r", "run3")] = facts(6461, "bb")
    res = gate.replay_result(moved, "g", "r", route, 3)
    expect(res["status"] == "DIFF" and res["first"] == 2 and any(n.startswith("run3:") for n in res["notes"])
           and "6017/6017/6461" in str(res["death"]), f"a moved run is a DIFF from its first differing frame: {res}")

    # A route's expect: a run whose traces lack an expected line fails, even when both sides are identical.
    def play(*lines):
        return {"rc": 0, "log_lines": 10, "exceptions": 0, "traces": list(lines), "death": None,
                "state": [(0, "aa")], "shots": {}}
    done = play("PLAY end Level 4-2 forced", "PLAY done levels=34 frame=33847")
    stuck = play("PLAY end Level 4-1 forced")
    route = {"expect": ["PLAY done levels=34"]}
    res = gate.compare(done, done, route)
    expect(res["status"] == "PASS", f"both sides reaching the expected line pass: {res}")
    res = gate.compare(stuck, stuck, route)
    expect(res["status"] == "FAIL" and any("base lacks expected" in n for n in res["notes"])
           and any("candidate lacks expected" in n for n in res["notes"]),
           f"two identical runs that miss the expected line fail: {res}")
    res = gate.compare(done, stuck, route)
    expect(res["status"] == "FAIL" and not any(n.startswith("base lacks") for n in res["notes"]),
           f"a candidate that stops early fails: {res}")
    res = gate.replay_result({("g", "r", f"run{i}"): stuck for i in (1, 2, 3)}, "g", "r", route, 3)
    expect(res["status"] == "FAIL" and any(n.startswith("run1 lacks expected") for n in res["notes"]),
           f"--replay fails runs that agree but miss the expected line: {res}")
    res = gate.replay_result({("g", "r", "run1"): done, ("g", "r", "run2"): stuck}, "g", "r", route, 2)
    expect(res["status"] == "FAIL" and any(n.startswith("run2:") and "run2 lacks expected" in n for n in res["notes"]),
           f"--replay names the run that misses the expected line: {res}")

    # The base result cache's key: each field that decides a run's output moves it; the same inputs give the same key.
    rroot = tmp / "routes"
    rroot.mkdir()
    (rroot / "in.txt").write_text("press A at 10\n")
    (rroot / "calls.txt").write_text("# none\n")
    pre = tmp / "prebuilt"
    pre.mkdir()
    (pre / "GameAssembly.dll").write_text("ga")
    entry = {"env": {"RADICAL_FIXED_DT": "50"}, "traces": ["RUB_TRACE "], "death": "RUB_TRACE"}
    route = {"input": "in.txt", "calls": "calls.txt", "frames": 100, "shots": [50]}
    ga = {"dir": tmp / "ga", "key": "0123456789abcdef", "env": {"RUBINITE_FMOD_EVENTS": str(tmp / "nope")}}

    def key(**kw):
        a = dict(exe_key="exe1", ga=ga, game_build="gb1", schemas_id="s1", machine="m1", game="rubinite",
                 entry=entry, route=route, route_root=rroot)
        a.update(kw)
        return gate.base_key(gate.base_key_fields(**a))

    k0 = key()
    expect(key() == k0, "the same inputs give the same base key")
    expect(key(route={**route, "expect": ["RUB_TRACE done"]}) == k0, "route expect does not change the base key")
    moved = {"exe": key(exe_key="exe2"), "game build": key(game_build="gb2"), "schemas": key(schemas_id="s2"),
             "machine": key(machine="m2"), "frames": key(route={**route, "frames": 101}),
             "shots": key(route={**route, "shots": [51]}), "env": key(entry={**entry, "env": {"RADICAL_FIXED_DT": "1"}}),
             "traces": key(entry={**entry, "traces": []}), "runtime": key(ga={**ga, "key": "fedcba9876543210"}),
             "game": key(game="t2d")}
    for what, k in moved.items():
        expect(k != k0, f"a different {what} is a different base key")
    (rroot / "in.txt").write_text("press A at 11\n")
    expect(key() != k0, "an edited input file is a different base key")
    (tmp / "nope").write_text("{}")
    expect(gate.runtime_key(ga) != "0123456789abcdef staged ", "a staged file that appears changes the runtime key")
    pga = {"dir": pre, "key": "prebuilt", "env": {}}
    first = gate.runtime_key(pga)
    os.utime(pre / "GameAssembly.dll", ns=(1, 1))
    expect(gate.runtime_key(pga) != first, "a prebuilt GameAssembly rebuilt in place changes the runtime key")
    expect(gate.run_code_version() == gate.run_code_version(), "the gate's run code version is stable")

    # RunCache: publish keeps what compare() and the tools read; lookup and restore give it back.
    rc = gate.RunCache(tmp / "runs", {})
    run = tmp / "run-base"
    (run / "work" / "run").mkdir(parents=True)
    (run / "work" / "render").mkdir()
    (run / "shots").mkdir()
    (run / "work" / "run" / "radical.log").write_text("I Debug RUB_TRACE f=5 dead=True\n" * 50)
    (run / "work" / "run" / "state.tsv").write_text("STATE f=1 h=aa\n")
    (run / "work" / "run" / "frames.tsv").write_text("not kept\n")
    (run / "work" / "render" / "shot-50-backbuffer.png").write_bytes(b"png")
    (run / "shots" / "menu.png").write_bytes(b"own")
    fresh = {"rc": 0, "log_lines": 50, "exceptions": 0, "traces": ["RUB_TRACE f=5 dead=True"], "death": 5,
             "state": [(1, "aa")], "shots": {"shot-50-backbuffer.png": "h"}, "seconds": 3.0}
    info = {"gate": "20261211-000000", "commit": "c" * 40, "game": "rubinite", "route": "r", "shot_dirs": ["shots"]}
    expect(not rc.publish("rubinite", k0, {}, run, {**fresh, "rc": 3}, info), "a failed run is not cached")
    expect(not rc.publish("rubinite", k0, {}, run, {**fresh, "rc": "timeout"}, info), "a timed-out run is not cached")
    expect(rc.lookup("rubinite", k0) is None, "nothing cached yet")
    expect(rc.publish("rubinite", k0, {"exe": "exe1"}, run, fresh, info), "a passing base run is published")
    expect(not rc.publish("rubinite", k0, {}, run, {**fresh, "death": 6}, info), "a published entry is never rewritten")
    hit = rc.lookup("rubinite", k0)
    expect(hit is not None and hit["facts"]["death"] == 5 and hit["facts"]["state"] == [(1, "aa")]
           and hit["meta"]["gate"] == "20261211-000000", f"lookup gives the first run's facts: {hit}")
    expect(not any(".tmp-" in p.name for p in (tmp / "runs" / "rubinite").iterdir()), "publish leaves no private copy")
    expect(rc.lookup("rubinite", key(exe_key="exe2")) is None, "another key misses")
    back = tmp / "restored"
    gate.RunCache.restore(hit, back)
    got = sorted(p.relative_to(back).as_posix() for p in back.rglob("*") if p.is_file())
    expect(got == ["cached.json", "shots/menu.png", "work/render/shot-50-backbuffer.png", "work/run/radical.log",
                   "work/run/state.tsv"], f"restore writes the run's kept files: {got}")
    expect((back / "work" / "run" / "radical.log").read_text() == (run / "work" / "run" / "radical.log").read_text(),
           "the log comes back whole")
    expect(gate.collect(back, {"traces": ["RUB_TRACE "], "death_prefix": "RUB_TRACE", "route": {"shot_dirs": ["shots"]}})
           ["death"] == 5, "a restored run reads like the original")

    # A mismatch retires the entry for good; publishing that key again is refused.
    rc.mark_mismatch(hit["entry"], "differs")
    expect(rc.lookup("rubinite", k0) is None, "an entry that disagreed with a fresh run is never read again")
    expect(not rc.publish("rubinite", k0, {}, run, fresh, info), "a retired key is not published again")

    # prune: entries past the age limit go, then the oldest past the size cap; fresh ones stay.
    rc2 = gate.RunCache(tmp / "runs2", {})
    for i, k in enumerate(("a" * 64, "b" * 64, "c" * 64)):
        expect(rc2.publish("g", k, {}, run, fresh, info), f"publish {i}")
        e = rc2.entry("g", k)
        m = json.loads((e / "meta.json").read_text())
        m["created"] = time.time() - (30 * 86400 if i == 0 else 100 - i)
        (e / "meta.json").write_text(json.dumps(m))
    expect(rc2.prune() == 1 and rc2.lookup("g", "a" * 64) is None and rc2.lookup("g", "b" * 64),
           "an entry past max_days is pruned")
    size = rc2.entries()[0][1]
    rc2.max_bytes = size * 1.5
    expect(rc2.prune() == 1 and rc2.lookup("g", "b" * 64) is None and rc2.lookup("g", "c" * 64),
           "past the size cap, the oldest goes first")

    # BuildLeases: least recently used build entries go past the cap; leased ones and their neighbours stay.
    bc = tmp / "gate-cache"
    ents = {}
    for i, rel in enumerate(("radical/old", "ga/g/old", "radical/leased", "ga/g/mid", "radical/new")):
        e = bc / rel
        e.mkdir(parents=True)
        (e / "blob").write_bytes(b"x" * 1000)
        os.utime(e, (1000 + i * 100, 1000 + i * 100))
        ents[rel] = e
    (bc / "radical" / "dead.tmp-999999-1").mkdir()  # a private copy of a gate that died
    (bc / "dn2cpp").mkdir()
    leases = gate.BuildLeases(bc, {})
    other = bc / "leases" / "1-other.json"  # a live gate's lease (this process stands in for it)
    other.parent.mkdir(parents=True)
    other.write_text(json.dumps({"pid": os.getpid(), "entries": [str(ents["radical/leased"])]}))
    dead = bc / "leases" / "999999-dead.json"  # a dead gate's lease counts for nothing
    dead.write_text(json.dumps({"pid": 999999, "entries": [str(ents["ga/g/old"])]}))
    leases.max_bytes = 2500
    leases.running_gates = lambda: {4242}  # a gate.py with no lease: nothing is evicted while it runs
    expect(leases.prune()[2] == 0 and all(e.exists() for e in ents.values()), "an unleased gate.py stops eviction")
    leases.running_gates = lambda: {os.getpid()}  # every running gate has a lease
    before, after, gone = leases.prune()
    left = {rel for rel, e in ents.items() if e.exists()}
    expect(before == 5000 and after == 2000 and gone == 3, f"prune sizes: {before} {after} {gone}")
    expect(left == {"radical/leased", "radical/new"}, f"LRU eviction skips leased entries: {sorted(left)}")
    expect(not dead.exists() and other.exists(), "a dead gate's lease is deleted, a live one's kept")
    expect(not (bc / "radical" / "dead.tmp-999999-1").exists(), "a dead gate's private copy is swept")
    leases.lease(ents["radical/new"])
    expect(json.loads(leases.file.read_text())["entries"] == [str(ents["radical/new"])], "lease file lists the entry")
    expect(ents["radical/new"].stat().st_mtime > time.time() - 60, "leasing marks the entry used")
    other.unlink()
    leases.max_bytes = 0
    leases.prune()
    expect(ents["radical/new"].exists() and not ents["radical/leased"].exists(),
           "an entry this gate leases stays; an unleased one goes")
    leases.release()
    expect(not leases.file.exists(), "release deletes the lease file")

print("gate tests: " + ("ok" if not failed else f"{failed} failed"))
sys.exit(1 if failed else 0)
