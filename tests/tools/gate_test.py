"""Tests of tools/gate/gate.py's cache and lock helpers, the parts several gates on one PC share (docs/gate.md,
"Several gates at once"), and of --replay's verdict.

    python -I tests/tools/gate_test.py <radical checkout>
"""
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

print("gate tests: " + ("ok" if not failed else f"{failed} failed"))
sys.exit(1 if failed else 0)
