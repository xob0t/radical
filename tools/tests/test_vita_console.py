"""tools/vita-console's device.py and run.py on a fake console: no console, no network.

    python -I -m unittest discover -s tools/tests

- The host is bound to its lock: only 192.168.1.139 is driven, 192.168.1.151 and any other address are refused before
  a connection, and the lock receipt (RUB_LOCKS, VITA_DEVICE_LOCK, RUB_DEVICE_LOCK_PID, the lock file's pid line, a
  live lock.py) must be this host's own.
- Publishing by two renames is journalled: a rename whose reply is lost, or a publish cut off between the renames, is
  finished or undone from what is on the console, by the publish itself or by the next reconcile.
- Run markers and running apps block publishing until a quit is confirmed; pruning removes only the versions this
  stager wrote and verified; a recursive delete refuses names an FTP listing shouldn't give.
"""

import ftplib
import hashlib
import importlib.util
import json
import socket
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True
TOOLS = Path(__file__).resolve().parents[1] / "vita-console"
sys.path.insert(0, str(TOOLS))
_spec = importlib.util.spec_from_file_location("device", TOOLS / "device.py")
device = importlib.util.module_from_spec(_spec)
sys.modules["device"] = device
_spec.loader.exec_module(device)
_spec = importlib.util.spec_from_file_location("radical_console_run", TOOLS / "run.py")
run = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(run)

HOST = "192.168.1.139"
RECORD = ".radical-stage"
OWNER = "test stager"


class FakeConsole:
    """ux0: in memory, with the parts of device.Console the module's functions use. app is what perf names ("none"
    for no app); quit_all clears it unless stuck. fail_rename: {(a, b): "before" | "after"} raises a lost connection
    before or after the rename lands, once."""

    def __init__(self):
        self.host, self.files, self.dirs = HOST, {}, set()
        self.app, self.stuck, self.fail_rename, self.closed = "none", False, {}, 0
        self.commands = []

    def under(self, folder):
        return {k: v for k, v in self.files.items() if k.startswith(folder + "/")}

    def get_or_none(self, p):
        return self.files.get(p)

    def put_bytes(self, data, p):
        self.files[p] = bytes(data)

    def mkdirs(self, p):
        dev, _, rest = p.partition(":")
        parts = rest.split("/")
        for i in range(1, len(parts) + 1):
            self.dirs.add(dev + ":" + "/".join(parts[:i]))

    def exists(self, p):
        return p in self.dirs or p in self.files or bool(self.under(p))

    def listing(self, folder):
        if not self.exists(folder) or folder in self.files:
            return None
        names = {}
        for k in list(self.files) + list(self.dirs):
            if k.startswith(folder + "/"):
                rest = k[len(folder) + 1:]
                first = rest.split("/", 1)[0]
                is_dir = "/" in rest or k in self.dirs
                names[first] = names.get(first, False) or is_dir
        return [(n, d, 0) for n, d in names.items()]

    def rename(self, a, b):
        how = self.fail_rename.pop((a, b), None)
        if how == "before":
            raise EOFError("connection lost before the rename")
        assert self.exists(a) and not self.exists(b), (a, b)
        for k in list(self.under(a)):
            self.files[b + k[len(a):]] = self.files.pop(k)
        self.dirs = {b + d[len(a):] if d == a or d.startswith(a + "/") else d for d in self.dirs}
        if how == "after":
            raise EOFError("the reply was lost after the rename")

    def remove(self, p):
        if p not in self.files:
            raise ftplib.error_perm("550 no such file")
        del self.files[p]

    def rmdir(self, p):
        assert not self.under(p), p
        self.dirs.discard(p)

    def remove_tree(self, folder):
        device.remove_tree(self, folder)

    def cmd(self, chain, timeout=10):
        self.commands.append(chain)
        if chain.startswith("quit") and not self.stuck:
            self.app = "none"
        if chain == "perf":
            return f"clocks: cpu=444\napp: {self.app}\n"
        return ""

    def awake(self):
        pass

    def close(self):
        self.closed += 1


def put_version(c, folder, digest, files=None, owner=OWNER):
    c.mkdirs(folder)
    for name, data in (files or {"a.bin": digest.encode()}).items():
        c.files[f"{folder}/{name}"] = data
    c.files[f"{folder}/{RECORD}"] = (digest + "\n").encode()
    if owner:
        c.files[f"{folder}/{device.OWNER_FILE}"] = device.owner_marker(owner, digest)


