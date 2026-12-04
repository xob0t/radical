"""tools/vita-console/lock.py: Radical's lock for the shared Vita hardware, on lock files in a temp folder only (the
real locks are never taken: VITA_DEVICE_LOCK and RADICAL_VITA3K_LOCKS point every test elsewhere).

    python -I -m unittest discover -s tools/tests

- The default files are the ones the other sessions take: %LOCALAPPDATA%\vita-port-kit\vita-device.lock (matching
  vita-port-kit) and the shared vita3k-<n> folder.
- take / release / wait / status, holder checks, exit 75 when the lock stays held.
- run: the receipt its command gets (RADICAL_LOCKS, RADICAL_DEVICE_LOCK_PID, the lock file's pid line), which
  tools/vita-console/device.py checks; the lock is released however the command ends, with the command's code.
- A lock whose lock.py has ended is stale and taken over, but a person's hold on vita-device never is.
- A waiting taker gets the lock once it is released.
"""

import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
TOOLS = Path(__file__).resolve().parents[1] / "vita-console"
LOCK_PY = TOOLS / "lock.py"
_spec = importlib.util.spec_from_file_location("radical_vita_lock", LOCK_PY)
lock = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(lock)
_spec = importlib.util.spec_from_file_location("radical_vita_device", TOOLS / "device.py")
device = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(device)