def digest(n):
    return hashlib.sha256(str(n).encode()).hexdigest()


class Quick(unittest.TestCase):
    def setUp(self):
        p = mock.patch.object(device.time, "sleep", lambda s: None)
        p.start()
        self.addCleanup(p.stop)


class HostAndLock(unittest.TestCase):
    """Finding 1: the lock is the host's own, and a live one."""

    def setUp(self):
        self.home = Path(tempfile.mkdtemp(prefix="radical-lock-"))
        p = mock.patch.object(device, "lock_home", lambda: self.home)
        p.start()
        self.addCleanup(p.stop)
        self.lock = self.home / "vita-device.lock"
        self.lock.write_text("radical: test 12:00\npid 4242 777\n", encoding="utf-8")
        self.env = {"RUB_LOCKS": "vita-device", "RUB_DEVICE_LOCK_PID": "4242 777", "VITA_DEVICE_LOCK": str(self.lock)}
        self.alive = lambda pid: 777 if pid == 4242 else None

    def test_only_139(self):
        self.assertEqual(device.lock_file(HOST), self.lock)
        for host, why in (("192.168.1.151", "Mother Russia Bleeds"), ("192.168.1.13", "drive only"),
                          ("192.168.1.1390", "drive only"), ("", "no console host"), (None, "no console host")):
            with self.assertRaises(device.Failed) as e:
                device.lock_file(host)
            self.assertIn(why, str(e.exception))

    def test_wrapper_env_names_the_hosts_lock(self):
        env = device.wrapper_env(HOST, {"VITA_DEVICE_LOCK": str(self.home / "vita-device-151.lock"), "X": "1"})
        self.assertEqual((env["VITA_DEVICE_LOCK"], env["X"]), (str(self.lock), "1"))
        with self.assertRaises(device.Failed):
            device.wrapper_env("192.168.1.151")

    def test_live_receipt_accepted(self):
        self.assertEqual(device.require_lock(HOST, self.env, self.alive), self.lock)
        env = dict(self.env)
        del env["VITA_DEVICE_LOCK"]  # lock.py's default file is .139's
        self.assertEqual(device.require_lock(HOST, env, self.alive), self.lock)

    def test_close_after_a_timed_out_connection(self):
        """close() on a connection whose QUIT times out ends quietly, so the error that ended the step is the one shown
        (ftplib.all_errors is a tuple: nested in another except tuple it raised TypeError over the real error)."""
        c = device.Console(HOST, env=self.env, alive=self.alive)
        ftp = mock.Mock()
        ftp.quit.side_effect = OSError("cannot read from timed out object")
        c._ftp = ftp
        c.close()
        self.assertIsNone(c._ftp)
        ftp = mock.Mock()
        ftp.quit.side_effect = EOFError()
        c._ftp = ftp
        c.close()
        self.assertIsNone(c._ftp)

    def test_bad_receipts_refused(self):
        other = self.home / "vita-device-151.lock"
        other.write_text("mrb: run 12:00\npid 4242 777\n", encoding="utf-8")
        cases = {
            "no lock run": dict(self.env, RUB_LOCKS="vita-build"),
            ".151's lock": dict(self.env, VITA_DEVICE_LOCK=str(other)),
            "no receipt": {k: v for k, v in self.env.items() if k != "RUB_DEVICE_LOCK_PID"},
            "another run's": dict(self.env, RUB_DEVICE_LOCK_PID="4243 777"),
        }
        for what, env in cases.items():
            with self.subTest(what), self.assertRaises(device.Failed):
                device.require_lock(HOST, env, self.alive)
        with self.assertRaises(device.Failed):
            device.require_lock(HOST, self.env, lambda pid: None)  # its lock.py has ended
        self.lock.unlink()
        with self.assertRaises(device.Failed):
            device.require_lock(HOST, self.env, self.alive)  # nobody holds it

    def test_refused_host_never_connects(self):
        def no(*a, **k):
            raise AssertionError("connected")
        with mock.patch.object(socket, "create_connection", no), mock.patch.object(ftplib.FTP, "connect", no):
            for host in ("192.168.1.151", "10.0.0.5"):
                with self.assertRaises(device.Failed):
                    device.Console(host, env=self.env, alive=self.alive)
            c = device.Console(HOST, env=self.env, alive=self.alive)
            self.lock.write_text("someone: else 12:00\npid 99 1\n", encoding="utf-8")
            with self.assertRaises(device.Failed):  # checked again before connecting
                c.cmd("perf")


class Publish(Quick):
    """Finding 2: two renames, journalled; a lost reply or a cut is finished or undone from what is there."""
    DEST = "ux0:radical-data/game/Data"

    def setUp(self):
        super().setUp()
        self.c = FakeConsole()
        self.old, self.new = digest(1), digest(2)
        put_version(self.c, self.DEST, self.old)
        self.tmp = f"{self.DEST}.v-{self.new[:16]}.tmp-console"
        put_version(self.c, self.tmp, self.new, owner=None)
        self.aside = f"{self.DEST}.v-{self.old[:16]}"

    def at(self, folder):
        return self.c.files.get(f"{folder}/{RECORD}", b"").decode().strip()

    def journal(self):
        return [k for k in self.c.files if k.startswith(device.JOURNAL + "/")]

    def test_publish(self):
        device.publish(self.c, self.DEST, self.tmp, self.new, RECORD, OWNER, keep=2)
        self.assertEqual((self.at(self.DEST), self.at(self.aside)), (self.new, self.old))
        self.assertFalse(self.c.exists(self.tmp))
        self.assertEqual(self.journal(), [])
        self.assertEqual(json.loads(self.c.files[f"{self.DEST}/{device.OWNER_FILE}"])["owner"], OWNER)
        self.assertIn(f"{self.aside}/{device.RETIRED_FILE}", self.c.files)

    def test_unverified_not_published(self):
        del self.c.files[f"{self.tmp}/{RECORD}"]
        with self.assertRaises(device.Failed):
            device.publish(self.c, self.DEST, self.tmp, self.new, RECORD, OWNER, keep=2)
        self.assertEqual(self.at(self.DEST), self.old)

    def test_lost_replies_reconciled(self):
        for a, b, how in ((self.DEST, self.aside, "after"), (self.DEST, self.aside, "before"),
                          (self.tmp, self.DEST, "after"), (self.tmp, self.DEST, "before")):
            with self.subTest(rename=(a, b), lost=how):
                self.setUp()
                self.c.fail_rename = {(a, b): how}
                device.publish(self.c, self.DEST, self.tmp, self.new, RECORD, OWNER, keep=2)
                self.assertEqual(self.at(self.DEST), self.new)
                self.assertFalse(self.c.exists(self.tmp))
                self.assertEqual(self.journal(), [])
                self.assertGreaterEqual(self.c.closed, 1)  # reconnected before looking

    def cut_after_first_rename(self):
        intent = {"dest": self.DEST, "tmp": self.tmp, "aside": self.aside, "digest": self.new, "record": RECORD}
        self.c.mkdirs(device.JOURNAL)
        self.c.put_bytes(json.dumps(intent).encode(), device.intent_path(self.DEST))
        self.c.rename(self.DEST, self.aside)  # ... and the tool was killed here
        self.assertFalse(self.c.exists(self.DEST))

    def test_cut_between_renames_rolls_forward(self):
        self.cut_after_first_rename()
        device.reconcile(self.c)  # what a run or a staging does first
        self.assertEqual((self.at(self.DEST), self.at(self.aside)), (self.new, self.old))
        self.assertEqual(self.journal(), [])

    def test_cut_with_new_version_gone_rolls_back(self):
        self.cut_after_first_rename()
        for k in list(self.c.under(self.tmp)):
            del self.c.files[k]
        self.c.dirs.discard(self.tmp)
        device.reconcile(self.c)
        self.assertEqual(self.at(self.DEST), self.old)
        self.assertFalse(self.c.exists(self.aside))
        self.assertEqual(self.journal(), [])

    def test_intent_before_any_rename_finishes(self):
        intent = {"dest": self.DEST, "tmp": self.tmp, "aside": self.aside, "digest": self.new, "record": RECORD}
        self.c.mkdirs(device.JOURNAL)
        self.c.put_bytes(json.dumps(intent).encode(), device.intent_path(self.DEST))
        device.reconcile(self.c)
        self.assertEqual((self.at(self.DEST), self.at(self.aside)), (self.new, self.old))

    def test_foreign_intent_refused(self):
        self.c.mkdirs(device.JOURNAL)
        bad = {"dest": "ux0:data/radical", "tmp": self.tmp, "aside": None, "digest": self.new, "record": RECORD}
        self.c.put_bytes(json.dumps(bad).encode(), device.intent_path(bad["dest"]))
        with self.assertRaises(device.Failed):
            device.reconcile(self.c)