@unittest.skipUnless(os.name == "nt", "lock.py is Windows-only")
class Lock(unittest.TestCase):
    def setUp(self):
        self.d = Path(tempfile.mkdtemp(prefix="radical-lock-test-"))
        self.env = {k: v for k, v in os.environ.items()
                    if k not in ("RADICAL_LOCKS", "RADICAL_LOCK", "RADICAL_DEVICE_LOCK_PID")}
        self.env["VITA_DEVICE_LOCK"] = str(self.d / "vita-device.lock")
        self.env["RADICAL_VITA3K_LOCKS"] = str(self.d / "vita3k")

    def tearDown(self):
        import shutil
        shutil.rmtree(self.d, ignore_errors=True)

    def lock_py(self, *args, timeout=60):
        return subprocess.run([sys.executable, "-I", str(LOCK_PY), *args], env=self.env, capture_output=True,
                              text=True, timeout=timeout)

    def test_default_files_are_the_shared_ones(self):
        kit = Path.home() / "AppData" / "Local" / "vita-port-kit"
        self.assertEqual(lock.path("vita-device", env={}), kit / "vita-device.lock")
        self.assertEqual(lock.path("vita-device", env={"LOCALAPPDATA": "D:/Local"}),
                         Path("D:/Local/vita-port-kit/vita-device.lock"))
        self.assertEqual(lock.path("vita-device", env={"VITA_PORT_KIT_HOME": "E:/kit"}),
                         Path("E:/kit/vita-device.lock"))
        config = self.d / "local.json"
        cfg = {"RADICAL_LOCAL_CONFIG": str(config), "SHARED": "S:/shared"}
        with self.assertRaises(lock.Refused):  # no local config: no folder for vita3k-<n>
            lock.path("vita3k-44", env=cfg)
        config.write_text('{"vita3k_locks": "%SHARED%/vita3k"}', encoding="utf-8")
        self.assertEqual(lock.path("vita3k-44", env=cfg), Path("S:/shared/vita3k/vita3k-44.lock"))
        self.assertEqual(lock.path("vita3k-44", env=dict(cfg, RADICAL_VITA3K_LOCKS="R:/locks")),
                         Path("R:/locks/vita3k-44.lock"))
        config.write_text("{}", encoding="utf-8")
        with self.assertRaises(lock.Refused):
            lock.path("vita3k-44", env=cfg)
        self.assertEqual(lock.path("vita-device", env={"VITA_DEVICE_LOCK": "X:/a.lock"}), Path("X:/a.lock"))
        for bad in ("vita-build", "vita3k-", "vita3k-4x", "../vita-device", ""):
            with self.subTest(bad=bad), self.assertRaises(lock.Refused):
                lock.path(bad, env={})
        # device.py checks the receipt Radical's run gives (and a vita-port-kit port's).
        self.assertEqual(lock.ENV_PREFIX, "RADICAL")
        self.assertIn(lock.ENV_PREFIX, device.RECEIPT_PREFIXES)
        self.assertEqual(device.LOCK_TOOL.resolve(), LOCK_PY.resolve())

    def test_fallback_refused_inside_the_other_consoles_run(self):
        """device.py's only_while_held on real processes: a run that holds the primary console's lock (its lock.py is
        an ancestor) is refused the fallback console; the primary being held by that very run isn't "busy"."""
        config = self.d / "local.json"
        config.write_text(json.dumps({"consoles": {
            "192.0.2.10": {"lock": self.env["VITA_DEVICE_LOCK"]},
            "192.0.2.11": {"lock": str(self.d / "b.lock"), "only_while_held": "192.0.2.10"}}}), encoding="utf-8")
        self.env["RADICAL_LOCAL_CONFIG"] = str(config)
        code = ("import importlib.util, sys\n"
                "s = importlib.util.spec_from_file_location('d', sys.argv[1])\n"
                "d = importlib.util.module_from_spec(s)\n"
                "s.loader.exec_module(d)\n"
                "try:\n"
                "    d.wrapper_env('192.0.2.11')\n"
                "except d.Failed as e:\n"
                "    print(e)\n"
                "    sys.exit(3)\n")
        r = self.lock_py("run", "vita-device", "alice: test", "--", sys.executable, "-I", "-c", code,
                         str(TOOLS / "device.py"))
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertIn("this run holds it", r.stdout)

    def test_take_release_wait_status(self):
        f = self.d / "vita3k" / "vita3k-7.lock"
        r = self.lock_py("take", "vita3k-7", "alice: test")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertRegex(f.read_text(encoding="utf-8"), r"^alice: test \d\d:\d\d\n$")
        r = self.lock_py("take", "vita3k-7", "bob: test")
        self.assertEqual(r.returncode, lock.NOT_TAKEN, r.stdout + r.stderr)
        self.assertIn("held by: alice: test", r.stdout)
        self.assertEqual(self.lock_py("wait", "vita3k-7").returncode, lock.NOT_TAKEN)
        self.assertIn("alice: test", self.lock_py("status").stdout)
        # "al" must not release "alice: ..."; bob can't either.
        for other in ("bob", "al"):
            r = self.lock_py("release", "vita3k-7", other)
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertTrue(f.exists())
        self.assertEqual(self.lock_py("release", "vita3k-7", "alice").returncode, 0)
        self.assertFalse(f.exists())
        self.assertEqual(self.lock_py("wait", "vita3k-7").returncode, 0)
        self.assertEqual(self.lock_py("release", "vita3k-7", "alice").returncode, 0)  # free: nothing to do

    def test_refusals(self):
        for args in (("take", "vita-build", "a: b"), ("take", "vita3k-1", "no name\nsecond line"),
                     ("take", "vita3k-1", ": no name"), ("take", "vita3k-1", "a: b", "--wait", "-1"),
                     ("run", "vita3k-1", "a: b")):
            with self.subTest(args=args):
                r = self.lock_py(*args)
                self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertFalse((self.d / "vita3k" / "vita3k-1.lock").exists())

    def test_run_gives_the_receipt_and_releases(self):
        f = self.d / "vita-device.lock"
        probe = ("import os, pathlib, sys; "
                 "t = pathlib.Path(os.environ['VITA_DEVICE_LOCK']).read_text(encoding='utf-8'); "
                 "print('LOCKS=' + os.environ['RADICAL_LOCKS']); print('LOCK=' + os.environ['RADICAL_LOCK']); "
                 "print('RECEIPT=' + os.environ['RADICAL_DEVICE_LOCK_PID']); print('FILE=' + t.splitlines()[1]); "
                 "sys.exit(3)")
        r = self.lock_py("run", "vita-device", "radical: test", "--", sys.executable, "-I", "-c", probe)
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)  # the command's own code
        out = dict(line.split("=", 1) for line in r.stdout.splitlines() if "=" in line)
        self.assertEqual(out["LOCKS"], "vita-device")
        self.assertEqual(out["LOCK"], "vita-device")
        self.assertEqual("pid " + out["RECEIPT"], out["FILE"])  # the lock file names the run that holds it
        self.assertFalse(f.exists(), "run left its lock")
        # Nested runs extend RADICAL_LOCKS.
        inner = [sys.executable, "-I", str(LOCK_PY), "run", "vita3k-3", "radical: inner", "--",
                 sys.executable, "-I", "-c", "import os; print(os.environ['RADICAL_LOCKS'])"]
        r = self.lock_py("run", "vita-device", "radical: outer", "--", *inner)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.strip().splitlines()[-1], "vita-device,vita3k-3")

    def test_stale_lock_taken_over_but_never_a_persons(self):
        f = self.d / "vita3k" / "vita3k-9.lock"
        f.parent.mkdir(parents=True)
        # This test process is alive, but it didn't start at FILETIME 1: the pid was reused, so the lock is stale.
        f.write_text(f"ghost: run 10:00\npid {os.getpid()} 1\n", encoding="utf-8")
        r = self.lock_py("take", "vita3k-9", "alice: test")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("removed the lock of ghost: run", r.stdout)
        self.assertTrue(f.read_text(encoding="utf-8").startswith("alice: test"))
        # A lock with no pid line (take) is never stale.
        r = self.lock_py("take", "vita3k-9", "bob: test")
        self.assertEqual(r.returncode, lock.NOT_TAKEN)
        # A person's hold on the console stays, even when its process has ended.
        dev = self.d / "vita-device.lock"
        dev.write_text(f"user: playing 10:00\npid {os.getpid()} 1\n", encoding="utf-8")
        r = self.lock_py("take", "vita-device", "radical: test")
        self.assertEqual(r.returncode, lock.NOT_TAKEN, r.stdout + r.stderr)
        self.assertTrue(dev.read_text(encoding="utf-8").startswith("user: playing"))

    def test_waiter_gets_the_lock_once_released(self):
        self.assertEqual(self.lock_py("take", "vita3k-5", "alice: test").returncode, 0)
        waiter = subprocess.Popen([sys.executable, "-I", str(LOCK_PY), "take", "vita3k-5", "bob: test", "--wait", "30"],
                                  env=self.env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            queue = self.d / "vita3k" / "vita3k-5.lock.queue"
            for _ in range(100):  # its ticket, in arrival order
                if list(queue.glob("*-vita3k-5.wait")):
                    break
                time.sleep(0.05)
            self.assertTrue(list(queue.glob("*-vita3k-5.wait")))
            self.assertEqual(self.lock_py("release", "vita3k-5", "alice").returncode, 0)
            out, _ = waiter.communicate(timeout=30)
        finally:
            if waiter.poll() is None:
                waiter.kill()
        self.assertEqual(waiter.returncode, 0, out)
        self.assertTrue((self.d / "vita3k" / "vita3k-5.lock").read_text(encoding="utf-8").startswith("bob: test"))
        self.assertEqual(list(queue.glob("*.wait")), [])


if __name__ == "__main__":
    unittest.main()