class RunsBlockPublishing(Quick):
    """Finding 4: a running app or a run's marker blocks publishing until a quit is confirmed."""
    DEST = "ux0:radical-data/game/texture-pack"

    def setUp(self):
        super().setUp()
        self.c = FakeConsole()
        put_version(self.c, self.DEST, digest(1))
        self.tmp = f"{self.DEST}.v-{digest(2)[:16]}.tmp-console"
        put_version(self.c, self.tmp, digest(2), owner=None)

    def publish(self):
        device.publish(self.c, self.DEST, self.tmp, digest(2), RECORD, OWNER, keep=1)

    def test_running_app_refused(self):
        self.c.app = "TNFR00001 T2D: NO FATE (Radical)"
        with self.assertRaises(device.Failed) as e:
            self.publish()
        self.assertIn("TNFR00001", str(e.exception))
        self.assertEqual(self.c.files[f"{self.DEST}/{RECORD}"].decode().strip(), digest(1))

    def test_perf_silent_refused(self):
        self.c.cmd = lambda chain, timeout=10: ""
        with self.assertRaises(device.Failed):
            self.publish()

    def test_marker_settled_then_published(self):
        device.mark_run(self.c, "TNFR00001", "run-1")
        self.c.app = "TNFR00001 T2D"
        self.publish()  # the marker's title is quit and that confirmed first
        self.assertEqual(self.c.listing(device.RUNS), [])
        self.assertEqual(self.c.files[f"{self.DEST}/{RECORD}"].decode().strip(), digest(2))
        self.assertIn("quit all", self.c.commands)

    def test_marker_that_cant_settle_blocks(self):
        device.mark_run(self.c, "TNFR00001", "run-1")
        self.c.app, self.c.stuck = "TNFR00001 T2D", True
        with self.assertRaises(device.Failed):
            self.publish()
        self.assertIn(f"{device.RUNS}/TNFR00001", self.c.files)
        self.assertTrue(self.c.exists(self.tmp))

    def test_end_run_keeps_marker_without_a_confirmed_quit(self):
        device.mark_run(self.c, "TNFR00001", "run-1")
        self.c.app, self.c.stuck = "TNFR00001 T2D", True
        self.assertFalse(device.end_run(self.c, "TNFR00001"))
        self.assertIn(f"{device.RUNS}/TNFR00001", self.c.files)
        self.c.stuck = False
        self.assertTrue(device.end_run(self.c, "TNFR00001"))
        self.assertNotIn(f"{device.RUNS}/TNFR00001", self.c.files)

    def test_end_run_after_a_reset(self):
        device.mark_run(self.c, "TNFR00001", "run-1")
        calls = {"n": 0}
        real = self.c.cmd

        def flaky(chain, timeout=10):
            calls["n"] += 1
            if calls["n"] <= 2:
                raise ConnectionResetError("reset")
            return real(chain, timeout)
        self.c.cmd = flaky
        self.c.app = "TNFR00001 T2D"
        self.assertTrue(device.end_run(self.c, "TNFR00001"))
        self.assertNotIn(f"{device.RUNS}/TNFR00001", self.c.files)


class Prune(Quick):
    """Finding 4: only versions this stager wrote and verified go."""
    PARENT = "ux0:radical-data/game"
    DEST = f"{PARENT}/texture-pack"

    def test_only_owned_and_verified(self):
        c = FakeConsole()
        put_version(c, self.DEST, digest(0))
        owned = []
        for i in (1, 2, 3):
            v = f"{self.DEST}.v-{digest(i)[:16]}"
            put_version(c, v, digest(i))
            c.files[f"{v}/{device.RETIRED_FILE}"] = str(1000 + i).encode()
            owned.append(v)
        foreign = f"{self.DEST}.v-{digest(4)[:16]}"
        put_version(c, foreign, digest(4), owner="another stager")
        unverified = f"{self.DEST}.v-{digest(5)[:16]}"
        put_version(c, unverified, digest(5))
        c.files[f"{unverified}/{RECORD}"] = b"something else\n"
        unmarked = f"{self.DEST}.v-{digest(6)[:16]}"
        put_version(c, unmarked, digest(6), owner=None)  # staged before owner markers
        mismatched = f"{self.DEST}.v-{digest(7)[:16]}"
        put_version(c, mismatched, digest(8))  # its name isn't its digest
        upload = f"{self.DEST}.v-{digest(9)[:16]}.tmp-console"
        put_version(c, upload, digest(9))
        foreign_upload = f"{self.DEST}.v-{digest(10)[:16]}.tmp-console"
        put_version(c, foreign_upload, digest(10), owner=None)
        other = f"{self.PARENT}/Data.v-{digest(11)[:16]}"
        put_version(c, other, digest(11))
        device.prune(c, self.DEST, 2, OWNER, RECORD)
        self.assertEqual([c.exists(v) for v in owned], [False, False, True])  # the newest put aside stays
        for kept in (self.DEST, foreign, unverified, unmarked, mismatched, foreign_upload, other):
            self.assertTrue(c.exists(kept), kept)
        self.assertFalse(c.exists(upload))


class Names(unittest.TestCase):
    """Finding 4: a recursive delete checks its folder, and every listed name, before it removes anything."""

    def test_plain_names(self):
        for ok in ("a.bin", "Terminator 2D_ NO FATE", "texture-pack.v-0123456789abcdef"):
            self.assertTrue(device.plain_name(ok), ok)
        for bad in ("", ".", "..", "a/b", "a\\b", " lead", "trail ", "nl\n", "\x7f"):
            self.assertFalse(device.plain_name(bad), repr(bad))

    def test_tree_roots(self):
        for ok in ("ux0:radical-data/t2d", "ux0:data/radical-game/TNFR00001/x", "ux0:data/radical-console/runs"):
            self.assertEqual(device.checked_tree(ok), ok)
        for bad in ("ux0:data/radical", "ux0:data", "ux0:radical-data", "ur0:data/radical-game/x", "ux0:app/X/y",
                    "ux0:radical-data/../app", "ux0:radical-data/t2d/", "ux0:data/radical-engine"):
            with self.assertRaises(device.Failed, msg=bad):
                device.checked_tree(bad)

    def test_bad_listing_removes_nothing(self):
        c = FakeConsole()
        folder = "ux0:radical-data/game/x"
        c.files[f"{folder}/a.bin"] = b"a"
        c.listing = lambda f: [("a.bin", False, 1), ("../../app", False, 1)]
        with self.assertRaises(device.Failed):
            device.remove_tree(c, folder)
        self.assertIn(f"{folder}/a.bin", c.files)

    def test_run_fetch_refuses_bad_names(self):
        c = FakeConsole()
        c.listing = lambda f: [("..", True, 0)]
        with self.assertRaises(device.Failed):
            run.fetch_folder(c, "ux0:data/radical-game/X", Path(tempfile.mkdtemp()))


class Saves(unittest.TestCase):
    """Finding 3: the saves fetched are the game's own folder, as the host logged it."""

    def test_saves_folder(self):
        line = ("I host     persistentDataPath ux0:data/radical/Terminator 2D_ NO FATE (there); temporaryCachePath "
                "ux0:data/radical/Terminator 2D_ NO FATE/temp (there); dataPath ...")
        self.assertEqual(run.saves_folder(line), "ux0:data/radical/Terminator 2D_ NO FATE")
        self.assertIsNone(run.saves_folder("no such line"))
        self.assertIsNone(run.saves_folder("persistentDataPath ux0:data/radical/a/b (there); x"))
        self.assertIsNone(run.saves_folder("persistentDataPath ux0:data/radical/.. (there); x"))

    def test_clear_saves_needs_the_hosts_line(self):
        d = Path(tempfile.mkdtemp(prefix="radical-verdict-"))
        base = "I host     env RADICAL_RUN_ID=r1\nI host     RESULT exit 0\n"
        (d / "radical.log").write_text(base, encoding="utf-8")
        self.assertIsNone(run.verdict(d, "r1", None))
        self.assertIn("clear", run.verdict(d, "r1", None, clear_saves=True))
        (d / "radical.log").write_text("I host     saves cleared: ux0:data/radical/G (1 files, 0 folders removed)\n"
                                       + base, encoding="utf-8")
        self.assertIsNone(run.verdict(d, "r1", None, clear_saves=True))


if __name__ == "__main__":
    unittest.main()
