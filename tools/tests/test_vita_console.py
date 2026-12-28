"""tools/vita-console's device.py and run.py on a fake console: no console, no network.

    python -I -m unittest discover -s tools/tests

- The host is bound to its lock by the local config (a temp one here): the consoles it lists are driven, each under
  its own lock file, a fallback console only while the other one's lock is held, and any other address (every
  address, with no config) is refused before a connection. The lock receipt (RADICAL_LOCKS, VITA_DEVICE_LOCK,
  RADICAL_DEVICE_LOCK_PID, the lock file's pid line, a live lock.py) must be this host's own. A vita-port-kit port's
  receipt (RUB_*) passes the same checks.
- Publishing by two renames is journalled: a rename whose reply is lost, or a publish cut off between the renames, is
  finished or undone from what is on the console, by the publish itself or by the next reconcile.
- Run markers and running apps block publishing until a quit is confirmed; pruning removes only the versions this
  stager wrote and verified; a recursive delete refuses names an FTP listing shouldn't give.
"""

import argparse
import contextlib
import ftplib
import hashlib
import importlib.util
import io
import json
import os
import re
import shutil
import socket
import struct
import sys
import tempfile
import time
import unittest
import zipfile
from pathlib import Path
from unittest import mock

REAL_SLEEP = time.sleep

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

HOST = "192.0.2.10"      # TEST-NET-1: the local config of HostAndLock lists it
FALLBACK = "192.0.2.11"  # listed too, used only while HOST's lock is held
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
        if a in self.files:
            self.files[b] = self.files.pop(a)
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

    def rest(self):
        self.commands.append("rest")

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
        self.addCleanup(shutil.rmtree, self.home)
        p = mock.patch.object(device, "lock_home", lambda: self.home)
        p.start()
        self.addCleanup(p.stop)
        self.other = Path(tempfile.mkdtemp(prefix="radical-lock-other-"))
        self.addCleanup(shutil.rmtree, self.other)
        self.config = self.home / "local.json"
        self.write_config({HOST: {"lock": str(self.home / "vita-device.lock")},
                           FALLBACK: {"lock": "%RADICAL_TEST_LOCKS%/console-b.lock", "only_while_held": HOST}})
        p = mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(self.config),
                                         "RADICAL_TEST_LOCKS": str(self.other)})
        p.start()
        self.addCleanup(p.stop)
        p = mock.patch.object(device, "ancestors", lambda: set())  # the fake lock.py pids are nobody's parent
        p.start()
        self.addCleanup(p.stop)
        self.lock = self.home / "vita-device.lock"
        self.lock.write_text("radical: test 12:00\npid 4242 777\n", encoding="utf-8")
        self.env = {"RADICAL_LOCKS": "vita-device", "RADICAL_DEVICE_LOCK_PID": "4242 777",
                    "VITA_DEVICE_LOCK": str(self.lock)}
        self.alive = lambda pid: 777 if pid == 4242 else None

    def write_config(self, consoles):
        self.config.write_text(json.dumps({"consoles": consoles}), encoding="utf-8")

    def test_known_consoles(self):
        self.assertEqual(device.lock_file(HOST), self.lock)
        self.assertEqual(device.lock_file(FALLBACK), self.other / "console-b.lock")
        for host, why in (("192.0.2.1", "drive only"), ("192.0.2.100", "drive only"), (HOST + "0", "drive only"),
                          ("", "no console host"), (None, "no console host")):
            with self.subTest(host=host), self.assertRaises(device.Failed) as e:
                device.lock_file(host)
            self.assertIn(why, str(e.exception))

    def test_no_local_config_refuses_every_host(self):
        self.config.unlink()
        for host in (HOST, FALLBACK):
            with self.subTest(host=host), self.assertRaises(device.Failed) as e:
                device.lock_file(host)
            self.assertIn("no local config", str(e.exception))
            with self.assertRaises(device.Failed):
                device.wrapper_env(host, {})
            with self.assertRaises(device.Failed):
                device.Console(host, env=self.env, alive=self.alive)

    def test_bad_tables_refused(self):
        for consoles in ({HOST: {"lock": str(self.lock)}, FALLBACK: {"lock": str(self.lock)}},  # a shared lock
                         {HOST: {}},                                                          # no lock
                         {HOST: {"lock": str(self.lock), "only_while_held": HOST}},          # its own fallback
                         {HOST: {"lock": str(self.lock), "only_while_held": "192.0.2.99"}}):  # an unlisted one
            self.write_config(consoles)
            with self.subTest(consoles=consoles), self.assertRaises(device.Failed):
                device.lock_file(HOST)

    def test_wrapper_env_names_the_hosts_lock(self):
        env = device.wrapper_env(HOST, {"VITA_DEVICE_LOCK": str(self.other / "console-b.lock"), "X": "1"})
        self.assertEqual((env["VITA_DEVICE_LOCK"], env["X"]), (str(self.lock), "1"))
        with mock.patch.object(device, "process_start", self.alive):  # HOST's lock is held (setUp)
            env = device.wrapper_env(FALLBACK, {"VITA_DEVICE_LOCK": str(self.lock)})
        self.assertEqual(env["VITA_DEVICE_LOCK"], str(self.other / "console-b.lock"))

    def fallback_run(self):
        """A run on FALLBACK, inside its own lock (lock.py pid 4243), while HOST's lock is held (pid 4242)."""
        lock_b = self.other / "console-b.lock"
        lock_b.write_text("radical: test 12:00\npid 4243 778\n", encoding="utf-8")
        env = dict(self.env, VITA_DEVICE_LOCK=str(lock_b), RADICAL_DEVICE_LOCK_PID="4243 778")
        return lock_b, env, (lambda pid: {4242: 777, 4243: 778}.get(pid))

    def test_fallback_only_while_the_other_is_held(self):
        lock_b, env, alive = self.fallback_run()
        self.assertEqual(device.Console(FALLBACK, env=env, alive=alive, mine=set()).lock, lock_b)
        with self.assertRaises(device.Failed) as e:  # HOST's lock.py has ended: HOST is free, so use it
            device.Console(FALLBACK, env=env, alive=lambda pid: 778 if pid == 4243 else None, mine=set())
        self.assertIn("only while", str(e.exception))
        self.lock.unlink()
        with self.assertRaises(device.Failed):
            device.Console(FALLBACK, env=env, alive=alive, mine=set())
        with self.assertRaises(device.Failed):
            device.wrapper_env(FALLBACK, {})
        self.lock.write_text("user: playing 12:00\n", encoding="utf-8")  # a `take` (no pid line) is held
        self.assertEqual(device.Console(FALLBACK, env=env, alive=alive, mine=set()).lock, lock_b)

    def test_fallback_refused_to_the_run_holding_the_other_lock(self):
        """Holding HOST's lock and starting a FALLBACK run under it (or wrapping one inside it) isn't "HOST is busy"."""
        lock_b, env, alive = self.fallback_run()
        with self.assertRaises(device.Failed) as e:
            device.Console(FALLBACK, env=env, alive=alive, mine={4242, 1})  # HOST's lock.py is an ancestor
        self.assertIn("this run holds it", str(e.exception))
        with mock.patch.object(device, "process_start", alive), mock.patch.object(device, "ancestors", lambda: {4242}):
            with self.assertRaises(device.Failed):
                device.wrapper_env(FALLBACK, {})
        with mock.patch.object(device, "process_start", alive), mock.patch.object(device, "ancestors", lambda: {99}):
            self.assertEqual(device.wrapper_env(FALLBACK, {})["VITA_DEVICE_LOCK"], str(lock_b))

    def test_fallback_run_ends_cleanly_after_the_other_lock_goes(self):
        """Admission only: once a FALLBACK run has started, HOST's lock going free (its run ended) doesn't stop the
        run's commands, so its end quits the title and removes its marker under FALLBACK's own lock."""
        lock_b, env, alive = self.fallback_run()
        c = device.Console(FALLBACK, env=env, alive=alive, mine=set())
        self.lock.unlink()  # HOST's run ended mid-way
        sent, removed = [], []

        class Sock:
            def __init__(self, *a, **k):
                self.out = [b""]

            def __enter__(self):
                return self

            def __exit__(self, *a):
                return False

            def sendall(self, data):
                sent.append(data.decode().strip())

            def settimeout(self, t):
                pass

            def recv(self, n):
                return b""

        ftp = mock.Mock()
        ftp.delete.side_effect = lambda path: removed.append(path)
        with mock.patch.object(socket, "create_connection", Sock), mock.patch.object(ftplib, "FTP", lambda: ftp), \
                mock.patch.object(device, "app_status", lambda con: "none"), \
                mock.patch.object(device.time, "sleep", lambda t: None):
            self.assertTrue(device.end_run(c, "TEST00001"))
        self.assertIn("quit all", sent)
        self.assertEqual(removed, [f"{device.RUNS}/TEST00001"])
        lock_b.unlink()  # FALLBACK's own lock is what every step checks
        with self.assertRaises(device.Failed):
            c.cmd("perf")

    def test_fallback_needs_its_own_lock(self):
        lock_b = self.other / "console-b.lock"
        lock_b.write_text("radical: test 12:00\npid 4242 777\n", encoding="utf-8")
        env = dict(self.env, VITA_DEVICE_LOCK=str(lock_b))
        self.lock.write_text("someone: else 12:00\n", encoding="utf-8")  # HOST is held by another run
        self.assertEqual(device.require_lock(FALLBACK, env, self.alive), lock_b)
        with self.assertRaises(device.Failed):  # holding HOST's lock doesn't cover FALLBACK
            device.require_lock(FALLBACK, self.env, self.alive)
        no_file = {k: v for k, v in self.env.items() if k != "VITA_DEVICE_LOCK"}
        with self.assertRaises(device.Failed):  # lock.py's default file is HOST's
            device.require_lock(FALLBACK, no_file, self.alive)

    def test_live_receipt_accepted(self):
        self.assertEqual(device.require_lock(HOST, self.env, self.alive), self.lock)
        env = dict(self.env)
        del env["VITA_DEVICE_LOCK"]  # lock.py's default file is HOST's
        self.assertEqual(device.require_lock(HOST, env, self.alive), self.lock)
        # A vita-port-kit port's lock.py (the RUB_ prefix) writes the same file and passes the same checks.
        kit = {"RUB_LOCKS": "vita-device", "RUB_DEVICE_LOCK_PID": "4242 777", "VITA_DEVICE_LOCK": str(self.lock)}
        self.assertEqual(device.require_lock(HOST, kit, self.alive), self.lock)
        with self.assertRaises(device.Failed):
            device.require_lock(HOST, dict(kit, RUB_DEVICE_LOCK_PID="4243 777"), self.alive)

    def test_lock_tool_is_radicals_own(self):
        self.assertEqual(device.LOCK_TOOL, TOOLS / "lock.py")
        self.assertTrue(device.LOCK_TOOL.is_file())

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
        other = self.other / "console-b.lock"
        other.write_text("other: run 12:00\npid 4242 777\n", encoding="utf-8")
        cases = {
            "no lock run": dict(self.env, RADICAL_LOCKS="vita3k-44"),
            "the other console's lock": dict(self.env, VITA_DEVICE_LOCK=str(other)),
            "no receipt": {k: v for k, v in self.env.items() if k != "RADICAL_DEVICE_LOCK_PID"},
            "another run's": dict(self.env, RADICAL_DEVICE_LOCK_PID="4243 777"),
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
            for host in ("192.0.2.1", "198.51.100.5"):
                with self.assertRaises(device.Failed):
                    device.Console(host, env=self.env, alive=self.alive)
            c = device.Console(HOST, env=self.env, alive=self.alive)
            self.lock.write_text("someone: else 12:00\npid 99 1\n", encoding="utf-8")
            with self.assertRaises(device.Failed):  # checked again before connecting
                c.cmd("perf")

    def test_ftp_rechecks_lock_on_reuse(self):
        """Console.ftp() checks the lock receipt on every call, even when reusing an open FTP session, and drops the
        socket without sending QUIT when the lock is lost."""
        c = device.Console(HOST, env=self.env, alive=self.alive)
        ftp = mock.Mock()
        c._ftp = ftp
        self.assertIs(c.ftp(), ftp)
        ftp.voidcmd.assert_called_once_with("NOOP")
        ftp.voidcmd.reset_mock()
        self.lock.write_text("someone: else 12:00\npid 99 1\n", encoding="utf-8")
        with self.assertRaises(device.Failed):
            c.ftp()
        ftp.voidcmd.assert_not_called()
        ftp.quit.assert_not_called()
        ftp.close.assert_called_once()
        self.assertIsNone(c._ftp)

    def test_close_drops_socket_without_quit_when_lock_invalid(self):
        """Console.close() drops the socket locally without sending QUIT once the lock receipt check fails."""
        c = device.Console(HOST, env=self.env, alive=self.alive)
        ftp = mock.Mock()
        c._ftp = ftp
        self.lock.write_text("someone: else 12:00\npid 99 1\n", encoding="utf-8")
        c.close()
        ftp.quit.assert_not_called()
        ftp.close.assert_called_once()
        self.assertIsNone(c._ftp)

    def test_exists_is_case_insensitive(self):
        """ux0: is exFAT and case-insensitive: exists() matches regardless of letter case."""
        c = device.Console(HOST, env=self.env, alive=self.alive)
        c.listing = lambda parent: [("Data", True, 0), ("Manifest.BIN", False, 16)] if parent == "ux0:radical-data/game" else None
        self.assertTrue(c.exists("ux0:radical-data/game/data"))
        self.assertTrue(c.exists("ux0:radical-data/game/DATA"))
        self.assertTrue(c.exists("ux0:radical-data/game/manifest.bin"))
        self.assertFalse(c.exists("ux0:radical-data/game/other"))

    def test_agent_retries_transient_ftp_drops(self):
        """Console.agent() survives transient LOST errors during polling and fails once the retry bound is hit."""
        c = device.Console(HOST, env=self.env, alive=self.alive)
        c._agent_ok = True
        c.mkdirs = mock.Mock()
        c.remove = mock.Mock()
        c.put_bytes = mock.Mock()
        c.cmd = mock.Mock(return_value="launched")
        c.awake = mock.Mock()
        c.close = mock.Mock()
        token = "0123456789abcdef"
        calls = {"n": 0}

        def flaky_get(path):
            calls["n"] += 1
            if calls["n"] in (1, 2):
                raise EOFError("dropped")
            if path.endswith("/result.txt"):
                return f"id {token}\ndf ux0: max 100 free 50 how appmgr\nDONE {token}\n".encode()
            return None

        c.get_or_none = flaky_get
        with mock.patch.object(device.secrets, "token_hex", return_value=token), \
                mock.patch.object(device.time, "sleep", lambda s: None):
            out = c.agent(["df ux0:"], seconds=60)
        self.assertEqual(out[0], f"id {token}")
        self.assertEqual(c.close.call_count, 2)

        c.close.reset_mock()
        c.get_or_none = mock.Mock(side_effect=ConnectionResetError("gone"))
        with mock.patch.object(device.secrets, "token_hex", return_value=token), \
                mock.patch.object(device.time, "sleep", lambda s: None), \
                self.assertRaises(device.Failed) as e:
            c.agent(["df ux0:"], seconds=600)
        self.assertIn(f"failed {device.AGENT_POLL_RETRIES} times in a row", str(e.exception))
        self.assertEqual(c.close.call_count, device.AGENT_POLL_RETRIES)

    def test_agent_handles_error_and_result_immediately(self):
        """Console.agent() raises error.txt immediately without reading progress.txt (so a drop on progress.txt can't
        hide the real agent error), and returns result.txt immediately without reading error.txt or progress.txt."""
        c = device.Console(HOST, env=self.env, alive=self.alive)
        c._agent_ok = True
        c.mkdirs = mock.Mock()
        c.remove = mock.Mock()
        c.put_bytes = mock.Mock()
        c.cmd = mock.Mock(return_value="launched")
        c.awake = mock.Mock()
        c.close = mock.Mock()
        token = "0123456789abcdef"
        seen = []

        def error_then_drop(path):
            seen.append(path)
            if path.endswith("/result.txt"):
                return None
            if path.endswith("/error.txt"):
                return f"id {token}\nwrite result.txt.tmp: 0x8001001C\n".encode()
            raise ConnectionResetError("progress read dropped")

        c.get_or_none = error_then_drop
        with mock.patch.object(device.secrets, "token_hex", return_value=token), \
                mock.patch.object(device.time, "sleep", lambda s: None), \
                self.assertRaises(device.Failed) as e:
            c.agent(["hash ux0:radical-data/game"], seconds=60, progress=lambda b: None)
        self.assertIn("0x8001001C", str(e.exception))
        self.assertEqual(seen, [f"{device.AGENT_DIR}/result.txt", f"{device.AGENT_DIR}/error.txt"])
        c.close.assert_not_called()

        seen.clear()

        def result_only(path):
            seen.append(path)
            if path.endswith("/result.txt"):
                return f"id {token}\ndf ux0: max 100 free 50 how appmgr\nDONE {token}\n".encode()
            raise ConnectionResetError("should not be read")

        c.get_or_none = result_only
        with mock.patch.object(device.secrets, "token_hex", return_value=token), \
                mock.patch.object(device.time, "sleep", lambda s: None):
            out = c.agent(["df ux0:"], seconds=60, progress=lambda b: None)
        self.assertEqual(out[0], f"id {token}")
        self.assertEqual(seen, [f"{device.AGENT_DIR}/result.txt"])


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

    def test_interrupted_journal_upload_is_cleaned_and_never_acted_on(self):
        """publish() uploads the intent to a .tmp-<hex> file and renames it into place; reconcile() removes leftover
        temporary intents (partial or complete) without acting on them or blocking later runs."""
        self.c.mkdirs(device.JOURNAL)
        partial_tmp = f"{device.intent_path(self.DEST)}.tmp-deadbeef"
        complete_tmp = f"{device.intent_path(self.DEST)}.tmp-01234567"
        intent = {"dest": self.DEST, "tmp": self.tmp, "aside": self.aside, "digest": self.new, "record": RECORD}
        self.c.put_bytes(b'{"dest": "ux0:rad', partial_tmp)
        self.c.put_bytes((json.dumps(intent) + "\n").encode(), complete_tmp)
        device.reconcile(self.c)
        self.assertEqual(self.journal(), [])
        # Neither temp intent was acted on: old DEST and staged tmp are untouched.
        self.assertEqual(self.at(self.DEST), self.old)
        self.assertEqual(self.at(self.tmp), self.new)
        self.assertFalse(self.c.exists(self.aside))

        # Verify publish() itself writes to .tmp-<hex> before renaming to the final .json path.
        writes = []
        real_put = self.c.put_bytes
        real_rename = self.c.rename
        renames = []
        self.c.put_bytes = lambda data, p: (writes.append(p), real_put(data, p))
        self.c.rename = lambda a, b: (renames.append((a, b)), real_rename(a, b))
        device.publish(self.c, self.DEST, self.tmp, self.new, RECORD, OWNER, keep=2)
        final = device.intent_path(self.DEST)
        self.assertNotIn(final, writes)
        journal_renames = [(a, b) for a, b in renames if b == final]
        self.assertEqual(len(journal_renames), 1)
        self.assertTrue(journal_renames[0][0].startswith(final + ".tmp-"))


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
        for ok in ("ux0:radical-data/t2d", "ux0:data/radical/MyGame", "ux0:data/radical-test/DEMO00001",
                   "ux0:data/radical-test/DEMO00001/run-1", "ux0:data/radical-game/TNFR00001",
                   "ux0:data/radical-game/TNFR00001/x", "ux0:data/radical-engine/shader-cache",
                   "ux0:data/radical-console/runs"):
            self.assertEqual(device.checked_tree(ok), ok)
        for bad in ("ux0:data/radical", "ux0:data/radical-test", "ux0:data/radical-game", "ux0:data/radical-engine",
                    "ux0:data/radical-console",
                    "ux0:data/other-app/saves", "ux0:data/radical-other/x", "ux0:data", "ux0:radical-data",
                    "ur0:data/radical-game/x", "ux0:app/X/y", "ux0:radical-data/../app", "ux0:radical-data/t2d/"):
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
        with tempfile.TemporaryDirectory() as folder, self.assertRaises(device.Failed):
            run.fetch_folder(c, "ux0:data/radical-game/X", Path(folder))


class Saves(unittest.TestCase):
    """Finding 3: the saves fetched are the game's own folder, as the host logged it."""

    def test_saves_folder(self):
        line = ("I host     persistentDataPath ux0:data/radical/Terminator 2D_ NO FATE (there); temporaryCachePath "
                "ux0:data/radical/Terminator 2D_ NO FATE/temp (there); dataPath ...")
        self.assertEqual(run.saves_folder(line), "ux0:data/radical/Terminator 2D_ NO FATE")
        tricky = ("I host     persistentDataPath ux0:data/radical/Demo (there); Deluxe (there); temporaryCachePath "
                  "ux0:data/radical/Demo (there); Deluxe/temp (there); dataPath ux0:radical-data/demo/Data (there); "
                  "streamingAssetsPath ux0:radical-data/demo/Data/StreamingAssets (none (the game has none)); "
                  "PlayerPrefs ux0:data/radical/Demo (there); Deluxe/PlayerPrefs.txt")
        self.assertEqual(run.saves_folder(tricky), "ux0:data/radical/Demo (there); Deluxe")
        tricky_missing = ("I host     persistentDataPath ux0:data/radical/Demo (MISSING); Deluxe (MISSING); "
                          "temporaryCachePath ux0:data/radical/Demo (MISSING); Deluxe/temp (MISSING); dataPath x")
        self.assertEqual(run.saves_folder(tricky_missing), "ux0:data/radical/Demo (MISSING); Deluxe")
        mismatched = ("I host     persistentDataPath ux0:data/radical/Demo (there); temporaryCachePath "
                      "ux0:data/radical/Other/temp (there); dataPath x")
        self.assertIsNone(run.saves_folder(mismatched))
        self.assertIsNone(run.saves_folder("no such line"))
        self.assertIsNone(run.saves_folder(
            "persistentDataPath ux0:data/radical/a/b (there); temporaryCachePath ux0:data/radical/a/b/temp (there); dataPath x"))
        self.assertIsNone(run.saves_folder(
            "persistentDataPath ux0:data/radical/.. (there); temporaryCachePath ux0:data/radical/../temp (there); dataPath x"))
        sandbox_line = ("I host     persistentDataPath ux0:data/radical-test/DEMO00001/My Game (there); "
                        "temporaryCachePath ux0:data/radical-test/DEMO00001/My Game/temp (there); dataPath x")
        self.assertEqual(run.saves_folder(sandbox_line), "ux0:data/radical-test/DEMO00001/My Game")
        harness_line = ("I host     persistentDataPath ux0:data/radical-game/DEMO00001/sandbox/My Game (there); "
                        "temporaryCachePath ux0:data/radical-game/DEMO00001/sandbox/My Game/temp (there); dataPath x")
        self.assertEqual(run.saves_folder(harness_line), "ux0:data/radical-game/DEMO00001/sandbox/My Game")
        self.assertIsNone(run.saves_folder(
            "persistentDataPath ux0:data/radical-test/../radical/Demo (there); "
            "temporaryCachePath ux0:data/radical-test/../radical/Demo/temp (there); dataPath x"))
        self.assertIsNone(run.saves_folder(
            "persistentDataPath ux0:data/radical-game/../sandbox/Demo (there); "
            "temporaryCachePath ux0:data/radical-game/../sandbox/Demo/temp (there); dataPath x"))

    def test_clear_saves_needs_the_hosts_line(self):
        d = Path(tempfile.mkdtemp(prefix="radical-verdict-"))
        self.addCleanup(shutil.rmtree, d)
        base = "I host     env RADICAL_RUN_ID=r1\nI host     RESULT exit 0\n"
        (d / "radical.log").write_text(base, encoding="utf-8")
        self.assertIsNone(run.verdict(d, "r1", None))
        self.assertIn("clear", run.verdict(d, "r1", None, clear_saves=True))
        self.assertIn("clear", run.verdict(d, "r1", None, clear_real_saves=True))
        (d / "radical.log").write_text("I host     saves cleared: ux0:data/radical/G (1 files, 0 folders removed)\n"
                                       + base, encoding="utf-8")
        self.assertIsNone(run.verdict(d, "r1", None, clear_saves=True))
        self.assertIsNone(run.verdict(d, "r1", None, clear_real_saves=True))
        # A sandboxed run must FAIL if the host ever cleared real saves under ux0:data/radical/.
        self.assertIn("sandbox violation", run.verdict(
            d, "r1", None, expected_save_root="ux0:data/radical-test/DEMO00001", backup_dir="/tmp/bak"
        ))


def make_sfo(title_id):
    key = b"TITLE_ID\0"
    val = title_id.encode("ascii") + b"\0"
    keys_off = 20 + 16
    data_off = keys_off + len(key)
    header = struct.pack("<4sIIII", b"\0PSF", 0x00000101, keys_off, data_off, 1)
    entry = struct.pack("<HHIII", 0, 0x0204, len(val), len(val), 0)
    return header + entry + key + val


def make_vpk(path, title_id, cfg_lines=()):
    with zipfile.ZipFile(path, "w") as z:
        z.writestr("sce_sys/param.sfo", make_sfo(title_id))
        if cfg_lines:
            z.writestr("radical-game.txt", "\n".join(cfg_lines) + "\n")


class RunValidation(Quick):
    """run.py validates inputs, paths and staged packs before installing the VPK or emptying the console folder."""

    def setUp(self):
        super().setUp()
        self.dir = Path(tempfile.mkdtemp(prefix="radical-run-val-"))
        self.addCleanup(shutil.rmtree, self.dir)
        self.out = self.dir / "out"
        self.out.mkdir()
        self.c = FakeConsole()
        self.c.size = lambda p: len(self.c.files[p]) if p in self.c.files else None
        self.c.installed = []
        self.c.install = lambda vpk: (self.c.installed.append(vpk), "Installed")[1]

    def _game_args(self, vpk, inp=None, env=()):
        return type("A", (), {
            "vpk": str(vpk), "out": str(self.out), "frames": 10, "seconds": 60,
            "env": list(env), "input": str(inp) if inp else None,
            "clear_saves": False, "keep_cache": False, "no_install": False,
        })()

    def _probe_args(self, vpk, tp=None, sha=None):
        return type("A", (), {
            "vpk": str(vpk), "out": str(self.out), "seconds": 60,
            "texture_pack": tp, "texture_pack_sha256": sha,
            "keep_cache": False, "no_install": False,
        })()

    def test_run_game_validates_before_install_or_empty(self):
        cache = "ux0:data/radical-game/DEMO00001/shader-cache/p.gxp"
        self.c.mkdirs("ux0:data/radical-game/DEMO00001/shader-cache")
        self.c.files[cache] = b"cached"
        self.c.files["ux0:radical-data/demo/Data/globalgamemanagers"] = b"ggm"

        # 1. Missing texture pack on console
        vpk = self.dir / "game.vpk"
        make_vpk(vpk, "DEMO00001", [
            "data ux0:radical-data/demo/Data",
            "texture_pack ux0:radical-data/demo/pack/manifest.bin",
        ])
        with self.assertRaises(SystemExit) as e:
            run.run_game(self.c, self._game_args(vpk))
        self.assertIn("texture pack", str(e.exception))
        self.assertEqual(self.c.installed, [])
        self.assertIn(cache, self.c.files)
        self.assertEqual(list(self.out.iterdir()), [])

        # 2. Bad texture_pack path in radical-game.txt
        bad_vpk = self.dir / "bad_tp.vpk"
        make_vpk(bad_vpk, "DEMO00001", [
            "data ux0:radical-data/demo/Data",
            "texture_pack ux0:data/other/manifest.bin",
        ])
        with self.assertRaises(SystemExit) as e:
            run.run_game(self.c, self._game_args(bad_vpk))
        self.assertIn("ux0:radical-data", str(e.exception))
        self.assertEqual(self.c.installed, [])
        self.assertIn(cache, self.c.files)

        # 3. Missing local --input script (even when pack is present)
        self.c.files["ux0:radical-data/demo/pack/manifest.bin"] = b"manifest"
        with self.assertRaises(SystemExit) as e:
            run.run_game(self.c, self._game_args(vpk, inp=self.dir / "missing.txt"))
        self.assertIn("input script", str(e.exception))
        self.assertEqual(self.c.installed, [])
        self.assertIn(cache, self.c.files)
        self.assertEqual(list(self.out.iterdir()), [])

    def test_run_probes_validates_before_install_or_empty(self):
        cache = f"{run.PROBE_OUT}/shader-cache/p.gxp"
        self.c.mkdirs(f"{run.PROBE_OUT}/shader-cache")
        self.c.files[cache] = b"cached"
        vpk = self.dir / "probes.vpk"
        make_vpk(vpk, run.PROBE_TITLE)

        # Bad sha256
        with self.assertRaises(SystemExit) as e:
            run.run_probes(self.c, self._probe_args(vpk, "ux0:radical-data/demo/pack/manifest.bin", "not-hex"))
        self.assertIn("64 hex digits", str(e.exception))
        self.assertEqual(self.c.installed, [])
        self.assertIn(cache, self.c.files)
        self.assertEqual(list(self.out.iterdir()), [])

        # Bad texture-pack path
        with self.assertRaises(SystemExit) as e:
            run.run_probes(self.c, self._probe_args(vpk, "ux0:data/other/manifest.bin", "a" * 64))
        self.assertIn("ux0:radical-data", str(e.exception))
        self.assertEqual(self.c.installed, [])
        self.assertIn(cache, self.c.files)
        self.assertEqual(list(self.out.iterdir()), [])

        # Missing manifest on console (well-formed path and digest, but not staged)
        pack_path = "ux0:radical-data/demo/pack/manifest.bin"
        want_sha = hashlib.sha256(b"real-manifest").hexdigest()
        with self.assertRaises(SystemExit) as e:
            run.run_probes(self.c, self._probe_args(vpk, pack_path, want_sha))
        self.assertIn("isn't on", str(e.exception))
        self.assertEqual(self.c.installed, [])
        self.assertIn(cache, self.c.files)
        self.assertEqual(list(self.out.iterdir()), [])

        # Manifest present on console with mismatched SHA-256
        self.c.files[pack_path] = b"different-manifest"
        with self.assertRaises(SystemExit) as e:
            run.run_probes(self.c, self._probe_args(vpk, pack_path, want_sha))
        self.assertIn("has SHA-256", str(e.exception))
        self.assertEqual(self.c.installed, [])
        self.assertIn(cache, self.c.files)
        self.assertEqual(list(self.out.iterdir()), [])

        # Path containing '..' anywhere (even inside a filename component) is rejected by hosts/vita/main.cpp
        dotdot_path = "ux0:radical-data/demo..v2/pack/manifest.bin"
        self.c.files[dotdot_path] = b"real-manifest"
        with self.assertRaises(SystemExit) as e:
            run.run_probes(self.c, self._probe_args(vpk, dotdot_path, want_sha))
        self.assertIn("..", str(e.exception))
        self.assertEqual(self.c.installed, [])
        self.assertEqual(list(self.out.iterdir()), [])

        # Request line exceeding the Vita probe's 399-byte buffer is rejected
        long_path = "ux0:radical-data/" + ("a" * 340) + "/manifest.bin"
        self.c.files[long_path] = b"real-manifest"
        with self.assertRaises(SystemExit) as e:
            run.run_probes(self.c, self._probe_args(vpk, long_path, want_sha))
        self.assertIn("399", str(e.exception))
        self.assertEqual(self.c.installed, [])

    def test_run_probes_streams_hash_and_enforces_64mib_cap(self):
        """run_probes hashes the manifest via streaming FTP RETR (never buffering whole) and rejects > 64 MiB
        both upfront via SIZE and mid-stream when SIZE is unavailable."""
        vpk = self.dir / "probes.vpk"
        make_vpk(vpk, run.PROBE_TITLE)
        pack_path = "ux0:radical-data/demo/pack/manifest.bin"
        chunks = [b"chunk-1-", b"chunk-2-", b"chunk-3"]
        want_sha = hashlib.sha256(b"".join(chunks)).hexdigest()

        class StreamingConsole(FakeConsole):
            def __init__(self, reported_size, stream_chunks):
                super().__init__()
                self._reported_size = reported_size
                self._stream_chunks = stream_chunks
                self.retr_calls = 0
                self.dropped = 0
                self.installed = []

            def size(self, p):
                return self._reported_size

            def _drop_ftp(self):
                self.dropped += 1

            def get_or_none(self, p):
                raise AssertionError("run_probes must stream via ftp().retrbinary instead of buffering with get_or_none")

            def ftp(self):
                outer = self

                class _Ftp:
                    def retrbinary(self, cmd, cb):
                        outer.retr_calls += 1
                        for ch in outer._stream_chunks:
                            cb(ch)

                return _Ftp()

        # 1. FTP SIZE > 64 MiB is rejected BEFORE issuing RETR
        big = StreamingConsole(run.PROBE_MANIFEST_MAX_BYTES + 1, chunks)
        with self.assertRaises(SystemExit) as e:
            run.run_probes(big, self._probe_args(vpk, pack_path, want_sha))
        self.assertIn("64 MiB", str(e.exception))
        self.assertEqual(big.retr_calls, 0)
        self.assertEqual(list(self.out.iterdir()), [])

        # 2. FTP SIZE unavailable (None), stream exceeds 64 MiB: aborts mid-stream and drops dirty FTP connection
        #    without reading further chunks.
        read_count = {"n": 0}

        def oversized_chunks():
            for _ in range(70):
                read_count["n"] += 1
                yield b"\x00" * (1 << 20)

        stream_big = StreamingConsole(None, oversized_chunks())
        with self.assertRaises(SystemExit) as e:
            run.run_probes(stream_big, self._probe_args(vpk, pack_path, want_sha))
        self.assertIn("64 MiB", str(e.exception))
        self.assertEqual(stream_big.retr_calls, 1)
        self.assertEqual(read_count["n"], 65)  # stopped immediately on the 65th 1 MiB chunk
        self.assertEqual(stream_big.dropped, 1)
        self.assertEqual(list(self.out.iterdir()), [])

        # 3. Valid streaming download matches SHA-256 and never calls get_or_none
        ok_c = StreamingConsole(sum(len(x) for x in chunks), chunks)
        got_size, got_sha = run.stream_sha256_or_none(ok_c, pack_path, run.PROBE_MANIFEST_MAX_BYTES)
        self.assertEqual(got_size, sum(len(x) for x in chunks))
        self.assertEqual(got_sha, want_sha)
        self.assertEqual(ok_c.retr_calls, 1)

    def test_run_game_streams_hash_and_enforces_64mib_cap(self):
        """run_game hashes its texture pack manifest via streaming FTP RETR (never buffering via get_or_none) and
        enforces the 64 MiB limit both via SIZE and mid-stream."""
        pack_path = "ux0:radical-data/demo/pack/manifest.bin"
        vpk = self.dir / "game-stream.vpk"
        make_vpk(vpk, "DEMO00001", [
            "data ux0:radical-data/demo/Data",
            f"texture_pack {pack_path}",
        ])
        chunks = [b"game-chunk-1-", b"game-chunk-2"]
        want_sha = hashlib.sha256(b"".join(chunks)).hexdigest()

        class GameStreamingConsole(FakeConsole):
            def __init__(self, reported_size, stream_chunks):
                super().__init__()
                self.files["ux0:radical-data/demo/Data/globalgamemanagers"] = b"ggm"
                self._reported_size = reported_size
                self._stream_chunks = stream_chunks
                self.retr_calls = 0
                self.dropped = 0
                self.installed = []

            def size(self, p):
                if p == pack_path:
                    return self._reported_size
                return len(self.files[p]) if p in self.files else None

            def _drop_ftp(self):
                self.dropped += 1

            def get_or_none(self, p):
                if p == pack_path:
                    raise AssertionError("run_game must stream via ftp().retrbinary instead of get_or_none")
                return super().get_or_none(p)

            def install(self, p):
                self.installed.append(p)
                return "Installed"

            def ftp(self):
                outer = self

                class _Ftp:
                    def retrbinary(self, cmd, cb):
                        outer.retr_calls += 1
                        for ch in outer._stream_chunks:
                            cb(ch)

                return _Ftp()

        # 1. FTP SIZE > 64 MiB rejected before RETR or install
        big = GameStreamingConsole(run.MANIFEST_MAX_BYTES + 1, chunks)
        with self.assertRaises(SystemExit) as e:
            run.run_game(big, self._game_args(vpk))
        self.assertIn("64 MiB", str(e.exception))
        self.assertEqual(big.retr_calls, 0)
        self.assertEqual(big.installed, [])
        self.assertEqual(list(self.out.iterdir()), [])

        # 2. SIZE unavailable, stream > 64 MiB aborts mid-stream and drops FTP connection
        read_count = {"n": 0}

        def oversized_chunks():
            for _ in range(70):
                read_count["n"] += 1
                yield b"\x00" * (1 << 20)

        stream_big = GameStreamingConsole(None, oversized_chunks())
        with self.assertRaises(SystemExit) as e:
            run.run_game(stream_big, self._game_args(vpk))
        self.assertIn("64 MiB", str(e.exception))
        self.assertEqual(stream_big.retr_calls, 1)
        self.assertEqual(read_count["n"], 65)
        self.assertEqual(stream_big.dropped, 1)
        self.assertEqual(stream_big.installed, [])
        self.assertEqual(list(self.out.iterdir()), [])

        # 3. Valid pack streams via ftp().retrbinary and pins RADICAL_TEXTURE_PACK_SHA256 in run.txt
        ok_c = GameStreamingConsole(sum(len(x) for x in chunks), chunks)
        ok_c.get = lambda p: ok_c.files[p]
        seen_on_console = {}

        def fake_launch(*args, **kwargs):
            seen_on_console["run.txt"] = ok_c.files.get("ux0:data/radical-game/DEMO00001/run.txt")
            return (b"", 1.0, "ended")

        with mock.patch.object(run, "launch_and_wait", side_effect=fake_launch), \
                contextlib.redirect_stdout(io.StringIO()):
            run.run_game(ok_c, self._game_args(vpk))
        self.assertEqual(ok_c.retr_calls, 1)
        self.assertIsNotNone(seen_on_console["run.txt"])
        self.assertIn(f"env RADICAL_TEXTURE_PACK_SHA256={want_sha}\n", seen_on_console["run.txt"].decode("utf-8"))
        self.assertNotIn("ux0:data/radical-game/DEMO00001/run.txt", ok_c.files)
        local_runs = list(self.out.glob("*-console/run.txt"))
        self.assertEqual(len(local_runs), 1)
        self.assertIn(f"env RADICAL_TEXTURE_PACK_SHA256={want_sha}\n", local_runs[0].read_text(encoding="utf-8"))

    def test_run_game_cleans_up_run_and_input_txt(self):
        """run_game removes run.txt and input.txt from the console on exit, on failure, and across a dropped FTP socket."""
        vpk = self.dir / "game-cleanup.vpk"
        make_vpk(vpk, "DEMO00001", ["data ux0:radical-data/demo/Data"])
        inp = self.dir / "script.txt"
        inp.write_text("0 press cross\n", encoding="utf-8")
        out_dir = "ux0:data/radical-game/DEMO00001"
        run_path = f"{out_dir}/run.txt"
        inp_path = f"{out_dir}/input.txt"

        def make_console():
            c = FakeConsole()
            c.files["ux0:radical-data/demo/Data/globalgamemanagers"] = b"ggm"
            c.size = lambda p: len(c.files[p]) if p in c.files else None
            c.get = lambda p: c.files[p]
            c.install = lambda p: "Installed"
            c.put = lambda src, dst: c.put_bytes(Path(src).read_bytes(), dst)
            return c

        # 1. Normal completion: both present during run, both removed after, local run.txt kept.
        c1 = make_console()
        during = {}

        def fake_launch(*args, **kwargs):
            during["run"] = run_path in c1.files
            during["inp"] = inp_path in c1.files
            return (b"", 1.0, "ended")

        with mock.patch.object(run, "launch_and_wait", side_effect=fake_launch), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            run.run_game(c1, self._game_args(vpk, inp=inp))
        self.assertEqual(during, {"run": True, "inp": True})
        self.assertNotIn(run_path, c1.files)
        self.assertNotIn(inp_path, c1.files)
        self.assertEqual(len(list(self.out.glob("*-console/run.txt"))), 1)

        # 2. Exception during launch_and_wait: finally still removes both files.
        out2 = self.dir / "out2"
        out2.mkdir()
        c2 = make_console()
        args2 = self._game_args(vpk, inp=inp)
        args2.out = str(out2)
        with mock.patch.object(run, "launch_and_wait", side_effect=RuntimeError("boom")), \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(RuntimeError):
                run.run_game(c2, args2)
        self.assertNotIn(run_path, c2.files)
        self.assertNotIn(inp_path, c2.files)

        # 3. Dropped FTP socket on first remove: reconnects via close() and deletes on retry.
        out3 = self.dir / "out3"
        out3.mkdir()
        c3 = make_console()
        closes = []
        dropped_once = {"done": False}
        orig_remove = c3.remove

        def flaky_remove(p):
            if p == run_path and not dropped_once["done"]:
                dropped_once["done"] = True
                raise EOFError("stale ftp socket")
            return orig_remove(p)

        c3.remove = flaky_remove
        c3.close = lambda: closes.append(1) if dropped_once["done"] else None
        args3 = self._game_args(vpk, inp=inp)
        args3.out = str(out3)
        with mock.patch.object(run, "launch_and_wait", return_value=(b"", 1.0, "ended")), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            run.run_game(c3, args3)
        self.assertEqual(len(closes), 1)
        self.assertNotIn(run_path, c3.files)
        self.assertNotIn(inp_path, c3.files)

    def test_run_game_bench_skips_staged_data_and_pack(self):
        """run_game with RADICAL_BENCH_ENTRY=<non-empty> does not require staged game data or texture pack."""
        vpk = self.dir / "game-bench.vpk"
        make_vpk(vpk, "DEMO00001", [
            "data ux0:radical-data/demo/Data",
            "texture_pack ux0:radical-data/demo/pack/manifest.bin",
        ])
        c = FakeConsole()
        c.size = lambda p: len(c.files[p]) if p in c.files else None
        c.get = lambda p: c.files[p]
        c.install = lambda p: "Installed"
        seen = {}

        def fake_launch(*args, **kwargs):
            seen["run.txt"] = c.files.get("ux0:data/radical-game/DEMO00001/run.txt")
            return (b"", 1.0, "ended")

        args = self._game_args(vpk)
        args.env = ["RADICAL_BENCH_ENTRY=RubCompat.RubBench::Run"]
        with mock.patch.object(run, "launch_and_wait", side_effect=fake_launch), \
                contextlib.redirect_stdout(io.StringIO()):
            run.run_game(c, args)
        self.assertIsNotNone(seen["run.txt"])
        text = seen["run.txt"].decode("utf-8")
        self.assertIn("env RADICAL_BENCH_ENTRY=RubCompat.RubBench::Run\n", text)
        self.assertNotIn("RADICAL_TEXTURE_PACK_SHA256", text)

    def test_run_game_emits_arg_lines_and_rejects_newlines(self):
        """run_game writes repeatable --arg values as `arg <value>` lines in run.txt and rejects newlines."""
        vpk = self.dir / "game-args.vpk"
        make_vpk(vpk, "DEMO00001", ["data ux0:radical-data/demo/Data", "texture_pack none"])
        c = FakeConsole()
        c.files["ux0:radical-data/demo/Data/globalgamemanagers"] = b"ggm"
        c.size = lambda p: len(c.files[p]) if p in c.files else None
        c.get = lambda p: c.files[p]
        c.install = lambda p: "Installed"
        seen = {}

        def fake_launch(*args, **kwargs):
            seen["run.txt"] = c.files.get("ux0:data/radical-game/DEMO00001/run.txt")
            return (b"", 1.0, "ended")

        args = self._game_args(vpk)
        args.arg = ["-diag", "-route", "Menu@60;Level 1-1@120"]
        with mock.patch.object(run, "launch_and_wait", side_effect=fake_launch), \
                contextlib.redirect_stdout(io.StringIO()):
            run.run_game(c, args)
        text = seen["run.txt"].decode("utf-8")
        self.assertIn("arg -diag\n", text)
        self.assertIn("arg -route\n", text)
        self.assertIn("arg Menu@60;Level 1-1@120\n", text)

        bad = self._game_args(vpk)
        bad.arg = ["ok", "bad\nline"]
        with self.assertRaises(SystemExit):
            run.run_game(c, bad)


class Screen(Quick):
    """--screen off (the default): run.txt asks the game host for a black screen, and the display goes off after the
    run and after the console agent answers; --screen on leaves the screen alone."""

    def setUp(self):
        super().setUp()
        tmp = tempfile.TemporaryDirectory(prefix="radical-screen-")
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)

    def _run(self, screen=None, env=()):
        vpk = self.dir / "game.vpk"
        make_vpk(vpk, "DEMO00001", ["data ux0:radical-data/demo/Data", "texture_pack none"])
        c = FakeConsole()
        c.files["ux0:radical-data/demo/Data/globalgamemanagers"] = b"ggm"
        c.size = lambda p: len(c.files[p]) if p in c.files else None
        c.get = lambda p: c.files[p]
        c.install = lambda p: "Installed"
        seen = {}

        def fake_launch(*args, **kwargs):
            seen["run.txt"] = c.files["ux0:data/radical-game/DEMO00001/run.txt"].decode("utf-8")
            seen["rested"] = "rest" in c.commands
            return (b"", 1.0, "ended")

        kw = dict(vpk=str(vpk), out=str(self.dir / "out"), frames=10, seconds=60, env=list(env), input=None,
                  clear_saves=False, keep_cache=False, no_install=False)
        if screen is not None:
            kw["screen"] = screen
        with mock.patch.object(run, "launch_and_wait", side_effect=fake_launch), \
                contextlib.redirect_stdout(io.StringIO()):
            run.run_game(c, argparse.Namespace(**kw))
        return seen, c

    def test_off_by_default(self):
        seen, c = self._run()
        self.assertNotIn("RADICAL_VITA_SCREEN", seen["run.txt"])  # panel off replaces the engine shim
        self.assertFalse(seen["rested"])  # not while the game runs
        self.assertEqual(c.commands[-1], "rest")  # after it, also after run.txt is gone
        self.assertNotIn("ux0:data/radical-game/DEMO00001/run.txt", c.files)

    def test_on(self):
        seen, _ = self._run(screen="on")
        self.assertNotIn("RADICAL_VITA_SCREEN", seen["run.txt"])

    def test_cli(self):
        for what in ("game", "ab", "probes"):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                run.main(["--host", HOST, what, "--vpk", "x", "--out", "y", "--screen", "dim"])

    def test_console_rest_and_awake_panel(self):
        help_with_panel = "Command\t\tDescription\nhelp\t\tDisplay\nnosleep\t\tControl\npanel\t\tPanel\nscreen\t\tScreen\n"
        help_legacy = "Command\t\tDescription\nhelp\t\tDisplay\nnosleep\t\tControl\nscreen\t\tScreen\n"
        with mock.patch.object(device, "require_lock", return_value=None), \
                mock.patch.object(device, "check_fallback", return_value=None):
            with self.assertRaises(ValueError):
                device.Console(HOST, screen="dim")

            sent = []
            off = device.Console(HOST)
            on = device.Console(HOST, screen="on")
            for con in (off, on):
                con.cmd = lambda chain, timeout=10, con=con: (
                    help_with_panel if chain == "help" else (sent.append((con.screen, chain)) or "")
                )
                con.awake()
                con.keep_awake()
                con.rest()
            self.assertEqual(sent, [
                ("off", "nosleep on; screen on; wait 500ms; panel off"),
                ("off", "nosleep on"),
                ("off", "nosleep on; panel off"),
                ("on", "nosleep on; screen on; panel on"),
                ("on", "nosleep on; screen on"),
            ])

            # Legacy vitacompanion without `panel` falls back to `screen on` / `screen off`.
            legacy_sent = []
            legacy = device.Console(HOST)
            legacy.cmd = lambda chain, timeout=10: (
                help_legacy if chain == "help" else (legacy_sent.append(chain) or "")
            )
            legacy.awake()
            legacy.keep_awake()
            legacy.rest()
            self.assertEqual(legacy_sent, [
                "nosleep on; screen on",
                "nosleep on; screen on",
                "nosleep on; screen off",
            ])

            def broken(chain, timeout=10):
                raise OSError("no route")
            off.cmd = broken
            off.rest()  # best effort: never raises from a cleanup path

    def test_shell_screenshot_refused(self):
        with mock.patch.object(device, "require_lock", return_value=None), \
                mock.patch.object(device, "check_fallback", return_value=None):
            con = device.Console(HOST)
        con.check_lock = mock.Mock(side_effect=AssertionError("nothing may connect"))
        for chain in ("screenshot ux0:data/x.bmp", "nosleep on; Screenshot ux0:data/x.bmp", " screenshot"):
            with self.assertRaises(device.Failed):
                con.cmd(chain)
        device.refuse_shell_screenshot("nosleep on; screen on")  # everything else goes through

    def test_agent_rests_after_its_answer(self):
        help_with_panel = "Command\t\tDescription\nhelp\t\tDisplay\npanel\t\tPanel\nscreen\t\tScreen\n"
        with mock.patch.object(device, "require_lock", return_value=None), \
                mock.patch.object(device, "check_fallback", return_value=None):
            con = device.Console(HOST)
        sent = []
        con.cmd = lambda chain, timeout=10: (
            help_with_panel if chain == "help" else (sent.append(chain) or "")
        )
        con.ensure_agent = lambda: None
        con.mkdirs = con.remove = con.put_bytes = lambda *a, **k: None
        con._agent_answer = mock.Mock(side_effect=device.Failed("no answer"))
        with mock.patch.object(device.time, "sleep"), self.assertRaises(device.Failed):
            con.agent(["df ux0:"])
        self.assertEqual(sent[-1], "nosleep on; panel off")
        self.assertIn("nosleep on; screen on; wait 500ms; panel off", sent)

    def test_stock_vitacompanion_capabilities_and_fallbacks(self):
        stock_help = (
            "Command\t\tDescription\n"
            "help\t\tDisplay this help screen\n"
            "launch\t\tLaunch an app\n"
            "nosleep\t\tControl sleep\n"
            "panel\t\tPanel\n"
            "promote\t\tPromote dir\n"
            "quit\t\tQuit app\n"
            "screen\t\tScreen\n"
        )
        cmds = device.parse_help_commands(stock_help)
        self.assertEqual(cmds, frozenset({"help", "launch", "nosleep", "panel", "promote", "quit", "screen"}))

        with mock.patch.object(device, "require_lock", return_value=None), \
                mock.patch.object(device, "check_fallback", return_value=None):
            con = device.Console(HOST)
        sent = []
        uploaded = {}
        removed_trees = []

        def fake_cmd(chain, timeout=10):
            sent.append(chain)
            if chain == "help":
                return stock_help
            if chain == "quit all":
                return "Apps quit."
            if chain.startswith("promote "):
                return "Promoted."
            return ""

        con.cmd = fake_cmd
        con.listing = lambda p: []
        con.mkdirs = lambda p: None
        con.put_bytes = lambda data, path: uploaded.__setitem__(path, data)
        con.remove_tree = lambda p: removed_trees.append(p)
        con.check_lock = lambda: None

        self.assertTrue(con.has_cmd("panel"))
        self.assertFalse(con.has_cmd("perf"))
        self.assertFalse(con.has_cmd("install"))
        self.assertIsNone(device.app_status(con))
        with mock.patch.object(device.time, "sleep"), contextlib.redirect_stdout(io.StringIO()):
            device.require_idle(con)
        self.assertNotIn("perf", sent)

        vpk = self.dir / "stock.vpk"
        make_vpk(vpk, "DEMO00001", ["data ux0:radical-data/demo/Data"])
        with contextlib.redirect_stdout(io.StringIO()):
            reply = con.install(str(vpk))
        self.assertEqual(reply, "Promoted.")
        self.assertTrue(any(p.endswith("/radical-game.txt") for p in uploaded))
        self.assertTrue(any(p.endswith("/sce_sys/param.sfo") for p in uploaded))
        self.assertEqual(len(removed_trees), 1)

    def test_usb_host_routes_through_usb_transport(self):
        import types
        fake_usb = mock.MagicMock()
        fake_usb.command.side_effect = lambda chain, timeout=20: (
            "Command\t\tDescription\nhelp\t\tHelp\ninstall\t\tInstall\npanel\t\tPanel\n"
            if chain == "help" else "Installed DEMO00001."
        )
        fake_usb.get_bytes.return_value = b"hello"
        fake_usb.stat.return_value = (False, 5)
        fake_usb.listing.return_value = [("a.txt", False, 5)]
        fake_mod = types.SimpleNamespace(Vita=mock.Mock(return_value=fake_usb))

        with mock.patch.object(device, "require_lock", return_value=None), \
                mock.patch.object(device, "check_fallback", return_value=None), \
                mock.patch.object(device, "_usb_transport", return_value=fake_mod):
            con = device.Console("usb:COM4")
            self.assertTrue(con.is_usb)
            self.assertEqual(con.get("ux0:data/a.txt"), b"hello")
            self.assertEqual(con.size("ux0:data/a.txt"), 5)
            self.assertEqual(con.listing("ux0:data"), [("a.txt", False, 5)])
            vpk = self.dir / "usb.vpk"
            make_vpk(vpk, "DEMO00001", ["data ux0:radical-data/demo/Data"])
            with contextlib.redirect_stdout(io.StringIO()):
                reply = con.install(str(vpk))
            self.assertEqual(reply, "Installed DEMO00001.")
            fake_usb.put_file.assert_called_once()
            fake_mod.Vita.assert_called_once_with("COM4")
            con.close()
            fake_usb.close.assert_called_once()


class SizedFakeConsole(FakeConsole):
    """FakeConsole whose listing(), size(), get(), put(), and install() behave like a real Vita over FTP."""

    def __init__(self, host=HOST):
        super().__init__()
        self.host = host
        self.installed = []
        self.puts = []

    def size(self, p):
        return len(self.files[p]) if p in self.files else None

    def get(self, p):
        if p not in self.files:
            raise ftplib.error_perm(f"550 {p}")
        return self.files[p]

    def put(self, src, dst):
        self.put_bytes(Path(src).read_bytes(), dst)

    def put_bytes(self, data, p):
        self.puts.append(p)
        super().put_bytes(data, p)

    def listing(self, folder):
        if not self.exists(folder) or folder in self.files:
            return None
        names = {}
        for k in list(self.files) + list(self.dirs):
            if k.startswith(folder + "/"):
                rest = k[len(folder) + 1:]
                first = rest.split("/", 1)[0]
                is_dir = "/" in rest or k in self.dirs
                sz = 0 if is_dir else len(self.files.get(f"{folder}/{first}", b""))
                prev_dir, prev_sz = names.get(first, (False, 0))
                names[first] = (prev_dir or is_dir, 0 if (prev_dir or is_dir) else sz)
        return [(n, d, sz) for n, (d, sz) in names.items()]

    def install(self, vpk):
        self.installed.append(str(vpk))
        tid, _ = run.vpk_info(vpk)
        app_dir = f"ux0:app/{tid}"
        for k in list(self.files):
            if k.startswith(app_dir + "/"):
                del self.files[k]
        self.mkdirs(app_dir)
        with zipfile.ZipFile(vpk) as z:
            for info in z.infolist():
                if info.is_dir():
                    continue
                rel = info.filename.replace("\\", "/").lstrip("/")
                self.files[f"{app_dir}/{rel}"] = z.read(info)
        # Simulate Vita promoter metadata files added on full install.
        self.files[f"{app_dir}/sce_sys/package/head.bin"] = b"HEAD" * 8
        self.files[f"{app_dir}/sce_sys/package/work.bin"] = b"WORK" * 8
        return "Installed"


def put_staged_data(c, data_dir, stage_sha, files, owner="stager"):
    """Populates a staged game data folder on FakeConsole matching stage_data.py's metadata files."""
    c.mkdirs(data_dir)
    manifest_entries = []
    for rel, data in sorted(files.items()):
        c.files[f"{data_dir}/{rel}"] = data
        manifest_entries.append({
            "name": rel,
            "size": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
        })
    c.files[f"{data_dir}/.radical-stage"] = (stage_sha + "\n").encode()
    c.files[f"{data_dir}/.radical-stage.json"] = (json.dumps({
        "digest": stage_sha,
        "files": manifest_entries,
    }) + "\n").encode()
    if owner:
        c.files[f"{data_dir}/{device.OWNER_FILE}"] = device.owner_marker(owner, stage_sha)


def make_full_vpk(path, title_id="DEMO00001", eboot=b"EBOOT-V1", shader_cache=b"GXP-PACK-V1",
                  cfg_lines=("data ux0:radical-data/demo/Data",), extra=None):
    with zipfile.ZipFile(path, "w") as z:
        z.writestr("sce_sys/param.sfo", make_sfo(title_id))
        if eboot is not None:
            z.writestr("eboot.bin", eboot)
        if cfg_lines:
            z.writestr("radical-game.txt", "\n".join(cfg_lines) + "\n")
        if shader_cache is not None:
            z.writestr("shader-cache.bin", shader_cache)
        for rel, data in (extra or {}).items():
            z.writestr(rel, data)


class DeployAndIntegrity(Quick):
    """eboot-only deploy, full-install fallback, and pre-run integrity verification."""

    def setUp(self):
        super().setUp()
        self.dir = Path(tempfile.mkdtemp(prefix="radical-deploy-"))
        self.addCleanup(shutil.rmtree, self.dir)

    def test_eboot_only_deploy_and_up_to_date(self):
        c = SizedFakeConsole()
        v1 = self.dir / "v1.vpk"
        v2 = self.dir / "v2.vpk"
        make_full_vpk(v1, eboot=b"EBOOT-OLD-1111", extra={"cg/a.cg": b"shader-a"})
        make_full_vpk(v2, eboot=b"EBOOT-NEW-22222222", extra={"cg/a.cg": b"shader-a"})

        # 1. Not installed -> full install
        with contextlib.redirect_stdout(io.StringIO()):
            r1 = run.deploy_vpk(c, v1, run.inspect_vpk(v1), mode="auto")
        self.assertEqual(r1["method"], "full")
        self.assertEqual(len(c.installed), 1)

        # 2. Same VPK again -> up-to-date (no install, no eboot upload)
        c.puts.clear()
        with contextlib.redirect_stdout(io.StringIO()):
            r_same = run.deploy_vpk(c, v1, run.inspect_vpk(v1), mode="auto")
        self.assertEqual(r_same["method"], "up-to-date")
        self.assertEqual(len(c.installed), 1)
        self.assertEqual(c.puts, [])

        # 3. Code-only change: uploads to temp name, verifies SHA-256, atomically swaps into eboot.bin with no leftovers
        c.puts.clear()
        with contextlib.redirect_stdout(io.StringIO()):
            r2 = run.deploy_vpk(c, v2, run.inspect_vpk(v2), mode="auto")
        self.assertEqual(r2["method"], "eboot-only")
        self.assertEqual(len(c.installed), 1)  # no promoter reinstall
        self.assertEqual(len(c.puts), 1)
        self.assertTrue(c.puts[0].startswith("ux0:app/DEMO00001/eboot.bin.tmp-"))
        self.assertEqual(c.files["ux0:app/DEMO00001/eboot.bin"], b"EBOOT-NEW-22222222")
        leftovers = [k for k in c.files if ".tmp-" in k or ".bak-" in k]
        self.assertEqual(leftovers, [])

    def test_atomic_eboot_swap_recovers_from_partial_upload_corrupt_readback_and_rename_failure(self):
        v1 = self.dir / "v1.vpk"
        v2 = self.dir / "v2.vpk"
        make_full_vpk(v1, eboot=b"EBOOT-GOOD-LIVE-1111", extra={"cg/a.cg": b"shader-a"})
        make_full_vpk(v2, eboot=b"EBOOT-NEW-CANDIDATE!", extra={"cg/a.cg": b"shader-a"})
        meta2 = run.inspect_vpk(v2)

        # 1. Partial/dropped temp upload: live eboot untouched, temp removed, falls back to full install
        c1 = SizedFakeConsole()
        c1.install(v1)
        orig_put = c1.put_bytes

        def partial_put(data, p):
            orig_put(data[:4], p)
            raise EOFError("dropped mid-STOR")

        c1.put_bytes = partial_put
        with self.assertRaises(run._EbootSwapFailed):
            run._atomic_replace_eboot(c1, v2, meta2, "ux0:app/DEMO00001")
        self.assertEqual(c1.files["ux0:app/DEMO00001/eboot.bin"], b"EBOOT-GOOD-LIVE-1111")
        self.assertEqual([k for k in c1.files if ".tmp-" in k or ".bak-" in k], [])

        # 2. Same-size corrupted temp readback: SHA-256 mismatch aborts before touching live eboot
        c2 = SizedFakeConsole()
        c2.install(v1)
        orig_put2 = c2.put_bytes

        def corrupt_put(data, p):
            orig_put2(b"X" * len(data), p)

        c2.put_bytes = corrupt_put
        with self.assertRaises(run._EbootSwapFailed) as e:
            run._atomic_replace_eboot(c2, v2, meta2, "ux0:app/DEMO00001")
        self.assertIn("verification failed", str(e.exception))
        self.assertEqual(c2.files["ux0:app/DEMO00001/eboot.bin"], b"EBOOT-GOOD-LIVE-1111")
        self.assertEqual([k for k in c2.files if ".tmp-" in k or ".bak-" in k], [])

        # 3. Failure on second rename (tmp -> live) after live -> bak: restores backup into live eboot
        c3 = SizedFakeConsole()
        c3.install(v1)
        orig_rename = c3.rename

        def fail_second_rename(a, b):
            if ".tmp-" in a and b.endswith("/eboot.bin"):
                raise ftplib.error_perm("550 rename failed")
            return orig_rename(a, b)

        c3.rename = fail_second_rename
        with self.assertRaises(run._EbootSwapFailed) as e:
            run._atomic_replace_eboot(c3, v2, meta2, "ux0:app/DEMO00001")
        self.assertIn("restored previous eboot", str(e.exception))
        self.assertEqual(c3.files["ux0:app/DEMO00001/eboot.bin"], b"EBOOT-GOOD-LIVE-1111")
        self.assertEqual([k for k in c3.files if ".tmp-" in k or ".bak-" in k], [])

        # End-to-end deploy_vpk falls back to full install when _atomic_replace_eboot fails
        c3.rename = fail_second_rename
        with contextlib.redirect_stdout(io.StringIO()):
            res = run.deploy_vpk(c3, v2, meta2, mode="auto")
        self.assertEqual(res["method"], "full")
        self.assertEqual(len(c3.installed), 2)
        self.assertEqual(c3.files["ux0:app/DEMO00001/eboot.bin"], b"EBOOT-NEW-CANDIDATE!")

        # 4. Lost FTP reply AFTER rename lands reconciles cleanly and finishes swap with no leftovers
        c4 = SizedFakeConsole()
        c4.install(v1)
        orig_rename4 = c4.rename
        dropped = {"n": 0}

        def drop_reply_after_rename(a, b):
            orig_rename4(a, b)
            if dropped["n"] < 2:
                dropped["n"] += 1
                raise EOFError("reply lost after rename")

        c4.rename = drop_reply_after_rename
        with contextlib.redirect_stdout(io.StringIO()):
            res4 = run.deploy_vpk(c4, v2, meta2, mode="auto")
        self.assertEqual(res4["method"], "eboot-only")
        self.assertEqual(c4.files["ux0:app/DEMO00001/eboot.bin"], b"EBOOT-NEW-CANDIDATE!")
        self.assertEqual([k for k in c4.files if ".tmp-" in k or ".bak-" in k], [])

    def test_incomplete_listing_and_unexpected_promoter_files_force_full_install(self):
        v1 = self.dir / "v1.vpk"
        v2 = self.dir / "v2.vpk"
        make_full_vpk(v1, eboot=b"EBOOT-1", extra={"cg/a.cg": b"shader-a"})
        make_full_vpk(v2, eboot=b"EBOOT-2", extra={"cg/a.cg": b"shader-a"})
        meta2 = run.inspect_vpk(v2)

        # 1. Subdirectory listing returning None (FTP 550) must NOT look like an empty/matching tree -> full install
        c1 = SizedFakeConsole()
        c1.install(v1)
        orig_listing = c1.listing
        c1.listing = lambda f: None if f == "ux0:app/DEMO00001/cg" else orig_listing(f)
        with contextlib.redirect_stdout(io.StringIO()):
            res1 = run.deploy_vpk(c1, v2, meta2, mode="auto")
        self.assertEqual(res1["method"], "full")
        self.assertIn("incomplete FTP listing", res1["reason"])

        # 2. Unexpected file under sce_sys/package/ or sce_pfs/ must trigger full install (only exact promoter files ignored)
        for rogue in ("sce_sys/package/rogue.bin", "sce_pfs/rogue.bin"):
            with self.subTest(rogue=rogue):
                c2 = SizedFakeConsole()
                c2.install(v1)
                c2.files[f"ux0:app/DEMO00001/{rogue}"] = b"UNEXPECTED"
                with contextlib.redirect_stdout(io.StringIO()):
                    res2 = run.deploy_vpk(c2, v2, meta2, mode="auto")
                self.assertEqual(res2["method"], "full")
                self.assertIn("extra", res2["reason"])

        # 3. Exact promoter files (including sce_pfs/files.db) and mixed-case paths on exFAT allow eboot-only deploy
        c3 = SizedFakeConsole()
        c3.install(v1)
        c3.files["ux0:app/DEMO00001/sce_pfs/files.db"] = b"DB"
        # Rename installed paths to mixed case to simulate case-insensitive exFAT differences
        for old_k in list(c3.files):
            if old_k.startswith("ux0:app/DEMO00001/"):
                rel = old_k[len("ux0:app/DEMO00001/"):]
                c3.files["ux0:app/DEMO00001/" + rel.upper()] = c3.files.pop(old_k)
        with contextlib.redirect_stdout(io.StringIO()):
            res3 = run.deploy_vpk(c3, v2, meta2, mode="auto")
        self.assertEqual(res3["method"], "eboot-only")
        self.assertEqual(c3.files["ux0:app/DEMO00001/eboot.bin"], b"EBOOT-2")

    def test_deploy_falls_back_to_full_install_on_any_non_eboot_diff(self):
        v1 = self.dir / "v1.vpk"
        make_full_vpk(v1, eboot=b"EBOOT-1", shader_cache=b"SC-1111", extra={"cg/a.cg": b"cg-1"})

        cases = [
            ("shader-cache hash mismatch (same size)",
             make_full_vpk, {"shader_cache": b"SC-2222", "extra": {"cg/a.cg": b"cg-1"}}, "hash mismatch"),
            ("shader-cache size mismatch",
             make_full_vpk, {"shader_cache": b"SC-LONGER", "extra": {"cg/a.cg": b"cg-1"}}, "size mismatch"),
            ("cg shader changed",
             make_full_vpk, {"shader_cache": b"SC-1111", "extra": {"cg/a.cg": b"cg-2"}}, "hash mismatch"),
            ("extra file removed in new VPK",
             make_full_vpk, {"shader_cache": b"SC-1111", "extra": {}}, "extra 1"),
            ("new file added in VPK",
             make_full_vpk, {"shader_cache": b"SC-1111", "extra": {"cg/a.cg": b"cg-1", "cg/b.cg": b"cg-b"}}, "missing 1"),
            ("radical-game.txt changed",
             make_full_vpk, {"shader_cache": b"SC-1111", "cfg_lines": ("data ux0:radical-data/demo/Data", "env RADICAL_X=1"),
                             "extra": {"cg/a.cg": b"cg-1"}}, "size mismatch"),
        ]
        for idx, (label, builder, kwargs, expect_reason) in enumerate(cases):
            with self.subTest(label):
                c = SizedFakeConsole()
                c.install(v1)
                v_next = self.dir / f"case_{idx}.vpk"
                builder(v_next, eboot=b"EBOOT-2", **kwargs)
                with contextlib.redirect_stdout(io.StringIO()):
                    res = run.deploy_vpk(c, v_next, run.inspect_vpk(v_next), mode="auto")
                self.assertEqual(res["method"], "full")
                self.assertIn(expect_reason, res["reason"])
                self.assertEqual(len(c.installed), 2)

        # Forced full mode always runs full install even when console matches
        c = SizedFakeConsole()
        c.install(v1)
        with contextlib.redirect_stdout(io.StringIO()):
            res = run.deploy_vpk(c, v1, run.inspect_vpk(v1), mode="full")
        self.assertEqual(res["method"], "full")
        self.assertEqual(len(c.installed), 2)

        # FTP STOR error falls back cleanly to full install
        c = SizedFakeConsole()
        c.install(v1)
        v2 = self.dir / "v2_stor_err.vpk"
        make_full_vpk(v2, eboot=b"EBOOT-DIFFERENT", shader_cache=b"SC-1111", extra={"cg/a.cg": b"cg-1"})
        c.put_bytes = mock.Mock(side_effect=ftplib.error_perm("550 read-only"))
        with contextlib.redirect_stdout(io.StringIO()):
            res = run.deploy_vpk(c, v2, run.inspect_vpk(v2), mode="auto")
        self.assertEqual(res["method"], "full")
        self.assertIn("STOR", res["reason"])

    def test_verify_livearea_appmeta_and_deploy_warnings(self):
        la_extra = {
            "sce_sys/icon0.png": b"ICON" * 16,
            "sce_sys/pic0.png": b"PIC0" * 64,
            "sce_sys/livearea/contents/bg0.png": b"BG00" * 48,
            "sce_sys/livearea/contents/startup.png": b"GATE" * 24,
            "sce_sys/livearea/contents/template.xml": b"<livearea/>",
        }
        v_la = self.dir / "with_la.vpk"
        make_full_vpk(v_la, eboot=b"EBOOT-1", shader_cache=b"SC-1", extra=la_extra)
        meta_la = run.inspect_vpk(v_la)

        v_bare = self.dir / "bare.vpk"
        make_full_vpk(v_bare, eboot=b"EBOOT-1", shader_cache=b"SC-1")
        meta_bare = run.inspect_vpk(v_bare)

        # Bare VPK without LiveArea entries -> present=False, ok=True, no 'livearea' key in deploy result.
        c0 = SizedFakeConsole()
        buf0 = io.StringIO()
        with contextlib.redirect_stdout(buf0):
            res0 = run.deploy_vpk(c0, v_bare, meta_bare, mode="full")
        self.assertEqual(run.verify_livearea_appmeta(c0, meta_bare), {
            "present": False, "ok": True, "missing": [], "mismatched": [], "poisoned_upgrade": False,
        })
        self.assertNotIn("livearea", res0)
        self.assertNotIn("WARNING", buf0.getvalue())

        # Poisoned ScePromoterUtil upgrade: only icon0.png reaches ur0:appmeta/<TID>/, pic0 & livearea/ are missing.
        class PoisonedFakeConsole(SizedFakeConsole):
            def install(self, vpk):
                reply = super().install(vpk)
                self.files["ur0:appmeta/DEMO00001/icon0.png"] = la_extra["sce_sys/icon0.png"]
                return reply

        c_poison = PoisonedFakeConsole()
        buf_p = io.StringIO()
        with contextlib.redirect_stdout(buf_p):
            res_p = run.deploy_vpk(c_poison, v_la, meta_la, mode="full")
        self.assertEqual(res_p["method"], "full")
        self.assertFalse(res_p["livearea"]["ok"])
        self.assertTrue(res_p["livearea"]["poisoned_upgrade"])
        self.assertEqual(res_p["livearea"]["missing"], [
            "livearea/contents/bg0.png",
            "livearea/contents/startup.png",
            "livearea/contents/template.xml",
            "pic0.png",
        ])
        self.assertEqual(res_p["livearea"]["mismatched"], [])
        self.assertIn("WARNING: LiveArea metadata in ur0:appmeta/DEMO00001/ is incomplete", buf_p.getvalue())
        self.assertIn("Delete the DEMO00001 bubble", buf_p.getvalue())

        # Subsequent --deploy auto on the poisoned install warns without triggering a pointless full re-upload.
        buf_auto = io.StringIO()
        with contextlib.redirect_stdout(buf_auto):
            res_auto = run.deploy_vpk(c_poison, v_la, meta_la, mode="auto")
        self.assertEqual(res_auto["method"], "up-to-date")
        self.assertEqual(len(c_poison.installed), 1)
        self.assertFalse(res_auto["livearea"]["ok"])
        self.assertTrue(res_auto["livearea"]["poisoned_upgrade"])
        self.assertIn("WARNING: LiveArea metadata in ur0:appmeta/DEMO00001/ is incomplete", buf_auto.getvalue())

        # Absent ur0:appmeta/<TID>/ directory -> generic warning only (must NOT recommend deleting the bubble).
        c_absent = SizedFakeConsole()
        buf_absent = io.StringIO()
        with contextlib.redirect_stdout(buf_absent):
            res_absent = run.deploy_vpk(c_absent, v_la, meta_la, mode="full")
        self.assertFalse(res_absent["livearea"]["ok"])
        self.assertFalse(res_absent["livearea"]["poisoned_upgrade"])
        self.assertIn("WARNING: LiveArea metadata in ur0:appmeta/DEMO00001/ does not match VPK", buf_absent.getvalue())
        self.assertNotIn("Delete the DEMO00001 bubble", buf_absent.getvalue())

        # Icon-only size mismatch after full install -> generic warning only (no bubble-deletion advice).
        class IconMismatchFakeConsole(SizedFakeConsole):
            def install(self, vpk):
                reply = super().install(vpk)
                for k, v in la_extra.items():
                    self.files["ur0:appmeta/DEMO00001/" + k[len("sce_sys/"):]] = v
                self.files["ur0:appmeta/DEMO00001/icon0.png"] = b"BAD"
                return reply

        c_icon_mm = IconMismatchFakeConsole()
        buf_mm = io.StringIO()
        with contextlib.redirect_stdout(buf_mm):
            res_mm = run.deploy_vpk(c_icon_mm, v_la, meta_la, mode="full")
        self.assertFalse(res_mm["livearea"]["ok"])
        self.assertFalse(res_mm["livearea"]["poisoned_upgrade"])
        self.assertIn("WARNING: LiveArea metadata in ur0:appmeta/DEMO00001/ does not match VPK", buf_mm.getvalue())
        self.assertNotIn("Delete the DEMO00001 bubble", buf_mm.getvalue())

        # Partial missing/mismatched cases that do NOT match the exact poisoned-upgrade signature must use generic warning:
        # (a) single missing bg0.png while startup.png/template.xml/pic0.png exist,
        # (b) pic0.png promoted while livearea/contents/* missing,
        # (c) icon0.png size mismatched while livearea/contents/* and pic0.png missing.
        partial_cases = [
            ("single missing bg0.png", {
                "ur0:appmeta/DEMO00001/icon0.png": la_extra["sce_sys/icon0.png"],
                "ur0:appmeta/DEMO00001/pic0.png": la_extra["sce_sys/pic0.png"],
                "ur0:appmeta/DEMO00001/livearea/contents/startup.png": la_extra["sce_sys/livearea/contents/startup.png"],
                "ur0:appmeta/DEMO00001/livearea/contents/template.xml": la_extra["sce_sys/livearea/contents/template.xml"],
            }),
            ("pic0.png promoted while livearea missing", {
                "ur0:appmeta/DEMO00001/icon0.png": la_extra["sce_sys/icon0.png"],
                "ur0:appmeta/DEMO00001/pic0.png": la_extra["sce_sys/pic0.png"],
            }),
            ("icon0.png mismatched while livearea and pic0 missing", {
                "ur0:appmeta/DEMO00001/icon0.png": b"WRONG-SIZE",
            }),
        ]
        for label, ur0_files in partial_cases:
            with self.subTest(non_poisoned_case=label):
                class PartialFakeConsole(SizedFakeConsole):
                    def install(self, vpk, _files=ur0_files):
                        reply = super().install(vpk)
                        for p, data in _files.items():
                            self.files[p] = data
                        return reply

                c_part = PartialFakeConsole()
                buf_part = io.StringIO()
                with contextlib.redirect_stdout(buf_part):
                    res_part = run.deploy_vpk(c_part, v_la, meta_la, mode="full")
                self.assertFalse(res_part["livearea"]["ok"])
                self.assertFalse(res_part["livearea"]["poisoned_upgrade"])
                self.assertIn("WARNING: LiveArea metadata in ur0:appmeta/DEMO00001/ does not match VPK", buf_part.getvalue())
                self.assertNotIn("Delete the DEMO00001 bubble", buf_part.getvalue())

        # Healthy promotion: all LiveArea files promoted into ur0:appmeta/<TID>/ with matching sizes.
        class HealthyFakeConsole(SizedFakeConsole):
            def install(self, vpk):
                reply = super().install(vpk)
                for k, v in la_extra.items():
                    self.files["ur0:appmeta/DEMO00001/" + k[len("sce_sys/"):]] = v
                return reply

        c_ok = HealthyFakeConsole()
        buf_ok = io.StringIO()
        with contextlib.redirect_stdout(buf_ok):
            res_ok = run.deploy_vpk(c_ok, v_la, meta_la, mode="full")
        self.assertTrue(res_ok["livearea"]["ok"])
        self.assertFalse(res_ok["livearea"]["poisoned_upgrade"])
        self.assertEqual(res_ok["livearea"]["missing"], [])
        self.assertEqual(res_ok["livearea"]["mismatched"], [])
        self.assertNotIn("WARNING", buf_ok.getvalue())

        # Size mismatch in ur0:appmeta/<TID>/ triggers a full reinstall in --deploy auto mode.
        c_ok.files["ur0:appmeta/DEMO00001/livearea/contents/bg0.png"] = b"OLD"
        buf_stale = io.StringIO()
        with contextlib.redirect_stdout(buf_stale):
            res_stale = run.deploy_vpk(c_ok, v_la, meta_la, mode="auto")
        self.assertEqual(res_stale["method"], "full")
        self.assertIn("ur0:appmeta/DEMO00001 mismatch", res_stale["reason"])
        self.assertEqual(len(c_ok.installed), 2)
        self.assertTrue(res_stale["livearea"]["ok"])
        self.assertNotIn("WARNING", buf_stale.getvalue())

    def test_verify_integrity_and_cross_console_checks(self):
        c = SizedFakeConsole()
        vpk = self.dir / "app.vpk"
        make_full_vpk(vpk, eboot=b"EBOOT-BIN", shader_cache=b"SHADER-BIN")
        meta = run.inspect_vpk(vpk)
        c.install(vpk)

        data_dir = "ux0:radical-data/demo/Data"
        stage_sha = digest("stage-1")
        manifest_bytes = b"MANIFEST-BYTES"
        manifest_sha = hashlib.sha256(manifest_bytes).hexdigest()
        put_staged_data(c, data_dir, stage_sha, {
            "globalgamemanagers": b"ggm",
            "radical-textures.required": (manifest_sha + "\n").encode(),
            "radical-textures/manifest.bin": manifest_bytes,
        })

        # All matching -> passes and returns hashes
        rep = run.verify_integrity(
            c, meta, data_dir, "", verify_eboot_hash=True, verify_app_tree=True,
            expect_build_id=meta.build_id, expect_data_sha=manifest_sha[:12],
            expect_shader_sha=meta.shader_cache_sha256[:12],
        )
        self.assertEqual(rep["eboot_sha256"], meta.eboot_sha256)
        self.assertEqual(rep["shader_cache_sha256"], meta.shader_cache_sha256)
        self.assertEqual(rep["stage_digest"], stage_sha)
        self.assertEqual(rep["texture_subst_sha256"], manifest_sha)

        # Mismatched expected build ID / data SHA / shader SHA
        with self.assertRaises(device.Failed):
            run.verify_integrity(c, meta, data_dir, "", expect_build_id="DEMO00001:deadbeef")
        with self.assertRaises(device.Failed):
            run.verify_integrity(c, meta, data_dir, "", expect_data_sha="0" * 16)
        with self.assertRaises(device.Failed):
            run.verify_integrity(c, meta, data_dir, "", expect_shader_sha="f" * 16)

        # Corrupted shader-cache.bin on console
        c.files["ux0:app/DEMO00001/shader-cache.bin"] = b"STALE-PACK"
        with self.assertRaises(device.Failed) as e:
            run.verify_integrity(c, meta, data_dir, "")
        self.assertIn("shader-cache.bin", str(e.exception))
        c.files["ux0:app/DEMO00001/shader-cache.bin"] = b"SHADER-BIN"

        # Stale eboot.bin on console with verify_eboot_hash=True (--no-install)
        c.files["ux0:app/DEMO00001/eboot.bin"] = b"OLD-EBOOT"
        with self.assertRaises(device.Failed) as e:
            run.verify_integrity(c, meta, data_dir, "", verify_eboot_hash=True)
        self.assertIn("eboot.bin", str(e.exception))
        c.files["ux0:app/DEMO00001/eboot.bin"] = b"EBOOT-BIN"

        # Mismatched radical-textures.required vs manifest.bin (stale staged data; manifest updated too so stage check passes)
        c.files[f"{data_dir}/radical-textures/manifest.bin"] = b"OLD-MANIFEST"
        with self.assertRaises(device.Failed) as e:
            run.verify_integrity(c, meta, data_dir, "")
        self.assertIn("changed size", str(e.exception))
        put_staged_data(c, data_dir, stage_sha, {
            "globalgamemanagers": b"ggm",
            "radical-textures.required": (manifest_sha + "\n").encode(),
            "radical-textures/manifest.bin": b"OLD-MANIFEST",
        })
        with self.assertRaises(device.Failed) as e:
            run.verify_integrity(c, meta, data_dir, "")
        self.assertIn("texture substitution pack mismatch", str(e.exception))
        put_staged_data(c, data_dir, stage_sha, {
            "globalgamemanagers": b"ggm",
            "radical-textures.required": (manifest_sha + "\n").encode(),
            "radical-textures/manifest.bin": manifest_bytes,
        })

        # Cross-console integrity check: identical passes, differing stage_digest fails unless allow_stage_diff=True,
        # while differing texture_subst_sha256 always fails even with allow_stage_diff=True.
        rep2 = dict(rep, host=FALLBACK)
        run.check_cross_console_integrity([rep, rep2])
        rep_stale = dict(rep2, stage_digest=digest("stale-stage"))
        with self.assertRaises(device.Failed) as e:
            run.check_cross_console_integrity([rep, rep_stale])
        self.assertIn("staged data digest", str(e.exception))
        with contextlib.redirect_stdout(io.StringIO()):
            run.check_cross_console_integrity([rep, rep_stale], allow_stage_diff=True)
        rep_bad_subst = dict(rep2, texture_subst_sha256=digest("other-subst"))
        with self.assertRaises(device.Failed) as e:
            run.check_cross_console_integrity([rep, rep_bad_subst], allow_stage_diff=True)
        self.assertIn("texture substitution pack", str(e.exception))

    def test_verify_staged_data_detects_post_staging_edits(self):
        """A recorded .radical-stage digest is never trusted blindly: missing manifest, missing/extra files,
        size changes, and same-size content edits to key/small staged files all fail verification."""
        data_dir = "ux0:radical-data/demo/Data"
        stage_sha = digest("stage-live")
        base_files = {
            "globalgamemanagers": b"GGM-CONTENT-1234",
            "boot.config": b"wait-for-native-debugger=0\n",
            "level0": b"L" * 8192,
        }

        # 1. Missing .radical-stage.json when .radical-stage is present
        c = SizedFakeConsole()
        put_staged_data(c, data_dir, stage_sha, base_files)
        del c.files[f"{data_dir}/.radical-stage.json"]
        with self.assertRaises(device.Failed) as e:
            run._verify_staged_data(c, data_dir)
        self.assertIn(".radical-stage.json", str(e.exception))

        # 2. Missing staged file
        c = SizedFakeConsole()
        put_staged_data(c, data_dir, stage_sha, base_files)
        del c.files[f"{data_dir}/level0"]
        with self.assertRaises(device.Failed) as e:
            run._verify_staged_data(c, data_dir)
        self.assertIn("missing", str(e.exception))

        # 3. Extra staged file added after staging
        c = SizedFakeConsole()
        put_staged_data(c, data_dir, stage_sha, base_files)
        c.files[f"{data_dir}/extra.assets"] = b"ROGUE"
        with self.assertRaises(device.Failed) as e:
            run._verify_staged_data(c, data_dir)
        self.assertIn("extra", str(e.exception))

        # 4. Size changed on large file
        c = SizedFakeConsole()
        put_staged_data(c, data_dir, stage_sha, base_files)
        c.files[f"{data_dir}/level0"] = b"L" * 4096
        with self.assertRaises(device.Failed) as e:
            run._verify_staged_data(c, data_dir)
        self.assertIn("changed size", str(e.exception))

        # 5. Same-size byte edit to globalgamemanagers (or small file <= 4096 B) fails SHA-256 re-hash
        for target, edited in (
            ("globalgamemanagers", b"GGM-CONTENT-9999"),
            ("boot.config", b"wait-for-native-debugger=1\n"),
        ):
            with self.subTest(target=target):
                c = SizedFakeConsole()
                put_staged_data(c, data_dir, stage_sha, base_files)
                c.files[f"{data_dir}/{target}"] = edited
                with self.assertRaises(device.Failed) as e:
                    run._verify_staged_data(c, data_dir)
                self.assertIn("changed after staging", str(e.exception))

    def test_ab_no_install_verifies_full_app_tree_before_run_one(self):
        """ab --no-install verifies every installed non-eboot file (cg/*, sce_sys/param.sfo, extra files),
        not just eboot.bin and shader-cache.bin."""
        vpk = self.dir / "app.vpk"
        make_full_vpk(vpk, eboot=b"EBOOT-OK", shader_cache=b"SC-OK", extra={"cg/a.cg": b"CG-GOOD"})
        meta = run.inspect_vpk(vpk)
        data_dir = "ux0:radical-data/demo/Data"
        stage_sha = digest("stage-noinst")

        def make_args():
            return argparse.Namespace(
                vpk=str(vpk), frames=10, seconds=60,
                env=[], env_a=["RADICAL_X=0"], env_b=["RADICAL_X=1"],
                label_a="A", label_b="B", input=None, clear_saves=False, keep_cache=True,
                no_install=True, deploy="auto", window=None, window_marker=run.DEFAULT_WINDOW_MARKER,
                stall_ms=50.0, expect_build_id=None, expect_data_sha=None, expect_shader_sha=None,
                allow_data_diff=False,
            )

        for label, mutate, expect_err in (
            ("stale cg shader (same size)",
             lambda con: con.files.__setitem__("ux0:app/DEMO00001/cg/a.cg", b"CG-OLD!"), "hash mismatch"),
            ("stale param.sfo",
             lambda con: con.files.__setitem__("ux0:app/DEMO00001/sce_sys/param.sfo", make_sfo("DEMO99999")), "hash mismatch"),
            ("stale extra app file",
             lambda con: con.files.__setitem__("ux0:app/DEMO00001/cg/stale.cg", b"OLD"), "extra"),
        ):
            with self.subTest(label):
                c = SizedFakeConsole()
                c.install(vpk)
                put_staged_data(c, data_dir, stage_sha, {"globalgamemanagers": b"ggm"})
                mutate(c)
                with mock.patch.object(run, "launch_and_wait", side_effect=AssertionError("must not launch")), \
                        self.assertRaises(device.Failed) as e:
                    run._run_ab_on_console(c, meta, make_args(), ["A", "B"], self.dir / f"noinst-{label[:6]}")
                self.assertIn(expect_err, str(e.exception))


class AbRunner(Quick):
    """A/B schedules, frame metrics, phase timings, per-device comparison, and busy-console fallback."""

    def setUp(self):
        super().setUp()
        self.dir = Path(tempfile.mkdtemp(prefix="radical-ab-"))
        self.addCleanup(shutil.rmtree, self.dir)

    def test_build_ab_schedules(self):
        self.assertEqual(run.build_ab_schedules([HOST], "auto", 2), {HOST: ["A", "B", "B", "A"]})
        self.assertEqual(
            run.build_ab_schedules([HOST, FALLBACK], "auto", 2),
            {HOST: ["A", "B"], FALLBACK: ["B", "A"]},
        )
        self.assertEqual(
            run.build_ab_schedules([HOST, FALLBACK], "auto", 4),
            {HOST: ["A", "B", "B", "A"], FALLBACK: ["B", "A", "A", "B"]},
        )
        self.assertEqual(
            run.build_ab_schedules([HOST, FALLBACK], "abba", 2),
            {HOST: ["A", "B", "B", "A"], FALLBACK: ["B", "A", "A", "B"]},
        )
        with self.assertRaises(ValueError):
            run.build_ab_schedules([HOST], "aaa", 2)
        with self.assertRaises(ValueError):
            run.build_ab_schedules([HOST], "auto", 0)

    def test_parse_run_metrics_and_phase_timings(self):
        d = self.dir / "run1"
        d.mkdir()
        (d / "radical.log").write_text(
            "I stats    start-up: frame 0 ended 19500 ms after the process started\n"
            "I Debug    RUB_PERF_SEG seg=1/1 frames=20-39 n=20 fps=25.00\n"
            "I host     done in 30.2 s, exit code 0\n"
            "I host     RESULT exit 0\n",
            encoding="utf-8",
        )
        lines = ["frame\twork_ms\thost_ms"]
        lines.append("0\t1000.0\t0.1")
        for f in range(1, 20):
            lines.append(f"{f}\t500.0\t0.0")  # 19 * 0.5 s = 9.5 s warp
        # Measurement window 20..39: 17 frames @ 40 ms + 3 stall frames @ 60 ms
        for f in range(20, 37):
            lines.append(f"{f}\t40.0\t0.0")
        for f in range(37, 40):
            lines.append(f"{f}\t60.0\t0.0")
        (d / "frames.tsv").write_text("\n".join(lines) + "\n", encoding="utf-8")

        m = run.parse_run_metrics(d, stall_ms=50.0, lock_wait_s=1.2, deploy_s=7.5, verify_s=0.8, wall_s=31.0, fetch_s=0.9)
        self.assertEqual(m["frames_range"], "20-39")
        self.assertEqual(m["window_source"], "log")
        self.assertEqual(m["frame_count"], 20)
        self.assertAlmostEqual(m["work_p50"], 40.0)
        self.assertAlmostEqual(m["work_p90"], 60.0)
        self.assertEqual(m["stalls"], 3)
        # 17*40 + 3*60 = 860 ms = 0.86 s -> 20 / 0.86 = 23.2558 fps
        self.assertAlmostEqual(m["phases"]["measurement_window_s"], 0.86, places=3)
        self.assertAlmostEqual(m["fps"], 20.0 / 0.86, places=2)
        self.assertAlmostEqual(m["phases"]["boot_to_frame0_s"], 19.5, places=3)
        self.assertAlmostEqual(m["phases"]["scene_warp_s"], 9.5, places=3)
        self.assertAlmostEqual(m["phases"]["lock_wait_s"], 1.2, places=3)
        self.assertAlmostEqual(m["phases"]["deploy_s"], 7.5, places=3)

        # Stutter (tools/frames.py): no frame_ms column, so the work time stands in; 60 ms is four vblanks.
        self.assertEqual(m["stutter"]["interval_col"], "work_ms")
        self.assertEqual(m["stutter"]["dropped"], 3 * 3 + 17 * 1)  # 40 ms rounds to two vblanks: one dropped
        self.assertAlmostEqual(m["stutter"]["frame_max"], 60.0)

        # Explicit --window overrides log marker
        m2 = run.parse_run_metrics(d, window="20-36", stall_ms=50.0)
        self.assertEqual(m2["frames_range"], "20-36")
        self.assertEqual(m2["window_source"], "arg")
        self.assertEqual(m2["stalls"], 0)

    def test_summarize_ab_compares_each_device_only_with_itself(self):
        def make_run(idx, state, p50, p90, fps, stalls):
            return {
                "index": idx, "state": state, "rc": 0, "why": None,
                "metrics": {
                    "frames_range": "20-119", "frame_count": 100,
                    "work_p50": p50, "work_p90": p90, "work_p99": p90 + 5, "work_max": p90 + 10,
                    "fps": fps, "stall_ms": 50.0, "stalls": stalls,
                    "phases": {"lock_wait_s": 0.1, "deploy_s": 5.0 if idx == 1 else 0.0,
                               "verify_s": 0.5 if idx == 1 else 0.0, "boot_to_frame0_s": 20.0,
                               "scene_warp_s": 30.0, "measurement_window_s": 30.0, "wall_s": 82.0, "fetch_s": 1.0},
                },
            }

        # Device 1 is 10 ms slower than Device 2 overall, but both show the exact same -4 ms improvement for B.
        dev1 = {
            "host": HOST, "deploy": {"method": "eboot-only", "elapsed_s": 8.0, "reason": "ok"},
            "integrity": {"build_id": "DEMO00001:abc", "eboot_sha256": "a" * 64, "shader_cache_sha256": "b" * 64,
                          "stage_digest": "c" * 64, "texture_subst_sha256": "d" * 64},
            "lock_wait_s": 0.1, "device_time_s": 170.0,
            "runs": [make_run(1, "A", 40.0, 50.0, 25.0, 10), make_run(2, "B", 36.0, 46.0, 27.5, 4)],
        }
        dev2 = {
            "host": FALLBACK, "deploy": {"method": "eboot-only", "elapsed_s": 8.2, "reason": "ok"},
            "integrity": {"build_id": "DEMO00001:abc", "eboot_sha256": "a" * 64, "shader_cache_sha256": "b" * 64,
                          "stage_digest": "c" * 64, "texture_subst_sha256": "d" * 64},
            "lock_wait_s": 0.2, "device_time_s": 168.0,
            "runs": [make_run(1, "B", 26.0, 36.0, 37.5, 2), make_run(2, "A", 30.0, 40.0, 33.0, 8)],
        }
        summary = run.summarize_ab([dev1, dev2], label_a="off", label_b="on", wall_total_s=172.0)
        self.assertTrue(summary["all_passed"])
        self.assertAlmostEqual(summary["per_device"][0]["delta"]["work_p50_ms"], -4.0)
        self.assertAlmostEqual(summary["per_device"][1]["delta"]["work_p50_ms"], -4.0)
        self.assertAlmostEqual(summary["combined_delta"]["work_p50_ms"], -4.0)
        self.assertAlmostEqual(summary["combined_delta"]["stalls"], -6.0)
        text = run.format_ab_summary(summary)
        self.assertIn("Within-device delta (on - off on 192.0.2.10)", text)
        self.assertIn("Within-device delta (on - off on 192.0.2.11)", text)
        self.assertIn("Combined within-device delta (on - off, 2 consoles, 2 balanced pairs)", text)
        self.assertIn("phases: lock=", text)
        self.assertNotIn("dropped=", text)  # runs without stutter figures (records from before them) show none

        # With stutter figures: each state's dropped frames a minute and 1% low, and their delta.
        def st(dropped, low):
            return {"interval_col": "frame_ms", "frame_p50": 16.7, "frame_p99": 30.0, "frame_max": 50.0,
                    "low1_fps": low, "over_33": 1, "over_50": 0, "dropped_source": "display", "dropped": dropped,
                    "dropped_per_min": dropped, "shown_max_ms": 50.0, "seconds": 60.0}
        for dev, vals in ((dev1, ((10, 30.0), (4, 40.0))), (dev2, ((2, 45.0), (8, 35.0)))):
            for r, (dropped, low) in zip(dev["runs"], vals):
                r["metrics"]["stutter"] = st(dropped, low)
        text = run.format_ab_summary(run.summarize_ab([dev1, dev2], label_a="off", label_b="on"))
        self.assertIn("dropped=10.0/min (display) 1%low=30.0fps", text)
        self.assertIn("dropped -6.0/min, 1% low +10.0 fps", text)

    def test_single_console_ab_deploys_once_and_switches_env_only(self):
        c = SizedFakeConsole()
        vpk = self.dir / "ab.vpk"
        make_full_vpk(vpk, eboot=b"EBOOT-AB", shader_cache=b"SC-AB")
        meta = run.inspect_vpk(vpk)
        put_staged_data(c, "ux0:radical-data/demo/Data", digest("stage-ab"), {"globalgamemanagers": b"ggm"})

        seen_envs = []

        def fake_launch(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            out_dir = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{out_dir}/run.txt"].decode("utf-8")
            seen_envs.append(rtxt)
            is_b = "env RADICAL_TEST_OPT=1" in rtxt
            ms = 30.0 if is_b else 40.0
            m_id = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt)
            rid = m_id.group(1)
            log = (
                f"I host     env RADICAL_RUN_ID={rid}\n"
                f"I stats    start-up: frame 0 ended 15000 ms after the process started\n"
                f"I Debug    RUB_PERF_SEG seg=1/1 frames=10-29 n=20\n"
                f"I host     done in 25.0 s, exit code 0\n"
                f"I host     RESULT exit 0\n"
            ).encode()
            rows = ["frame\twork_ms\thost_ms", "0\t500.0\t0.0"]
            rows += [f"{f}\t100.0\t0.0" for f in range(1, 10)]
            rows += [f"{f}\t{ms:.1f}\t0.0" for f in range(10, 30)]
            con.files[f"{out_dir}/radical.log"] = log
            con.files[f"{out_dir}/frames.tsv"] = ("\n".join(rows) + "\n").encode()
            con.files[f"{out_dir}/icall-report.txt"] = b"Frames completed: 30\n"
            return log, 25.0, "ended"

        args = argparse.Namespace(
            vpk=str(vpk), frames=30, seconds=60,
            env=["RADICAL_FIXED_DT=50"], env_a=["RADICAL_TEST_OPT=0"], env_b=["RADICAL_TEST_OPT=1"],
            label_a="off", label_b="on", input=None, clear_saves=False, keep_cache=True,
            no_install=False, deploy="auto", window=None, window_marker=run.DEFAULT_WINDOW_MARKER,
            stall_ms=50.0, expect_build_id=meta.build_id, expect_data_sha=digest("stage-ab")[:12],
            expect_shader_sha=meta.shader_cache_sha256[:12],
        )
        with mock.patch.object(run, "launch_and_wait", side_effect=fake_launch), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            res = run._run_ab_on_console(c, meta, args, ["A", "B", "B", "A"], self.dir / "out")

        self.assertEqual(len(c.installed), 1)  # installed ONCE for all 4 runs
        self.assertEqual(len(seen_envs), 4)
        self.assertIn("env RADICAL_TEST_OPT=0", seen_envs[0])
        self.assertIn("env RADICAL_TEST_OPT=1", seen_envs[1])
        self.assertIn("env RADICAL_TEST_OPT=1", seen_envs[2])
        self.assertIn("env RADICAL_TEST_OPT=0", seen_envs[3])
        self.assertEqual(len(res["runs"]), 4)
        self.assertTrue(all(r["rc"] == 0 for r in res["runs"]))
        self.assertNotIn("ux0:data/radical-game/DEMO00001/run.txt", c.files)

        summary = run.summarize_ab([res], label_a="off", label_b="on", wall_total_s=100.0)
        self.assertAlmostEqual(summary["per_device"][0]["delta"]["work_p50_ms"], -10.0)

    def test_ab_blocks_state_data_diff_unless_allowed_and_verifies_effective_inputs(self):
        """A/B rejects differing data/pack/shader overrides between A and B unless --allow-data-diff is set,
        and always verifies the effective paths (including shared --env overrides) rather than radical-game.txt alone."""
        vpk = self.dir / "ab-data.vpk"
        make_full_vpk(vpk, eboot=b"EBOOT-D", shader_cache=b"SC-D")
        meta = run.inspect_vpk(vpk)

        def base_args(**overrides):
            kw = dict(
                vpk=str(vpk), frames=20, seconds=60,
                env=[], env_a=[], env_b=[],
                label_a="A", label_b="B", input=None, clear_saves=False, keep_cache=True,
                no_install=False, deploy="auto", window="10-19", window_marker=run.DEFAULT_WINDOW_MARKER,
                stall_ms=50.0, expect_build_id=None, expect_data_sha=None, expect_shader_sha=None,
                allow_data_diff=False,
            )
            kw.update(overrides)
            return argparse.Namespace(**kw)

        # 1. State B overriding RADICAL_DATA, RADICAL_TEXTURE_PACK, RADICAL_TEXTURE_SUBST, or RADICAL_SHADER_CACHE
        #    is refused BEFORE deploy unless --allow-data-diff is passed.
        for env_b in (
            ["RADICAL_DATA=ux0:radical-data/other/Data"],
            ["RADICAL_TEXTURE_PACK=ux0:radical-data/demo/pack-b/manifest.bin"],
            ["RADICAL_TEXTURE_SUBST=ux0:radical-data/demo/subst-b/manifest.bin"],
            ["RADICAL_SHADER_CACHE=ux0:radical-data/demo/sc-b.bin"],
        ):
            with self.subTest(env_b=env_b):
                c = SizedFakeConsole()
                with self.assertRaises(device.Failed) as e:
                    run._run_ab_on_console(c, meta, base_args(env_b=env_b), ["A", "B"], self.dir / "nope")
                self.assertIn("--allow-data-diff", str(e.exception))
                self.assertEqual(c.installed, [])

        # 2. Shared --env RADICAL_DATA=ux0:radical-data/alt/Data verifies alt/Data (NOT radical-game.txt's demo/Data)
        c_alt = SizedFakeConsole()
        put_staged_data(c_alt, "ux0:radical-data/demo/Data", digest("demo"), {"globalgamemanagers": b"demo-ggm"})
        # alt/Data is NOT staged yet -> must fail before deploy
        with self.assertRaises(SystemExit) as e:
            run._run_ab_on_console(
                c_alt, meta, base_args(env=["RADICAL_DATA=ux0:radical-data/alt/Data"]),
                ["A", "B"], self.dir / "alt-missing",
            )
        self.assertIn("ux0:radical-data/alt/Data", str(e.exception))
        self.assertEqual(c_alt.installed, [])

        # 3. With --allow-data-diff, both A and B effective inputs are verified and each run pins its own pack SHA
        c_diff = SizedFakeConsole()
        put_staged_data(c_diff, "ux0:radical-data/demo/Data", digest("stage-a"), {"globalgamemanagers": b"ggm-a"})
        put_staged_data(c_diff, "ux0:radical-data/alt/Data", digest("stage-b"), {"globalgamemanagers": b"ggm-b"})
        c_diff.files["ux0:radical-data/demo/pack-a.bin"] = b"PACK-A"
        c_diff.files["ux0:radical-data/alt/pack-b.bin"] = b"PACK-B"
        sha_a = hashlib.sha256(b"PACK-A").hexdigest()
        sha_b = hashlib.sha256(b"PACK-B").hexdigest()
        seen_run_txt = []

        def fake_launch(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            out_dir = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{out_dir}/run.txt"].decode("utf-8")
            seen_run_txt.append(rtxt)
            rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
            con.files[f"{out_dir}/radical.log"] = f"I host     env RADICAL_RUN_ID={rid}\nI host     RESULT exit 0\n".encode()
            rows = ["frame\twork_ms\thost_ms"] + [f"{f}\t30.0\t0.0" for f in range(20)]
            con.files[f"{out_dir}/frames.tsv"] = ("\n".join(rows) + "\n").encode()
            con.files[f"{out_dir}/icall-report.txt"] = b"Frames completed: 20\n"
            return b"RESULT exit 0", 5.0, "ended"

        args_diff = base_args(
            env_a=["RADICAL_DATA=ux0:radical-data/demo/Data", "RADICAL_TEXTURE_PACK=ux0:radical-data/demo/pack-a.bin"],
            env_b=["RADICAL_DATA=ux0:radical-data/alt/Data", "RADICAL_TEXTURE_PACK=ux0:radical-data/alt/pack-b.bin"],
            allow_data_diff=True,
        )
        with mock.patch.object(run, "launch_and_wait", side_effect=fake_launch), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            res = run._run_ab_on_console(c_diff, meta, args_diff, ["A", "B"], self.dir / "out-diff")
        self.assertTrue(all(r["rc"] == 0 for r in res["runs"]))
        self.assertEqual(res["integrity"]["stage_digest"], digest("stage-a"))
        self.assertEqual(res["integrity"]["state_b"]["stage_digest"], digest("stage-b"))
        self.assertIn(f"env RADICAL_TEXTURE_PACK_SHA256={sha_a}\n", seen_run_txt[0])
        self.assertIn(f"env RADICAL_TEXTURE_PACK_SHA256={sha_b}\n", seen_run_txt[1])

    def test_incomplete_or_missing_measurement_window_fails_ab_and_is_excluded(self):
        """Missing frames.tsv, truncated measurement windows, or gaps inside [lo, hi] fail the run, report
        missing frames, exclude that run from A/B deltas, and fail the A/B summary."""
        # 1. Missing frames.tsv
        d_miss = self.dir / "win-missing"
        d_miss.mkdir()
        (d_miss / "radical.log").write_text("I Debug    frames=20-39\nI host     RESULT exit 0\n", encoding="utf-8")
        m_miss = run.parse_run_metrics(d_miss)
        self.assertFalse(m_miss["window_complete"])
        self.assertEqual(m_miss["missing_frame_count"], 20)
        self.assertIn("missing", m_miss["window_error"])

        # 2. Truncated window (frames=20-39 in log, but frames.tsv only has 0..30)
        d_trunc = self.dir / "win-trunc"
        d_trunc.mkdir()
        (d_trunc / "radical.log").write_text("I Debug    frames=20-39\nI host     RESULT exit 0\n", encoding="utf-8")
        rows = ["frame\twork_ms\thost_ms"] + [f"{f}\t40.0\t0.0" for f in range(31)]
        (d_trunc / "frames.tsv").write_text("\n".join(rows) + "\n", encoding="utf-8")
        m_trunc = run.parse_run_metrics(d_trunc)
        self.assertFalse(m_trunc["window_complete"])
        self.assertEqual(m_trunc["missing_frame_count"], 9)
        self.assertEqual(m_trunc["missing_frames"], "31-39")
        self.assertIn("31-39", m_trunc["window_error"])

        # 3. Gap inside explicit --window (missing 25-27)
        d_gap = self.dir / "win-gap"
        d_gap.mkdir()
        (d_gap / "radical.log").write_text("I host     RESULT exit 0\n", encoding="utf-8")
        rows_gap = ["frame\twork_ms\thost_ms"] + [f"{f}\t40.0\t0.0" for f in range(40) if f not in (25, 26, 27)]
        (d_gap / "frames.tsv").write_text("\n".join(rows_gap) + "\n", encoding="utf-8")
        m_gap = run.parse_run_metrics(d_gap, window="20-39")
        self.assertFalse(m_gap["window_complete"])
        self.assertEqual(m_gap["missing_frame_count"], 3)
        self.assertEqual(m_gap["missing_frames"], "25-27")

        # 4. End-to-end _run_ab_on_console fails run B when its measurement window is truncated even if RESULT exit 0
        c = SizedFakeConsole()
        vpk = self.dir / "ab-win.vpk"
        make_full_vpk(vpk, eboot=b"EBOOT-W", shader_cache=b"SC-W")
        meta = run.inspect_vpk(vpk)
        put_staged_data(c, "ux0:radical-data/demo/Data", digest("stage-w"), {"globalgamemanagers": b"ggm"})

        def fake_launch_trunc(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            out_dir = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{out_dir}/run.txt"].decode("utf-8")
            rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
            is_b = "env RADICAL_OPT=1" in rtxt
            con.files[f"{out_dir}/radical.log"] = (
                f"I host     env RADICAL_RUN_ID={rid}\n"
                f"I Debug    RUB_PERF_SEG seg=1/1 frames=20-39 n=20\n"
                f"I host     RESULT exit 0\n"
            ).encode()
            # State A has all 40 frames (0..39); State B truncates at frame 30 (missing 31-39)
            n_frames = 31 if is_b else 40
            frows = ["frame\twork_ms\thost_ms"] + [f"{f}\t35.0\t0.0" for f in range(n_frames)]
            con.files[f"{out_dir}/frames.tsv"] = ("\n".join(frows) + "\n").encode()
            con.files[f"{out_dir}/icall-report.txt"] = b"Frames completed: 40\n"
            return b"RESULT exit 0", 10.0, "ended"

        args = argparse.Namespace(
            vpk=str(vpk), frames=40, seconds=60,
            env=[], env_a=["RADICAL_OPT=0"], env_b=["RADICAL_OPT=1"],
            label_a="off", label_b="on", input=None, clear_saves=False, keep_cache=True,
            no_install=False, deploy="auto", window=None, window_marker=run.DEFAULT_WINDOW_MARKER,
            stall_ms=50.0, expect_build_id=None, expect_data_sha=None, expect_shader_sha=None,
            allow_data_diff=False,
        )
        with mock.patch.object(run, "launch_and_wait", side_effect=fake_launch_trunc), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            res = run._run_ab_on_console(c, meta, args, ["A", "B"], self.dir / "out-trunc")

        self.assertEqual(res["runs"][0]["rc"], 0)
        self.assertEqual(res["runs"][1]["rc"], 1)
        self.assertIn("31-39", res["runs"][1]["why"])

        # Even if a caller passed rc=0 with window_complete=False, summarize_ab still excludes it and fails A/B
        res["runs"][1]["rc"] = 0
        summary = run.summarize_ab([res], label_a="off", label_b="on", wall_total_s=25.0)
        self.assertFalse(summary["all_passed"])
        self.assertIsNotNone(summary["per_device"][0]["A"])
        self.assertIsNone(summary["per_device"][0]["B"])
        self.assertIsNone(summary["per_device"][0]["delta"])
        self.assertIsNone(summary["combined_delta"])
        text = run.format_ab_summary(summary)
        self.assertIn("MISSING=31-39", text)
        self.assertIn("Status: FAIL", text)

    def test_cancellation_mid_run_waits_for_quit_cleanup_and_lock_release(self):
        """Mid-run abort.json cancels launch_and_wait promptly, runs device.end_run (quit + marker removal),
        removes run.txt and input.txt, and stops before the next scheduled run; _WorkerPool.shutdown waits for
        a ready worker to finish cleanup before escalating."""
        c = SizedFakeConsole()
        vpk = self.dir / "ab-abort.vpk"
        make_full_vpk(vpk, eboot=b"EBOOT-ABT", shader_cache=b"SC-ABT")
        meta = run.inspect_vpk(vpk)
        put_staged_data(c, "ux0:radical-data/demo/Data", digest("stage-abt"), {"globalgamemanagers": b"ggm"})
        inp = self.dir / "inp.txt"
        inp.write_text("0 press cross\n", encoding="utf-8")
        abort_path = self.dir / "abort.json"

        # Simulate launch_and_wait polling once, seeing the title running, then abort.json appearing
        polls = {"n": 0}
        orig_get = c.get_or_none

        def poll_then_abort(p):
            if p.endswith("/radical.log"):
                polls["n"] += 1
                c.app = "DEMO00001 Demo"
                if polls["n"] >= 2:
                    run._write_json_atomic(abort_path, {"abort": True})
                return None
            return orig_get(p)

        c.get_or_none = poll_then_abort
        args = argparse.Namespace(
            vpk=str(vpk), frames=40, seconds=60,
            env=[], env_a=["RADICAL_OPT=0"], env_b=["RADICAL_OPT=1"],
            label_a="A", label_b="B", input=str(inp), clear_saves=False, keep_cache=True,
            no_install=False, deploy="auto", window=None, window_marker=run.DEFAULT_WINDOW_MARKER,
            stall_ms=50.0, expect_build_id=None, expect_data_sha=None, expect_shader_sha=None,
            allow_data_diff=False,
        )
        with mock.patch.object(run.time, "sleep", lambda s: None), \
                contextlib.redirect_stdout(io.StringIO()):
            res = run._run_ab_on_console(
                c, meta, args, ["A", "B", "B", "A"], self.dir / "out-abort", abort_path=abort_path,
            )
        self.assertTrue(res["aborted"])
        self.assertEqual(len(res["runs"]), 1)  # stopped after run 1, never started run 2
        self.assertEqual(res["runs"][0]["why"], "aborted")
        self.assertEqual(c.app, "none")  # title quit confirmed
        self.assertNotIn("ux0:data/radical-game/DEMO00001/run.txt", c.files)
        self.assertNotIn("ux0:data/radical-game/DEMO00001/input.txt", c.files)
        self.assertNotIn(f"{device.RUNS}/DEMO00001", c.files)  # run marker removed

        # Verify _WorkerPool.shutdown waits for a ready worker to finish cleanup (and does NOT prematurely terminate)
        ctrl_ready = self.dir / "pool-ready"
        ctrl_ready.mkdir()
        run._write_json_atomic(ctrl_ready / "ready.json", {"host": HOST, "pid": 123})
        cleaned = self.dir / "cleaned.flag"
        script = (
            "import pathlib, time; "
            f"abort = pathlib.Path({str(ctrl_ready / 'abort.json')!r}); "
            "t0 = time.monotonic()\n"
            "while not abort.is_file() and time.monotonic() - t0 < 10: time.sleep(0.05)\n"
            "time.sleep(0.4)\n"
            f"pathlib.Path({str(cleaned)!r}).write_text('done', encoding='utf-8')\n"
        )
        proc = run.subprocess.Popen([sys.executable, "-I", "-c", script])
        pool = run._WorkerPool()
        pool.add(HOST, proc, ctrl_ready)
        with mock.patch.object(run.time, "sleep", REAL_SLEEP):
            pool.shutdown(grace_s=10.0, non_ready_s=0.1)
        self.assertEqual(proc.poll(), 0)
        self.assertTrue(cleaned.is_file())

    def test_cancellation_during_acquisition_releases_all_locks_and_workers(self):
        """A KeyboardInterrupt mid-acquisition cleans up every already-spawned lock.py wrapper (releasing acquired
        locks and terminating waiting wrappers) so zero locks are stranded."""
        if os.name != "nt":
            self.skipTest("lock.py is Windows-only")
        cfg_dir = Path(tempfile.mkdtemp(prefix="radical-ab-int-"))
        self.addCleanup(shutil.rmtree, cfg_dir, True)
        lock1 = cfg_dir / "c1.lock"
        lock2 = cfg_dir / "c2.lock"
        cfg = cfg_dir / "local.json"
        cfg.write_text(json.dumps({"consoles": {
            HOST: {"lock": str(lock1)},
            FALLBACK: {"lock": str(lock2)},
        }}), encoding="utf-8")
        # Hold HOST's lock so FALLBACK acquires immediately while HOST stays non-ready/exits busy
        lock1.write_text("other: busy 10:00\n", encoding="utf-8")

        ctrl_root = cfg_dir / "ctrl"
        ctrl_root.mkdir()
        orig_holds_lock = run._worker_holds_lock
        orig_read_json = run._read_json_or_none

        def interrupt_on_lock(h, p):
            held = orig_holds_lock(h, p)
            if h == FALLBACK and held:
                raise KeyboardInterrupt("simulated Ctrl-C on lock observation")
            return held

        def interrupt_on_ready(path):
            data = orig_read_json(path)
            if data is not None and Path(path).name == "ready.json":
                raise KeyboardInterrupt("simulated Ctrl-C on ready observation")
            return data

        pool = run._WorkerPool()
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg)}), \
                mock.patch.object(run.time, "sleep", REAL_SLEEP), \
                contextlib.redirect_stdout(io.StringIO()):
            try:
                with mock.patch.object(run, "_worker_holds_lock", side_effect=interrupt_on_lock), \
                        mock.patch.object(run, "_read_json_or_none", side_effect=interrupt_on_ready):
                    with self.assertRaises(KeyboardInterrupt):
                        run._acquire_ab_workers([HOST, FALLBACK], ctrl_root, "test: interrupt", wait_s=30, pool=pool)
            finally:
                pool.shutdown(grace_s=15.0, non_ready_s=0.2)
        self.assertFalse(lock2.exists(), "acquired lock2 must be released after interrupt during acquisition")
        self.assertTrue(lock1.exists(), "foreign busy lock1 must not be touched")

    def test_parallel_acquire_skips_busy_console_and_uses_free_one(self):
        """With two configured consoles and one lock held, _acquire_ab_workers skips the busy console and runs on the
        free console under its own lock, then releases cleanly."""
        if os.name != "nt":
            self.skipTest("lock.py is Windows-only")
        cfg_dir = Path(tempfile.mkdtemp(prefix="radical-ab-locks-"))
        self.addCleanup(shutil.rmtree, cfg_dir, True)
        lock1 = cfg_dir / "c1.lock"
        lock2 = cfg_dir / "c2.lock"
        cfg = cfg_dir / "local.json"
        cfg.write_text(json.dumps({"consoles": {
            HOST: {"lock": str(lock1)},
            FALLBACK: {"lock": str(lock2)},
        }}), encoding="utf-8")
        # Hold HOST's lock (manual take with no pid line -> never stale)
        lock1.write_text("other: busy 10:00\n", encoding="utf-8")

        ctrl_root = cfg_dir / "ctrl"
        ctrl_root.mkdir()
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg)}), \
                mock.patch.object(run.time, "sleep", REAL_SLEEP), \
                contextlib.redirect_stdout(io.StringIO()):
            acquired = run._acquire_ab_workers([HOST, FALLBACK], ctrl_root, "test: parallel", wait_s=0)
            try:
                self.assertEqual(list(acquired.keys()), [FALLBACK])
                self.assertTrue(lock2.is_file())
                # Tell worker to abort cleanly so lock.py releases lock2
                p, cdir, _ = acquired[FALLBACK]
                run._write_json_atomic(cdir / "abort.json", {"abort": True})
                p.wait(timeout=15)
            finally:
                for p, cdir, _ in acquired.values():
                    if p.poll() is None:
                        p.terminate()
                        p.wait(timeout=5)
            self.assertFalse(lock2.exists())
            self.assertTrue(lock1.exists())  # busy lock untouched

            # Now free lock1 and acquire BOTH consoles in parallel
            lock1.unlink()
            acquired2 = run._acquire_ab_workers([HOST, FALLBACK], ctrl_root, "test: parallel2", wait_s=0)
            try:
                self.assertEqual(set(acquired2.keys()), {HOST, FALLBACK})
                self.assertTrue(lock1.is_file())
                self.assertTrue(lock2.is_file())
                for p, cdir, _ in acquired2.values():
                    run._write_json_atomic(cdir / "abort.json", {"abort": True})
                for p, _, _ in acquired2.values():
                    p.wait(timeout=15)
            finally:
                for p, _, _ in acquired2.values():
                    if p.poll() is None:
                        p.terminate()
                        p.wait(timeout=5)
            self.assertFalse(lock1.exists())
            self.assertFalse(lock2.exists())

    def _make_fake_acquire_harness(self, name, wave_plans, hosts=(HOST, FALLBACK)):
        """Deterministic fake-clock / fake-Popen harness for _acquire_ab_workers (zero real sleeps).
        `wave_plans` is a list of dicts: wave_idx -> {host: {lock_at, ready_at, exit_at, exit_code}}
        with timestamps relative to each wave's start."""
        cfg_dir = self.dir / name
        cfg_dir.mkdir(parents=True, exist_ok=True)
        cfg = cfg_dir / "local.json"
        cfg.write_text(json.dumps({"consoles": {
            h: {"lock": str(cfg_dir / f"c{idx + 1}.lock")}
            for idx, h in enumerate(hosts)
        }}), encoding="utf-8")
        ctrl_root = cfg_dir / "ctrl"
        ctrl_root.mkdir(exist_ok=True)

        clock = [0.0]
        spawned = []
        wave_seen = {}

        class _FakeWorker:
            def __init__(self, host, cdir, wave_wait, pid, t0, events):
                self.host = host
                self.cdir = Path(cdir)
                self.wave_wait = wave_wait
                self.pid = pid
                self.t0 = t0
                self.events = events
                self.returncode = None
                self.terminated = False
                self.terminated_at = None
                self.killed = False
                self._wrote_ready = False

            def _advance(self, now):
                if self.returncode is not None:
                    return
                dt = now - self.t0
                if not self._wrote_ready and self.events.get("ready_at") is not None and dt >= self.events["ready_at"]:
                    self._wrote_ready = True
                    self.cdir.mkdir(parents=True, exist_ok=True)
                    run._write_json_atomic(self.cdir / "ready.json", {"host": self.host, "pid": self.pid})
                if self.events.get("exit_at") is not None and dt >= self.events["exit_at"]:
                    self.returncode = self.events["exit_code"]

            def holds_lock(self, now):
                self._advance(now)
                if self.returncode is not None:
                    return False
                lock_at = self.events.get("lock_at")
                return lock_at is not None and (now - self.t0) >= lock_at

            def poll(self):
                self._advance(clock[0])
                return self.returncode

            def terminate(self):
                self.terminated = True
                if self.terminated_at is None:
                    self.terminated_at = clock[0]
                if self.returncode is None:
                    self.returncode = -15

            def kill(self):
                self.killed = True
                if self.terminated_at is None:
                    self.terminated_at = clock[0]
                if self.returncode is None:
                    self.returncode = -9

            def wait(self, timeout=None):
                if self.returncode is None:
                    self.returncode = 0
                return self.returncode

        def fake_spawn(host, cdir, holder, wave_wait):
            Path(cdir).mkdir(parents=True, exist_ok=True)
            idx = wave_seen.get(host, 0)
            wave_seen[host] = idx + 1
            events = wave_plans[idx][host]
            proc = _FakeWorker(host, cdir, wave_wait, 1000 + len(spawned), clock[0], events)
            spawned.append(proc)
            return proc

        def fake_holds_lock(host, proc):
            return proc.holds_lock(clock[0])

        def fake_monotonic():
            return clock[0]

        def fake_sleep(s):
            clock[0] += s

        return cfg, ctrl_root, spawned, fake_spawn, fake_holds_lock, fake_monotonic, fake_sleep

    def test_acquire_waits_for_locked_worker_past_probe_grace_and_join_window(self):
        """A live worker that already holds its console lock is not cancelled when probe_grace or the wave_wait > 0
        post-first-acquire join window expires; it is waited on up to ready_grace until ready.json lands."""
        # 1. Non-blocking wave (wait_s=0): FALLBACK acquires lock before probe_grace (5.0s) and writes ready.json
        #    at 6.5s (past probe_grace, within locked_at + ready_grace = 9.0s).
        cfg, ctrl_root, spawned, f_spawn, f_holds, f_mono, f_sleep = self._make_fake_acquire_harness(
            "acq-locked-probe",
            [{
                HOST: {"exit_at": 0.5, "exit_code": run.LOCK_NOT_TAKEN},
                FALLBACK: {"lock_at": 4.0, "ready_at": 6.5},
            }],
        )
        out = io.StringIO()
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep), \
                contextlib.redirect_stdout(out):
            acquired = run._acquire_ab_workers([HOST, FALLBACK], ctrl_root, "test: locked-probe", wait_s=0,
                                               ready_grace=5.0)
        self.assertEqual(list(acquired.keys()), [FALLBACK])
        self.assertFalse(acquired[FALLBACK][0].terminated)
        self.assertFalse((acquired[FALLBACK][1] / "abort.json").exists())
        self.assertIn("busy (lock held)", out.getvalue())

        # 2. Waiting wave (wait_s=20): wave 1 finds both busy; in wave 2, HOST writes ready.json at 1.0s
        #    (2.0s join window ends at 3.0s), FALLBACK grabs its lock at 2.5s and writes ready.json at 4.5s.
        #    FALLBACK must NOT be cancelled at 3.0s; both consoles must be acquired.
        cfg2, ctrl_root2, spawned2, f_spawn2, f_holds2, f_mono2, f_sleep2 = self._make_fake_acquire_harness(
            "acq-locked-join",
            [
                {
                    HOST: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                    FALLBACK: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                },
                {
                    HOST: {"lock_at": 0.8, "ready_at": 1.0},
                    FALLBACK: {"lock_at": 2.5, "ready_at": 4.5},
                },
            ],
        )
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg2)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn2), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds2), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono2), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep2), \
                contextlib.redirect_stdout(io.StringIO()):
            acquired2 = run._acquire_ab_workers([HOST, FALLBACK], ctrl_root2, "test: locked-join", wait_s=20,
                                                ready_grace=5.0)
        self.assertEqual(set(acquired2.keys()), {HOST, FALLBACK})
        self.assertFalse(acquired2[HOST][0].terminated)
        self.assertFalse(acquired2[FALLBACK][0].terminated)

        # 3. A locked worker that STILL never writes ready.json past locked_at + ready_grace times out cleanly
        #    and is shut down while the other acquired console proceeds.
        cfg3, ctrl_root3, spawned3, f_spawn3, f_holds3, f_mono3, f_sleep3 = self._make_fake_acquire_harness(
            "acq-locked-hang",
            [{
                HOST: {"lock_at": 0.2, "ready_at": 0.5},
                FALLBACK: {"lock_at": 2.0},
            }],
        )
        out3 = io.StringIO()
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg3)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn3), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds3), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono3), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep3), \
                contextlib.redirect_stdout(out3):
            acquired3 = run._acquire_ab_workers([HOST, FALLBACK], ctrl_root3, "test: locked-hang", wait_s=0,
                                                ready_grace=3.0)
        self.assertEqual(list(acquired3.keys()), [HOST])
        self.assertTrue(spawned3[1].terminated)
        self.assertIn(FALLBACK, out3.getvalue())
        self.assertIn("timed out", out3.getvalue())

    def test_acquire_reports_startup_failure_and_timeout_instead_of_busy(self):
        """Non-LOCK_NOT_TAKEN exits and startup timeouts raise clear startup errors (and do not enter the --wait
        retry wave) instead of misreporting 'all requested consoles are busy'."""
        # 1. Non-LOCK_NOT_TAKEN exit code with wait_s=30: fails immediately without spawning a second wave.
        cfg, ctrl_root, spawned, f_spawn, f_holds, f_mono, f_sleep = self._make_fake_acquire_harness(
            "acq-fail-rc",
            [{
                HOST: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                FALLBACK: {"exit_at": 0.3, "exit_code": 2},
            }],
        )
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep), \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(device.Failed) as e:
                run._acquire_ab_workers([HOST, FALLBACK], ctrl_root, "test: fail-rc", wait_s=30, ready_grace=5.0)
        msg = str(e.exception)
        self.assertNotIn("all requested consoles are busy", msg)
        self.assertIn(FALLBACK, msg)
        self.assertIn("exit 2", msg)
        self.assertEqual(len(spawned), 2)  # did NOT enter wave 2

        # 2. Startup timeout (still running without ready.json at deadline) with wait_s=0 and wait_s=30.
        for label, wait_s, fb_events, expect_sub in (
            ("timeout-unlocked", 0, {}, "timed out waiting for worker startup"),
            ("timeout-locked", 30, {"lock_at": 1.0}, "timed out waiting for ready.json after acquiring lock"),
        ):
            with self.subTest(label=label):
                cfg2, ctrl_root2, spawned2, f_spawn2, f_holds2, f_mono2, f_sleep2 = self._make_fake_acquire_harness(
                    f"acq-{label}",
                    [{
                        HOST: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                        FALLBACK: fb_events,
                    }],
                )
                with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg2)}), \
                        mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn2), \
                        mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds2), \
                        mock.patch.object(run.time, "monotonic", side_effect=f_mono2), \
                        mock.patch.object(run.time, "sleep", side_effect=f_sleep2), \
                        contextlib.redirect_stdout(io.StringIO()):
                    with self.assertRaises(device.Failed) as e2:
                        run._acquire_ab_workers([HOST, FALLBACK], ctrl_root2, f"test: {label}", wait_s=wait_s,
                                                ready_grace=3.0)
                msg2 = str(e2.exception)
                self.assertNotIn("all requested consoles are busy", msg2)
                self.assertIn(FALLBACK, msg2)
                self.assertIn(expect_sub, msg2)
                self.assertTrue(spawned2[1].terminated)
                self.assertEqual(len(spawned2), 2)  # did NOT enter wave 2

        # 3. Genuine all-busy (every host exits LOCK_NOT_TAKEN) still reports "all requested consoles are busy".
        cfg3, ctrl_root3, spawned3, f_spawn3, f_holds3, f_mono3, f_sleep3 = self._make_fake_acquire_harness(
            "acq-all-busy",
            [{
                HOST: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                FALLBACK: {"exit_at": 0.3, "exit_code": run.LOCK_NOT_TAKEN},
            }],
        )
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg3)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn3), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds3), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono3), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep3), \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(device.Failed) as e3:
                run._acquire_ab_workers([HOST, FALLBACK], ctrl_root3, "test: all-busy", wait_s=0, ready_grace=3.0)
        self.assertIn("all requested consoles are busy", str(e3.exception))
        self.assertIn("--wait is 0", str(e3.exception))

        # 4. Wave 2 crash (both busy in wave 1, one crashes with rc=1 in wave 2) reports failure, not busy.
        cfg4, ctrl_root4, spawned4, f_spawn4, f_holds4, f_mono4, f_sleep4 = self._make_fake_acquire_harness(
            "acq-wave2-crash",
            [
                {
                    HOST: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                    FALLBACK: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                },
                {
                    HOST: {"exit_at": 10.0, "exit_code": run.LOCK_NOT_TAKEN},
                    FALLBACK: {"exit_at": 1.0, "exit_code": 1},
                },
            ],
        )
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg4)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn4), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds4), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono4), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep4), \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(device.Failed) as e4:
                run._acquire_ab_workers([HOST, FALLBACK], ctrl_root4, "test: wave2-crash", wait_s=10, ready_grace=3.0)
        msg4 = str(e4.exception)
        self.assertNotIn("no console became free", msg4)
        self.assertIn(FALLBACK, msg4)
        self.assertIn("exit 1", msg4)
        self.assertEqual(len(spawned4), 4)

    def test_acquire_per_host_ready_deadline_and_join_window_isolation(self):
        """Locked workers time out individually at locked_at + ready_grace (even during a long --wait wave),
        and unlocked candidates are stopped immediately once the 2s post-first-acquire join window closes."""
        # 1. Long --wait 1800 wave: HOST acquires lock at 1s and hangs (ready_grace=5s); it must time out and be
        #    shut down around t=6s (+ cleanup grace), NOT stay locked until t=1805s, while FALLBACK acquires at 100s.
        cfg, ctrl_root, spawned, f_spawn, f_holds, f_mono, f_sleep = self._make_fake_acquire_harness(
            "acq-long-wait-locked-timeout",
            [
                {
                    HOST: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                    FALLBACK: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                },
                {
                    HOST: {"lock_at": 1.0},
                    FALLBACK: {"lock_at": 100.0, "ready_at": 101.0},
                },
            ],
        )
        out = io.StringIO()
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep), \
                contextlib.redirect_stdout(out):
            acquired = run._acquire_ab_workers([HOST, FALLBACK], ctrl_root, "test: long-wait", wait_s=1800,
                                               ready_grace=5.0)
        self.assertEqual(list(acquired.keys()), [FALLBACK])
        wave2_host = spawned[2]
        self.assertTrue(wave2_host.terminated)
        self.assertLess(wave2_host.terminated_at, 100.0)
        self.assertIn(HOST, out.getvalue())
        self.assertIn("timed out waiting for ready.json", out.getvalue())

        # 2. Single-host long --wait 1800 wave where worker acquires lock at 1s and hangs: fails promptly at
        #    locked_at + ready_grace instead of waiting until 1805s.
        cfg2, ctrl_root2, spawned2, f_spawn2, f_holds2, f_mono2, f_sleep2 = self._make_fake_acquire_harness(
            "acq-single-long-wait-hang",
            [
                {HOST: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN}},
                {HOST: {"lock_at": 1.0}},
            ],
            hosts=(HOST,),
        )
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg2)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn2), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds2), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono2), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep2), \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(device.Failed) as e2:
                run._acquire_ab_workers([HOST], ctrl_root2, "test: single-hang", wait_s=1800, ready_grace=5.0)
        self.assertIn("timed out waiting for ready.json", str(e2.exception))
        self.assertLess(f_mono2(), 100.0)

        # 3. 3-host --wait wave: HOST becomes ready at 1.0s (join window closes at 3.0s); FALLBACK already holds
        #    its lock at 2.5s and finishes at 6.0s; THIRD is still unlocked at 3.0s and attempts to acquire at 3.5s
        #    / write ready.json at 4.0s while FALLBACK is still starting. THIRD must be retired at 3.0s and MUST NOT
        #    join, while HOST and FALLBACK are acquired.
        third = "192.0.2.12"
        cfg3, ctrl_root3, spawned3, f_spawn3, f_holds3, f_mono3, f_sleep3 = self._make_fake_acquire_harness(
            "acq-3host-join-window",
            [
                {
                    HOST: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                    FALLBACK: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                    third: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                },
                {
                    HOST: {"lock_at": 0.8, "ready_at": 1.0},
                    FALLBACK: {"lock_at": 2.5, "ready_at": 6.0},
                    third: {"lock_at": 3.5, "ready_at": 4.0},
                },
            ],
            hosts=(HOST, FALLBACK, third),
        )
        out3 = io.StringIO()
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg3)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn3), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds3), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono3), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep3), \
                contextlib.redirect_stdout(out3):
            acquired3 = run._acquire_ab_workers([HOST, FALLBACK, third], ctrl_root3, "test: 3host-join",
                                                wait_s=30, ready_grace=5.0)
        self.assertEqual(set(acquired3.keys()), {HOST, FALLBACK})
        self.assertNotIn(third, acquired3)
        wave2_third = spawned3[5]
        self.assertTrue(wave2_third.terminated)
        self.assertTrue((wave2_third.cdir / "abort.json").is_file())
        self.assertIn(f"{third} is still busy", out3.getvalue())

        # 4a. Overlapping per-host readiness deadlines: HOST acquires lock at 1.0s and hangs (expires at 6.0s);
        #     FALLBACK acquires lock at 2.0s and writes ready.json LATE at 9.0s (past its 7.0s deadline). Because
        #     retiring HOST at 6.0s is non-blocking, polling continues and FALLBACK still times out at 7.0s rather
        #     than slipping past its deadline during a 45s shutdown block.
        cfg4, ctrl_root4, spawned4, f_spawn4, f_holds4, f_mono4, f_sleep4 = self._make_fake_acquire_harness(
            "acq-overlap-ready-deadline",
            [{
                HOST: {"lock_at": 1.0},
                FALLBACK: {"lock_at": 2.0, "ready_at": 9.0},
                third: {"lock_at": 0.5, "ready_at": 0.8},
            }],
            hosts=(HOST, FALLBACK, third),
        )
        out4 = io.StringIO()
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg4)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn4), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds4), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono4), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep4), \
                contextlib.redirect_stdout(out4):
            acquired4 = run._acquire_ab_workers([HOST, FALLBACK, third], ctrl_root4, "test: overlap-deadlines",
                                                wait_s=0, ready_grace=5.0)
        self.assertEqual(list(acquired4.keys()), [third])
        self.assertTrue(spawned4[0].terminated)
        self.assertTrue(spawned4[1].terminated)
        self.assertIn(f"{HOST} timed out waiting for ready.json", out4.getvalue())
        self.assertIn(f"{FALLBACK} timed out waiting for ready.json", out4.getvalue())

        # 4b. Retiring an unlocked 3rd candidate at the 2s join window does not block polling for a locked 2nd
        #     candidate: HOST ready at 1.0s (join window closes at 3.0s); THIRD retired at 3.0s (grabs lock at 3.5s);
        #     FALLBACK locked at 2.5s and writes ready.json LATE at 10.0s (past its 7.5s deadline). Only HOST wins.
        cfg5, ctrl_root5, spawned5, f_spawn5, f_holds5, f_mono5, f_sleep5 = self._make_fake_acquire_harness(
            "acq-join-retire-nonblocking",
            [
                {
                    HOST: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                    FALLBACK: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                    third: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                },
                {
                    HOST: {"lock_at": 0.8, "ready_at": 1.0},
                    FALLBACK: {"lock_at": 2.5, "ready_at": 10.0},
                    third: {"lock_at": 3.5, "ready_at": 4.0},
                },
            ],
            hosts=(HOST, FALLBACK, third),
        )
        out5 = io.StringIO()
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg5)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn5), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds5), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono5), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep5), \
                contextlib.redirect_stdout(out5):
            acquired5 = run._acquire_ab_workers([HOST, FALLBACK, third], ctrl_root5, "test: join-nonblocking",
                                                wait_s=30, ready_grace=5.0)
        self.assertEqual(list(acquired5.keys()), [HOST])
        self.assertTrue(spawned5[4].terminated)
        self.assertTrue(spawned5[5].terminated)
        self.assertIn(f"{FALLBACK} timed out waiting for ready.json", out5.getvalue())
        self.assertIn(f"{third} is still busy", out5.getvalue())

    def test_acquire_rechecks_acquired_worker_for_mid_wave_crash(self):
        """An already-acquired worker that crashes before the wave finishes is reclassified as failed rather than
        returned as acquired."""
        # 1. HOST writes ready.json at 1.5s then crashes at 3.0s while FALLBACK is still starting up (ready at 6.0s):
        #    HOST is dropped into failed and only FALLBACK is returned.
        cfg, ctrl_root, spawned, f_spawn, f_holds, f_mono, f_sleep = self._make_fake_acquire_harness(
            "acq-crash-with-survivor",
            [{
                HOST: {"lock_at": 0.5, "ready_at": 1.5, "exit_at": 3.0, "exit_code": 1},
                FALLBACK: {"lock_at": 2.0, "ready_at": 6.0},
            }],
        )
        out = io.StringIO()
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep), \
                contextlib.redirect_stdout(out):
            acquired = run._acquire_ab_workers([HOST, FALLBACK], ctrl_root, "test: crash-survivor", wait_s=0,
                                               ready_grace=5.0)
        self.assertEqual(list(acquired.keys()), [FALLBACK])
        self.assertIn(f"{HOST} failed to start (exit 1)", out.getvalue())

        # 2. HOST writes ready.json at 1.5s then crashes at 3.0s while FALLBACK exits busy at 4.0s:
        #    acquired becomes empty and _acquire_ab_workers raises a startup failure naming HOST (exit 1).
        cfg2, ctrl_root2, spawned2, f_spawn2, f_holds2, f_mono2, f_sleep2 = self._make_fake_acquire_harness(
            "acq-crash-no-survivor",
            [{
                HOST: {"lock_at": 0.5, "ready_at": 1.5, "exit_at": 3.0, "exit_code": 1},
                FALLBACK: {"exit_at": 4.0, "exit_code": run.LOCK_NOT_TAKEN},
            }],
        )
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg2)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn2), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds2), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono2), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep2), \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(device.Failed) as e2:
                run._acquire_ab_workers([HOST, FALLBACK], ctrl_root2, "test: crash-empty", wait_s=0, ready_grace=5.0)
        msg2 = str(e2.exception)
        self.assertNotIn("all requested consoles are busy", msg2)
        self.assertIn(HOST, msg2)
        self.assertIn("exit 1", msg2)

        # 3. In a --wait wave, HOST acquires at 1.0s and crashes at 2.0s before the 2s join window expires:
        #    first_acq resets so FALLBACK is NOT cut off at 3.0s and succeeds at 6.0s.
        cfg3, ctrl_root3, spawned3, f_spawn3, f_holds3, f_mono3, f_sleep3 = self._make_fake_acquire_harness(
            "acq-crash-resets-join",
            [
                {
                    HOST: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                    FALLBACK: {"exit_at": 0.2, "exit_code": run.LOCK_NOT_TAKEN},
                },
                {
                    HOST: {"lock_at": 0.5, "ready_at": 1.0, "exit_at": 2.0, "exit_code": 1},
                    FALLBACK: {"lock_at": 5.0, "ready_at": 6.0},
                },
            ],
        )
        out3 = io.StringIO()
        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg3)}), \
                mock.patch.object(run, "_spawn_ab_worker", side_effect=f_spawn3), \
                mock.patch.object(run, "_worker_holds_lock", side_effect=f_holds3), \
                mock.patch.object(run.time, "monotonic", side_effect=f_mono3), \
                mock.patch.object(run.time, "sleep", side_effect=f_sleep3), \
                contextlib.redirect_stdout(out3):
            acquired3 = run._acquire_ab_workers([HOST, FALLBACK], ctrl_root3, "test: crash-join", wait_s=20,
                                                ready_grace=5.0)
        self.assertEqual(list(acquired3.keys()), [FALLBACK])
        self.assertIn(f"{HOST} failed to start (exit 1)", out3.getvalue())

    def test_run_ab_forwards_arg_into_worker_plan_and_rejects_newlines(self):
        """run_ab forwards --arg into each worker's plan.json and validates newlines upfront."""
        vpk = self.dir / "ab-arg.vpk"
        make_full_vpk(vpk, eboot=b"EBOOT-ARG", shader_cache=b"SC-ARG")
        cfg_dir = self.dir / "cfg-arg"
        cfg_dir.mkdir()
        lock1 = cfg_dir / "c1.lock"
        cfg = cfg_dir / "local.json"
        cfg.write_text(json.dumps({"consoles": {HOST: {"lock": str(lock1)}}}), encoding="utf-8")

        def make_ab_ns(extra_args):
            return argparse.Namespace(
                vpk=str(vpk), out=str(self.dir / "out-arg"), frames=10, seconds=60,
                env=[], env_a=["FOO=0"], env_b=["FOO=1"], arg=list(extra_args),
                label_a="A", label_b="B", input=None,
                system_language=run.DEFAULT_SYSTEM_LANGUAGE, no_system_language=False,
                clear_saves=False, real_saves=False, save_backup_dir=None,
                keep_cache=True, no_install=False, deploy="auto",
                order="auto", pairs=1, window=None, window_marker=run.DEFAULT_WINDOW_MARKER,
                stall_ms=50.0, expect_build_id=None, expect_data_sha=None, expect_shader_sha=None,
                allow_data_diff=False, screen="off", holder=None, wait=0,
            )

        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg)}):
            with self.assertRaises(SystemExit):
                run.run_ab([HOST], make_ab_ns(["ok", "bad\nline"]))

        captured = {}

        class _DoneProc:
            returncode = 0

            def poll(self):
                return 0

            def wait(self, timeout=None):
                return 0

        def fake_acquire(hosts, ctrl_root, holder, wait_s, pool=None):
            cdir = ctrl_root / run._host_slug(HOST)
            cdir.mkdir(parents=True, exist_ok=True)
            captured["cdir"] = cdir
            run._write_json_atomic(cdir / "result.json", {
                "ok": True,
                "result": {
                    "host": HOST, "deploy": {"method": "none", "elapsed_s": 0.0},
                    "integrity": {}, "save_backup": {}, "lock_wait_s": 0.0,
                    "device_time_s": 0.1, "aborted": False, "runs": [],
                },
            })
            return {HOST: (_DoneProc(), cdir, 0.0)}

        with mock.patch.dict(os.environ, {"RADICAL_LOCAL_CONFIG": str(cfg)}), \
                mock.patch.object(run, "_acquire_ab_workers", side_effect=fake_acquire), \
                contextlib.redirect_stdout(io.StringIO()):
            run.run_ab([HOST], make_ab_ns(["-diag", "-scene", "Level 1"]))

        plan = json.loads((captured["cdir"] / "plan.json").read_text(encoding="utf-8"))
        self.assertEqual(plan["args"]["arg"], ["-diag", "-scene", "Level 1"])


class ConsoleSaveSafety(Quick):
    """Console save protection: default sandboxing, mandatory pre-run backup, --clear-real-saves, and restore-saves."""

    def setUp(self):
        super().setUp()
        self.dir = Path(tempfile.mkdtemp(prefix="radical-save-safety-"))
        self.addCleanup(shutil.rmtree, self.dir)
        self.work = self.dir / "work"
        self.out = self.work / "vita" / "console"
        self.out.mkdir(parents=True)
        self.vpk = self.dir / "game.vpk"
        make_full_vpk(self.vpk, title_id="DEMO00001", eboot=b"EBOOT-SAFE", shader_cache=b"SC-SAFE")

    def _console_with_real_saves(self):
        c = SizedFakeConsole()
        put_staged_data(c, "ux0:radical-data/demo/Data", digest("stage-safe"), {"globalgamemanagers": b"ggm"})
        c.files["ux0:data/radical/DemoGame/SettingData.json"] = b'{"key":"A"}'
        c.files["ux0:data/radical/DemoGame/save1"] = b"player-progress-1"
        c.files["ux0:data/radical/DemoGame/sub/backup_save1"] = b"player-backup-1"
        c.files["ux0:data/radical/OtherGame/save0"] = b"other-game-save"
        return c

    def _game_args(self, **overrides):
        kw = dict(
            vpk=str(self.vpk), out=str(self.out), frames=10, seconds=60,
            env=[], input=None, clear_saves=False, real_saves=False, clear_real_saves=False,
            save_backup_dir=None, keep_cache=False, no_install=False, deploy="auto",
        )
        kw.update(overrides)
        return argparse.Namespace(**kw)

    def test_resolve_save_mode_and_cli_arg_validation(self):
        # Defaults to title-scoped sandbox under ux0:data/radical-test/<TITLE_ID>.
        m = run.resolve_save_mode("DEMO00001", [])
        self.assertEqual(m, run.SaveMode("ux0:data/radical-test/DEMO00001", False, False, False))

        # --clear-saves clears only the sandbox, never real saves.
        m_clr = run.resolve_save_mode("DEMO00001", [], clear_saves=True)
        self.assertEqual(m_clr, run.SaveMode("ux0:data/radical-test/DEMO00001", False, True, False))

        # RADICAL_TEST_CALLS uses the call harness's required <out>/sandbox root.
        m_tc = run.resolve_save_mode("DEMO00001", ["RADICAL_TEST_CALLS=ux0:data/calls.txt"], clear_saves=True)
        self.assertEqual(m_tc, run.SaveMode("ux0:data/radical-game/DEMO00001/sandbox", False, True, False))

        # Explicit --real-saves and --clear-real-saves.
        self.assertEqual(
            run.resolve_save_mode("DEMO00001", [], real_saves=True),
            run.SaveMode(None, True, False, False),
        )
        self.assertEqual(
            run.resolve_save_mode("DEMO00001", [], clear_real_saves=True),
            run.SaveMode(None, True, False, True),
        )

        # Unsafe or ambiguous flag combinations fail fast.
        for kw in (
            dict(clear_saves=True, real_saves=True),
            dict(clear_saves=True, clear_real_saves=True),
        ):
            with self.subTest(kw=kw), self.assertRaises(device.Failed):
                run.resolve_save_mode("DEMO00001", [], **kw)
        for kw in (dict(real_saves=True), dict(clear_real_saves=True)):
            with self.subTest(tc=kw), self.assertRaises(device.Failed):
                run.resolve_save_mode("DEMO00001", ["RADICAL_TEST_CALLS=ux0:data/calls.txt"], **kw)

        # RADICAL_SAVE_ROOT is refused via --env.
        with self.assertRaises(SystemExit) as e:
            run._validate_env_list(["RADICAL_SAVE_ROOT=ux0:data/radical"])
        self.assertIn("RADICAL_SAVE_ROOT", str(e.exception))

        # `ab` does not expose --clear-real-saves.
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            run.main(["--host", HOST, "ab", "--vpk", str(self.vpk), "--out", str(self.out), "--clear-real-saves"])

        # `restore-saves` refuses multiple hosts.
        with self.assertRaises(SystemExit) as e:
            run.main(["--host", f"{HOST},{FALLBACK}", "restore-saves", str(self.dir)])
        self.assertIn("exactly one --host", str(e.exception))

        # default_save_backup_root places backups inside the caller's work/ folder when present.
        self.assertEqual(run.default_save_backup_root(self.out), self.work / "save-backups")
        outside = self.dir / "custom-out"
        self.assertEqual(run.default_save_backup_root(outside), outside.resolve() / "save-backups")
        explicit = self.dir / "my-backups"
        self.assertEqual(run.default_save_backup_root(self.out, str(explicit)), explicit)

    def test_clear_saves_backs_up_real_saves_and_clears_only_sandbox(self):
        c = self._console_with_real_saves()
        c.files["ux0:data/radical-test/DEMO00001/DemoGame/stale.sav"] = b"old-sandbox-save"
        seen = {}

        def fake_launch(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            out_dir = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{out_dir}/run.txt"].decode("utf-8")
            seen["run.txt"] = rtxt
            seen["sandbox_at_launch"] = sorted(con.under("ux0:data/radical-test/DEMO00001"))
            rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
            con.files["ux0:data/radical-test/DEMO00001/DemoGame/new.sav"] = b"fresh-sandbox-save"
            con.files[f"{out_dir}/radical.log"] = (
                f"I host     env RADICAL_RUN_ID={rid}\n"
                "I host     persistentDataPath ux0:data/radical-test/DEMO00001/DemoGame (there); "
                "temporaryCachePath ux0:data/radical-test/DEMO00001/DemoGame/temp (there); "
                "dataPath ux0:radical-data/demo/Data (there)\n"
                "I host     RESULT exit 0\n"
            ).encode()
            con.files[f"{out_dir}/icall-report.txt"] = b"Frames completed: 10\n"
            return b"RESULT exit 0", 1.0, "ended"

        with mock.patch.object(run, "launch_and_wait", side_effect=fake_launch), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            rc = run.run_game(c, self._game_args(clear_saves=True))

        self.assertEqual(rc, 0)
        # run.txt uses save_root sandbox and NEVER emits clear_saves 1.
        self.assertIn("save_root ux0:data/radical-test/DEMO00001\n", seen["run.txt"])
        self.assertNotIn("clear_saves 1", seen["run.txt"])
        # Stale sandbox save was cleared before launch.
        self.assertEqual(seen["sandbox_at_launch"], [])
        # Real player saves under ux0:data/radical/ were NEVER modified or deleted.
        self.assertEqual(c.files["ux0:data/radical/DemoGame/SettingData.json"], b'{"key":"A"}')
        self.assertEqual(c.files["ux0:data/radical/DemoGame/save1"], b"player-progress-1")
        self.assertEqual(c.files["ux0:data/radical/DemoGame/sub/backup_save1"], b"player-backup-1")
        self.assertEqual(c.files["ux0:data/radical/OtherGame/save0"], b"other-game-save")
        # Real saves were backed up under <work>/save-backups/ with a verified manifest.
        backups = list((self.work / "save-backups").iterdir())
        self.assertEqual(len(backups), 1)
        manifest = json.loads((backups[0] / run.BACKUP_MANIFEST).read_text(encoding="utf-8"))
        self.assertEqual(manifest["file_count"], 4)
        self.assertEqual((backups[0] / "DemoGame" / "save1").read_bytes(), b"player-progress-1")
        # Fetched run saves came from the sandbox.
        run_dirs = list(self.out.glob("*-console"))
        self.assertEqual(len(run_dirs), 1)
        self.assertEqual((run_dirs[0] / "saves" / "new.sav").read_bytes(), b"fresh-sandbox-save")

    def test_old_vpk_ignoring_save_root_preserves_real_saves_and_fails_verdict(self):
        c = self._console_with_real_saves()
        seen = {}

        def fake_old_vpk(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            out_dir = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{out_dir}/run.txt"].decode("utf-8")
            seen["run.txt"] = rtxt
            rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
            # Simulate a VPK built before save_root: ignores save_root and logs ux0:data/radical/DemoGame.
            con.files[f"{out_dir}/radical.log"] = (
                f"I host     env RADICAL_RUN_ID={rid}\n"
                "I host     persistentDataPath ux0:data/radical/DemoGame (there); "
                "temporaryCachePath ux0:data/radical/DemoGame/temp (there); "
                "dataPath ux0:radical-data/demo/Data (there)\n"
                "I host     RESULT exit 0\n"
            ).encode()
            con.files[f"{out_dir}/icall-report.txt"] = b"Frames completed: 10\n"
            return b"RESULT exit 0", 1.0, "ended"

        buf = io.StringIO()
        with mock.patch.object(run, "launch_and_wait", side_effect=fake_old_vpk), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(buf):
            rc = run.run_game(c, self._game_args(clear_saves=True))

        self.assertEqual(rc, 1)
        self.assertNotIn("clear_saves 1", seen["run.txt"])
        self.assertIn("sandbox mismatch", buf.getvalue())
        self.assertIn("restore-saves", buf.getvalue())
        self.assertEqual(c.files["ux0:data/radical/DemoGame/save1"], b"player-progress-1")
        self.assertEqual(len(list((self.work / "save-backups").iterdir())), 1)

    def test_backup_failure_aborts_before_deploy_clear_or_launch(self):
        # 1. FTP read failure during backup pull aborts before install/empty/launch.
        c = self._console_with_real_saves()
        c.files["ux0:data/radical-test/DEMO00001/DemoGame/keep.sav"] = b"untouched"
        orig_get = c.get

        def fail_save_get(p):
            if p == "ux0:data/radical/DemoGame/save1":
                raise EOFError("FTP dropped during backup")
            return orig_get(p)

        c.get = fail_save_get
        for kw in (dict(clear_saves=True), dict(clear_real_saves=True)):
            with self.subTest(kw=kw):
                with mock.patch.object(run, "launch_and_wait", side_effect=AssertionError("must not launch")), \
                        contextlib.redirect_stdout(io.StringIO()):
                    with self.assertRaises(device.Failed) as e:
                        run.run_game(c, self._game_args(**kw))
                self.assertIn("aborting", str(e.exception))
                self.assertEqual(c.installed, [])
                self.assertIn("ux0:data/radical-test/DEMO00001/DemoGame/keep.sav", c.files)
                self.assertIn("ux0:data/radical/DemoGame/save1", c.files)
                self.assertEqual(list(self.out.iterdir()), [])
                if (self.work / "save-backups").exists():
                    self.assertEqual(list((self.work / "save-backups").iterdir()), [])

        # 2. Incomplete subdirectory listing under ux0:data/radical/ aborts too.
        c2 = self._console_with_real_saves()
        orig_listing = c2.listing

        def fail_subdir_listing(folder):
            if folder == "ux0:data/radical/DemoGame":
                return None
            return orig_listing(folder)

        c2.listing = fail_subdir_listing
        with mock.patch.object(run, "launch_and_wait", side_effect=AssertionError("must not launch")), \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(device.Failed) as e:
                run.run_game(c2, self._game_args(clear_real_saves=True))
        self.assertIn("aborting", str(e.exception))
        self.assertEqual(c2.installed, [])

    def test_clear_real_saves_and_real_saves_opt_in(self):
        # 1. --clear-real-saves backs up real saves first, then emits clear_saves 1 without save_root.
        c = self._console_with_real_saves()
        seen = {}

        def fake_clear_real(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            # Backup must already exist on disk before launch starts.
            backups = list((self.work / "save-backups").iterdir())
            seen["backup_before_launch"] = len(backups) == 1 and (backups[0] / run.BACKUP_MANIFEST).is_file()
            out_dir = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{out_dir}/run.txt"].decode("utf-8")
            seen["run.txt"] = rtxt
            rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
            con.files[f"{out_dir}/radical.log"] = (
                f"I host     env RADICAL_RUN_ID={rid}\n"
                "I host     saves cleared: ux0:data/radical/DemoGame (3 files, 1 folders removed)\n"
                "I host     persistentDataPath ux0:data/radical/DemoGame (there); "
                "temporaryCachePath ux0:data/radical/DemoGame/temp (there); "
                "dataPath ux0:radical-data/demo/Data (there)\n"
                "I host     RESULT exit 0\n"
            ).encode()
            con.files[f"{out_dir}/icall-report.txt"] = b"Frames completed: 10\n"
            return b"RESULT exit 0", 1.0, "ended"

        with mock.patch.object(run, "launch_and_wait", side_effect=fake_clear_real), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            rc = run.run_game(c, self._game_args(clear_real_saves=True))

        self.assertEqual(rc, 0)
        self.assertTrue(seen["backup_before_launch"])
        self.assertIn("clear_saves 1\n", seen["run.txt"])
        self.assertNotIn("save_root ", seen["run.txt"])

        # 2. --real-saves backs up real saves and omits both save_root and clear_saves 1.
        c2 = self._console_with_real_saves()
        out2 = self.work / "vita" / "console2"
        out2.mkdir(parents=True)
        seen2 = {}

        def fake_real(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            out_dir = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{out_dir}/run.txt"].decode("utf-8")
            seen2["run.txt"] = rtxt
            rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
            con.files[f"{out_dir}/radical.log"] = (
                f"I host     env RADICAL_RUN_ID={rid}\n"
                "I host     persistentDataPath ux0:data/radical/DemoGame (there); "
                "temporaryCachePath ux0:data/radical/DemoGame/temp (there); "
                "dataPath ux0:radical-data/demo/Data (there)\n"
                "I host     RESULT exit 0\n"
            ).encode()
            con.files[f"{out_dir}/icall-report.txt"] = b"Frames completed: 10\n"
            return b"RESULT exit 0", 1.0, "ended"

        with mock.patch.object(run, "launch_and_wait", side_effect=fake_real), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            rc2 = run.run_game(c2, self._game_args(out=str(out2), real_saves=True))

        self.assertEqual(rc2, 0)
        self.assertNotIn("save_root ", seen2["run.txt"])
        self.assertNotIn("clear_saves 1", seen2["run.txt"])

    def test_test_calls_uses_game_sandbox_and_respects_clear_saves(self):
        c = self._console_with_real_saves()
        c.files["ux0:data/radical-game/DEMO00001/sandbox/DemoGame/prev.sav"] = b"kept"
        seen = {}

        def fake_tc(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            out_dir = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{out_dir}/run.txt"].decode("utf-8")
            seen["run.txt"] = rtxt
            seen["had_prev"] = f"{out_dir}/sandbox/DemoGame/prev.sav" in con.files
            rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
            con.files[f"{out_dir}/radical.log"] = (
                f"I host     env RADICAL_RUN_ID={rid}\n"
                f"I host     persistentDataPath {out_dir}/sandbox/DemoGame (there); "
                f"temporaryCachePath {out_dir}/sandbox/DemoGame/temp (there); "
                "dataPath ux0:radical-data/demo/Data (there)\n"
                "I host     RESULT exit 0\n"
            ).encode()
            con.files[f"{out_dir}/icall-report.txt"] = b"Frames completed: 10\n"
            return b"RESULT exit 0", 1.0, "ended"

        with mock.patch.object(run, "launch_and_wait", side_effect=fake_tc), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            rc = run.run_game(c, self._game_args(env=["RADICAL_TEST_CALLS=ux0:data/calls.txt"]))

        self.assertEqual(rc, 0)
        self.assertIn("save_root ux0:data/radical-game/DEMO00001/sandbox\n", seen["run.txt"])
        self.assertTrue(seen["had_prev"])

        # Now with --clear-saves: sandbox is cleared before launch while real saves stay intact.
        out2 = self.work / "vita" / "console-tc-clear"
        out2.mkdir(parents=True)
        with mock.patch.object(run, "launch_and_wait", side_effect=fake_tc), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            rc2 = run.run_game(c, self._game_args(out=str(out2), env=["RADICAL_TEST_CALLS=ux0:data/calls.txt"], clear_saves=True))

        self.assertEqual(rc2, 0)
        self.assertFalse(seen["had_prev"])
        self.assertEqual(c.files["ux0:data/radical/DemoGame/save1"], b"player-progress-1")

    def test_ab_sandboxes_and_backs_up_once_per_console(self):
        c = self._console_with_real_saves()
        meta = run.inspect_vpk(self.vpk)
        seen_run_txt = []

        def fake_ab(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            out_dir = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{out_dir}/run.txt"].decode("utf-8")
            seen_run_txt.append(rtxt)
            rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
            con.files["ux0:data/radical-test/DEMO00001/DemoGame/auto.sav"] = b"run-auto-save"
            con.files[f"{out_dir}/radical.log"] = (
                f"I host     env RADICAL_RUN_ID={rid}\n"
                "I host     persistentDataPath ux0:data/radical-test/DEMO00001/DemoGame (there); "
                "temporaryCachePath ux0:data/radical-test/DEMO00001/DemoGame/temp (there); "
                "dataPath ux0:radical-data/demo/Data (there)\n"
                "I host     RESULT exit 0\n"
            ).encode()
            rows = ["frame\twork_ms\thost_ms"] + [f"{f}\t25.0\t0.0" for f in range(20)]
            con.files[f"{out_dir}/frames.tsv"] = ("\n".join(rows) + "\n").encode()
            con.files[f"{out_dir}/icall-report.txt"] = b"Frames completed: 20\n"
            return b"RESULT exit 0", 1.0, "ended"

        args = argparse.Namespace(
            vpk=str(self.vpk), frames=20, seconds=60,
            env=[], env_a=["RADICAL_OPT=0"], env_b=["RADICAL_OPT=1"],
            label_a="A", label_b="B", input=None, clear_saves=True, real_saves=False,
            save_backup_dir=None, keep_cache=True, no_install=False, deploy="auto",
            window="10-19", window_marker=run.DEFAULT_WINDOW_MARKER, stall_ms=50.0,
            expect_build_id=None, expect_data_sha=None, expect_shader_sha=None, allow_data_diff=False,
        )
        with mock.patch.object(run, "launch_and_wait", side_effect=fake_ab), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            res = run._run_ab_on_console(c, meta, args, ["A", "B"], self.out / "ab-host")

        self.assertTrue(all(r["rc"] == 0 for r in res["runs"]))
        self.assertEqual(len(seen_run_txt), 2)
        for rtxt in seen_run_txt:
            self.assertIn("save_root ux0:data/radical-test/DEMO00001\n", rtxt)
            self.assertNotIn("clear_saves 1", rtxt)
        # Backed up once for the console run, and real saves remain untouched.
        self.assertEqual(len(list((self.work / "save-backups").iterdir())), 1)
        self.assertEqual(c.files["ux0:data/radical/DemoGame/save1"], b"player-progress-1")

    def test_restore_saves_from_manifest_and_manual_and_rejects_corrupt(self):
        c = self._console_with_real_saves()
        with contextlib.redirect_stdout(io.StringIO()):
            bak = run.backup_real_saves(c, self.work / "save-backups", title_id="DEMO00001", reason="test")
        bak_dir = Path(bak["backup_dir"])

        # Simulate wiped DemoGame saves + an unwanted stray file, while OtherGame changed.
        for k in list(c.under("ux0:data/radical/DemoGame")):
            del c.files[k]
        c.files["ux0:data/radical/DemoGame/stray.tmp"] = b"junk"
        c.files["ux0:data/radical/OtherGame/save0"] = b"newer-other-save"

        with contextlib.redirect_stdout(io.StringIO()):
            info = run.restore_saves(c, bak_dir, product="DemoGame", clear_existing=True)

        self.assertEqual(info["products"], ["DemoGame"])
        self.assertEqual(info["file_count"], 3)
        self.assertIsNotNone(info["pre_backup_dir"])
        self.assertNotIn("ux0:data/radical/DemoGame/stray.tmp", c.files)
        self.assertEqual(c.files["ux0:data/radical/DemoGame/SettingData.json"], b'{"key":"A"}')
        self.assertEqual(c.files["ux0:data/radical/DemoGame/save1"], b"player-progress-1")
        self.assertEqual(c.files["ux0:data/radical/DemoGame/sub/backup_save1"], b"player-backup-1")
        # OtherGame was NOT touched by --product DemoGame.
        self.assertEqual(c.files["ux0:data/radical/OtherGame/save0"], b"newer-other-save")

        # Corrupted backup file fails SHA-256 check BEFORE touching the console.
        (bak_dir / "DemoGame" / "save1").write_bytes(b"corrupted")
        c.files["ux0:data/radical/DemoGame/save1"] = b"still-good"
        with self.assertRaises(device.Failed) as e:
            run.restore_saves(c, bak_dir, product="DemoGame")
        self.assertIn("corrupted", str(e.exception))
        self.assertEqual(c.files["ux0:data/radical/DemoGame/save1"], b"still-good")

        # Manual (manifestless) backup folder: requires --product for loose files, works with --product.
        manual = self.dir / "manual-backup"
        manual.mkdir()
        (manual / "SettingData.json").write_bytes(b'{"manual":1}')
        with self.assertRaises(device.Failed) as e:
            run.restore_saves(c, manual)
        self.assertIn("--product", str(e.exception))
        with contextlib.redirect_stdout(io.StringIO()):
            info_m = run.restore_saves(c, manual, product="ManualGame")
        self.assertEqual(info_m["products"], ["ManualGame"])
        self.assertEqual(c.files["ux0:data/radical/ManualGame/SettingData.json"], b'{"manual":1}')

    def test_system_language_pinning_default_override_and_disable(self):
        # Pure resolver checks: default English, canonical case, disable via none/system/flag, explicit --env wins.
        self.assertEqual(run.resolve_system_language([]), "English")
        self.assertEqual(run.resolve_system_language([], "japanese"), "Japanese")
        self.assertEqual(run.resolve_system_language([], "chinesesimplified"), "ChineseSimplified")
        self.assertIsNone(run.resolve_system_language([], "none"))
        self.assertIsNone(run.resolve_system_language([], "system"))
        self.assertIsNone(run.resolve_system_language([], "off"))
        self.assertIsNone(run.resolve_system_language([], "English", no_system_language=True))
        self.assertIsNone(run.resolve_system_language(["RADICAL_SYSTEM_LANGUAGE=Russian"], "English"))
        with self.assertRaises(ValueError):
            run.resolve_system_language([], "Klingon")
        with self.assertRaises(SystemExit) as e:
            run.main(["--host", HOST, "game", "--vpk", str(self.vpk), "--out", str(self.out),
                      "--system-language", "Klingon"])
        self.assertIn("--system-language", str(e.exception))

        # Integration with run_game and _run_ab_on_console: default pins English, --no-system-language omits it,
        # and explicit --env / --env-b overrides it.
        def run_once(out_name, **kwargs):
            c = self._console_with_real_saves()
            out_dir = self.work / "vita" / out_name
            out_dir.mkdir(parents=True, exist_ok=True)
            seen = {}

            def fake(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
                d = f"ux0:data/radical-game/{title}"
                rtxt = con.files[f"{d}/run.txt"].decode("utf-8")
                seen["run.txt"] = rtxt
                rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
                con.files[f"{d}/radical.log"] = (
                    f"I host     env RADICAL_RUN_ID={rid}\n"
                    "I host     persistentDataPath ux0:data/radical-test/DEMO00001/DemoGame (there); "
                    "temporaryCachePath ux0:data/radical-test/DEMO00001/DemoGame/temp (there); "
                    "dataPath ux0:radical-data/demo/Data (there)\n"
                    "I host     RESULT exit 0\n"
                ).encode()
                con.files[f"{d}/icall-report.txt"] = b"Frames completed: 10\n"
                return b"RESULT exit 0", 1.0, "ended"

            with mock.patch.object(run, "launch_and_wait", side_effect=fake), \
                    mock.patch.object(run.time, "sleep"), \
                    contextlib.redirect_stdout(io.StringIO()):
                rc = run.run_game(c, self._game_args(out=str(out_dir), **kwargs))
            self.assertEqual(rc, 0)
            return seen["run.txt"]

        r_default = run_once("lang-default")
        self.assertIn("env RADICAL_SYSTEM_LANGUAGE=English\n", r_default)

        r_ja = run_once("lang-ja", system_language="japanese")
        self.assertIn("env RADICAL_SYSTEM_LANGUAGE=Japanese\n", r_ja)

        r_off = run_once("lang-off", no_system_language=True)
        self.assertNotIn("RADICAL_SYSTEM_LANGUAGE", r_off)

        r_none = run_once("lang-none", system_language="none")
        self.assertNotIn("RADICAL_SYSTEM_LANGUAGE", r_none)

        r_env = run_once("lang-env", env=["RADICAL_SYSTEM_LANGUAGE=Russian"])
        self.assertIn("env RADICAL_SYSTEM_LANGUAGE=Russian\n", r_env)
        self.assertEqual(r_env.count("RADICAL_SYSTEM_LANGUAGE="), 1)

        # In `ab`, default pins English on both states, while per-state --env-b wins for B only.
        c_ab = self._console_with_real_saves()
        meta = run.inspect_vpk(self.vpk)
        ab_seen = []

        def fake_ab(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            d = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{d}/run.txt"].decode("utf-8")
            ab_seen.append(rtxt)
            rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
            con.files[f"{d}/radical.log"] = (
                f"I host     env RADICAL_RUN_ID={rid}\n"
                "I host     persistentDataPath ux0:data/radical-test/DEMO00001/DemoGame (there); "
                "temporaryCachePath ux0:data/radical-test/DEMO00001/DemoGame/temp (there); "
                "dataPath ux0:radical-data/demo/Data (there)\n"
                "I host     RESULT exit 0\n"
            ).encode()
            rows = ["frame\twork_ms\thost_ms"] + [f"{f}\t20.0\t0.0" for f in range(20)]
            con.files[f"{d}/frames.tsv"] = ("\n".join(rows) + "\n").encode()
            con.files[f"{d}/icall-report.txt"] = b"Frames completed: 20\n"
            return b"RESULT exit 0", 1.0, "ended"

        ab_args = argparse.Namespace(
            vpk=str(self.vpk), frames=20, seconds=60,
            env=[], env_a=[], env_b=["RADICAL_SYSTEM_LANGUAGE=French"],
            label_a="A", label_b="B", input=None,
            system_language="English", no_system_language=False,
            clear_saves=False, real_saves=False, save_backup_dir=None, keep_cache=True,
            no_install=False, deploy="auto", window="10-19",
            window_marker=run.DEFAULT_WINDOW_MARKER, stall_ms=50.0,
            expect_build_id=None, expect_data_sha=None, expect_shader_sha=None, allow_data_diff=False,
        )
        with mock.patch.object(run, "launch_and_wait", side_effect=fake_ab), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()):
            res = run._run_ab_on_console(c_ab, meta, ab_args, ["A", "B"], self.out / "ab-lang")
        self.assertTrue(all(r["rc"] == 0 for r in res["runs"]))
        self.assertIn("env RADICAL_SYSTEM_LANGUAGE=English\n", ab_seen[0])
        self.assertIn("env RADICAL_SYSTEM_LANGUAGE=French\n", ab_seen[1])
        self.assertEqual(ab_seen[1].count("RADICAL_SYSTEM_LANGUAGE="), 1)


APP0_CFG = (
    "data app0:/data",
    "schemas app0:/typetrees",
    "shader_cache app0:/shader-cache.bin",
)


def make_app0_vpk(path, title_id="SELF00001", data=None, cfg_lines=APP0_CFG, subst=True, extra=None):
    """A self-contained VPK (the web builders' layout): the game data at app0:/data, schemas at app0:/typetrees, and a
    texture substitution pack that radical-textures.required binds."""
    manifest = b"SUBST-MANIFEST"
    files = {
        "data/globalgamemanagers": b"ggm-app0",
        "data/level0": b"L" * 9000,             # over STAGE_HASH_SMALL_BYTES: size-checked only
        "data/small.txt": b"tiny",
        "typetrees/6000.3.23f1.bin": b"schema",
    }
    if subst:
        files["data/radical-textures/manifest.bin"] = manifest
        files["data/radical-textures.required"] = (hashlib.sha256(manifest).hexdigest() + "\n").encode()
    files.update(data or {})
    files.update(extra or {})
    make_full_vpk(path, title_id=title_id, eboot=b"EBOOT-SELF", shader_cache=b"GXP-SELF", cfg_lines=cfg_lines,
                  extra=files)


def fake_df(c, free):
    c.df_calls = []

    def df(device_name="ux0:"):
        c.df_calls.append(device_name)
        return 4 << 30, free, "sceAppMgrGetDevInfo"
    c.df = df


class SelfContained(Quick):
    """A VPK whose radical-game.txt points its data at app0: (the browser builders' VPKs) runs with nothing staged in
    ux0:radical-data: run.py checks the VPK and the installed app tree instead, keeps the save backup and sandbox,
    and checks for room on ux0: before a big full install."""

    def setUp(self):
        super().setUp()
        self.dir = Path(tempfile.mkdtemp(prefix="radical-app0-"))
        self.addCleanup(shutil.rmtree, self.dir)
        self.out = self.dir / "out"
        self.out.mkdir()

    def _args(self, vpk, **kw):
        a = argparse.Namespace(
            vpk=str(vpk), out=str(self.out), frames=10, seconds=60, env=[], input=None,
            clear_saves=False, keep_cache=False, no_install=False, deploy="auto",
        )
        for k, v in kw.items():
            setattr(a, k, v)
        return a

    def _launch(self, c, seen):
        def fake_launch(con, title, log_path, marker_re, seconds, perf_log, abort_path=None):
            out_dir = f"ux0:data/radical-game/{title}"
            rtxt = con.files[f"{out_dir}/run.txt"].decode("utf-8")
            seen.append(rtxt)
            rid = re.search(r"env RADICAL_RUN_ID=(\S+)", rtxt).group(1)
            root = re.search(r"save_root (\S+)", rtxt).group(1)
            log = (f"I host     env RADICAL_RUN_ID={rid}\n"
                   f"I host     persistentDataPath {root}/Rubinite (there); temporaryCachePath "
                   f"{root}/Rubinite/temp (there); dataPath app0:/data\n"
                   "I host     RESULT exit 0\n").encode()
            con.files[f"{out_dir}/radical.log"] = log
            con.files[f"{out_dir}/icall-report.txt"] = b"Frames completed: 10\n"
            return log, 5.0, "ended"
        return fake_launch

    def test_game_runs_with_nothing_staged_and_keeps_saves_safe(self):
        vpk = self.dir / "self.vpk"
        make_app0_vpk(vpk)
        c = SizedFakeConsole()
        real_save = "ux0:data/radical/Rubinite/save0.dat"
        c.mkdirs("ux0:data/radical/Rubinite")
        c.files[real_save] = b"PLAYER-SAVE"
        seen = []
        backups = self.dir / "backups"
        with mock.patch.object(run, "launch_and_wait", side_effect=self._launch(c, seen)), \
                mock.patch.object(run.time, "sleep"), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            rc = run.run_game(c, self._args(vpk, save_backup_dir=str(backups)))
        self.assertEqual(rc, 0, out.getvalue())
        self.assertEqual(len(c.installed), 1)
        self.assertFalse([k for k in c.files if k.startswith("ux0:radical-data")])
        self.assertIn("save_root ux0:data/radical-test/SELF00001", seen[0])
        self.assertEqual(c.files[real_save], b"PLAYER-SAVE")
        manifests = list(backups.rglob(run.BACKUP_MANIFEST))
        self.assertEqual(len(manifests), 1)
        self.assertIn("Rubinite/save0.dat", manifests[0].read_text(encoding="utf-8"))
        timings = json.loads(next(self.out.glob("*-console/timings.json")).read_text(encoding="utf-8"))
        meta = run.inspect_vpk(vpk)
        self.assertEqual(timings["integrity"]["stage_digest"], run.vpk_data_digest(meta, "data"))
        self.assertEqual(timings["integrity"]["data_dir"], "app0:/data")

    def test_vpk_without_its_data_refused_before_install(self):
        vpk = self.dir / "nodata.vpk"
        make_full_vpk(vpk, cfg_lines=APP0_CFG, extra={"typetrees/x.bin": b"s"})
        c = SizedFakeConsole()
        with self.assertRaises(SystemExit) as e, contextlib.redirect_stdout(io.StringIO()):
            run.run_game(c, self._args(vpk))
        self.assertIn("globalgamemanagers", str(e.exception))
        self.assertEqual(c.installed, [])

        vpk2 = self.dir / "noschema.vpk"
        make_full_vpk(vpk2, cfg_lines=APP0_CFG, extra={"data/globalgamemanagers": b"g"})
        with self.assertRaises(SystemExit) as e, contextlib.redirect_stdout(io.StringIO()):
            run.run_game(c, self._args(vpk2))
        self.assertIn("schemas app0:/typetrees", str(e.exception))
        self.assertEqual(c.installed, [])

        for bad in ("data app0:/../x", "data app0:/"):
            vpk3 = self.dir / "bad.vpk"
            make_full_vpk(vpk3, cfg_lines=(bad,), extra={"data/globalgamemanagers": b"g"})
            with self.assertRaises(SystemExit), contextlib.redirect_stdout(io.StringIO()):
                run.run_game(c, self._args(vpk3))
        self.assertEqual(c.installed, [])

    def test_installed_tree_checked(self):
        vpk = self.dir / "self.vpk"
        make_app0_vpk(vpk)
        meta = run.inspect_vpk(vpk)
        inputs = run._resolve_state_inputs(meta, [])
        self.assertTrue(inputs["self_contained"])
        c = SizedFakeConsole()
        app = "ux0:app/SELF00001"

        def verify(**kw):
            return run.verify_integrity(
                c, meta, inputs["data_dir"], inputs["texture_pack"], texture_subst=inputs["texture_subst"],
                shader_cache=inputs["shader_cache"], schemas=inputs["schemas"], cg_programs=inputs["cg_programs"], **kw)

        with self.assertRaises(device.Failed):
            verify()  # nothing installed
        with contextlib.redirect_stdout(io.StringIO()):
            run.deploy_vpk(c, vpk, meta, mode="full")
        rep = verify()
        self.assertEqual(rep["stage_digest"], run.vpk_data_digest(meta, "data"))
        self.assertEqual(rep["texture_subst_sha256"], hashlib.sha256(b"SUBST-MANIFEST").hexdigest())
        self.assertEqual(rep["shader_cache_sha256"], meta.shader_cache_sha256)
        self.assertTrue(verify(verify_app_tree=True, verify_eboot_hash=True)["stage_digest"])
        self.assertTrue(verify(expect_data_sha=rep["stage_digest"][:12])["stage_digest"])
        with self.assertRaises(device.Failed):
            verify(expect_data_sha="00ff00ff")

        def broken(change, want):
            saved = dict(c.files)
            change()
            try:
                with self.assertRaises(device.Failed) as e:
                    verify()
                self.assertIn(want, str(e.exception))
            finally:
                c.files = saved

        broken(lambda: c.files.pop(f"{app}/data/level0"), "lacks 1 file")
        broken(lambda: c.files.__setitem__(f"{app}/data/stray.bin", b"x"), "has 1 file(s) the VPK doesn't")
        broken(lambda: c.files.__setitem__(f"{app}/data/level0", b"L" * 8999), "bytes, the VPK's")
        broken(lambda: c.files.__setitem__(f"{app}/data/small.txt", b"TINY"), "differs from the VPK")
        broken(lambda: c.files.__setitem__(f"{app}/data/globalgamemanagers", b"ggm-APP0"), "differs from the VPK")
        broken(lambda: c.files.__setitem__(f"{app}/data/radical-textures/manifest.bin", b"SUBST-MANIFESt"),
               "differs from the VPK")
        # A same-size change to a big data file is caught only by the full check (--no-install, or deploy auto).
        c.files[f"{app}/data/level0"] = b"M" * 9000
        verify()
        with self.assertRaises(device.Failed):
            verify(verify_app_tree=True, verify_eboot_hash=True)

    def test_inconsistent_texture_pack_in_the_vpk_refused(self):
        vpk = self.dir / "badsubst.vpk"
        make_app0_vpk(vpk, data={"data/radical-textures.required": b"00" * 32 + b"\n"})
        meta = run.inspect_vpk(vpk)
        c = SizedFakeConsole()
        with contextlib.redirect_stdout(io.StringIO()):
            run.deploy_vpk(c, vpk, meta, mode="full")
        with self.assertRaises(device.Failed) as e:
            run.verify_integrity(c, meta, "app0:/data", "", shader_cache="app0:/shader-cache.bin")
        self.assertIn("radical-textures.required expects", str(e.exception))
        with self.assertRaises(device.Failed) as e:
            run.verify_integrity(c, meta, "app0:/data", "", texture_subst="none")
        self.assertIn("'none'", str(e.exception))

        vpk2 = self.dir / "pack.vpk"
        make_app0_vpk(vpk2, title_id="SELF00002", subst=False,
                      cfg_lines=APP0_CFG + ("texture_pack app0:/texture-pack-f8/manifest.bin",),
                      extra={"texture-pack-f8/manifest.bin": b"PACK"})
        meta2 = run.inspect_vpk(vpk2)
        inputs, pack_digest = run._validate_game_prereqs(c, meta2, [])
        self.assertEqual(pack_digest, hashlib.sha256(b"PACK").hexdigest())  # pinned from the VPK, nothing staged
        with self.assertRaises(SystemExit):
            run._validate_game_prereqs(c, meta2, ["RADICAL_TEXTURE_PACK_SHA256=" + "ab" * 32])
        with contextlib.redirect_stdout(io.StringIO()):
            run.deploy_vpk(c, vpk2, meta2, mode="full")
        rep = run.verify_integrity(c, meta2, "app0:/data", inputs["texture_pack"])
        self.assertEqual(rep["texture_pack_sha256"], pack_digest)

    def test_room_checked_before_a_big_full_install(self):
        vpk = self.dir / "self.vpk"
        make_app0_vpk(vpk)
        meta = run.inspect_vpk(vpk)
        need = run.install_room_needed(vpk, meta)
        cd = sys.modules["console_deploy"]
        c = SizedFakeConsole()
        fake_df(c, need - 1)
        with mock.patch.object(cd, "INSTALL_ROOM_CHECK_BYTES", 1), contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(device.Failed) as e:
                run.deploy_vpk(c, vpk, meta, mode="full")
            self.assertIn("nothing was installed", str(e.exception))
            self.assertEqual(c.installed, [])
            with self.assertRaises(device.Failed):
                run.deploy_vpk(c, vpk, meta, mode="auto")  # the fallback to a full install checks too
            self.assertEqual(c.installed, [])
            fake_df(c, need)
            res = run.deploy_vpk(c, vpk, meta, mode="auto")
        self.assertEqual(res["method"], "full")
        self.assertEqual(res["room"], {"free": need, "needed": need})
        self.assertEqual(c.df_calls, ["ux0:"])
        # An eboot-only or up-to-date deploy installs nothing, so it doesn't ask.
        with mock.patch.object(cd, "INSTALL_ROOM_CHECK_BYTES", 1), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(run.deploy_vpk(c, vpk, meta, mode="auto")["method"], "up-to-date")
        self.assertEqual(c.df_calls, ["ux0:"])
        # Below the threshold (the default 128 MiB), no agent launch at all.
        c2 = SizedFakeConsole()
        fake_df(c2, 0)
        with contextlib.redirect_stdout(io.StringIO()):
            run.deploy_vpk(c2, vpk, meta, mode="full")
        self.assertEqual(c2.df_calls, [])

    def test_install_prints_progress_and_waits_by_size(self):
        self.assertEqual(device.install_answer_seconds(0), 1800)
        self.assertEqual(device.install_answer_seconds(600 << 20), 2400)
        vpk = self.dir / "big.bin"
        vpk.write_bytes(b"\0" * (3 << 20))
        sent, timeouts = [], []

        class Sock:
            def __enter__(self):
                return self

            def __exit__(self, *a):
                return False

            def sendall(self, data):
                sent.append(len(data))

            def settimeout(self, t):
                timeouts.append(t)

            def recv(self, n):
                return b"Installed\n"

        con = device.Console.__new__(device.Console)
        con.host = HOST
        con.check_lock = lambda: None
        with mock.patch.object(device.socket, "create_connection", return_value=Sock()), \
                mock.patch.object(device, "INSTALL_PROGRESS_BYTES", 1 << 20), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(con.install(str(vpk)), "Installed")
        self.assertEqual(sum(sent[1:]), 3 << 20)
        self.assertEqual(timeouts, [300, device.install_answer_seconds(3 << 20)])
        self.assertIn("install: sent 3 of 3 MiB", out.getvalue())

    def test_ab_on_a_self_contained_vpk(self):
        vpk = self.dir / "self.vpk"
        make_app0_vpk(vpk)
        meta = run.inspect_vpk(vpk)
        c = SizedFakeConsole()
        seen = []
        args = argparse.Namespace(
            vpk=str(vpk), frames=10, seconds=60, env=[], env_a=["RADICAL_X=0"], env_b=["RADICAL_X=1"],
            label_a="off", label_b="on", input=None, clear_saves=False, keep_cache=False,
            no_install=False, deploy="auto", window=None, window_marker=run.DEFAULT_WINDOW_MARKER,
            stall_ms=50.0, expect_build_id=None, expect_data_sha=run.vpk_data_digest(meta, "data")[:12],
            expect_shader_sha=None, save_backup_dir=str(self.dir / "backups"),
        )
        with mock.patch.object(run, "launch_and_wait", side_effect=self._launch(c, seen)), \
                mock.patch.object(run.time, "sleep"), \
                mock.patch.object(run, "parse_run_metrics", return_value={
                    "phases": {}, "window_complete": True, "window_error": None}), \
                mock.patch.object(run, "format_phases_line", return_value=""), \
                contextlib.redirect_stdout(io.StringIO()):
            res = run._run_ab_on_console(c, meta, args, ["A", "B"], self.dir / "ab")
        self.assertEqual(len(c.installed), 1)
        self.assertEqual(res["integrity"]["stage_digest"], run.vpk_data_digest(meta, "data"))
        self.assertEqual([r["rc"] for r in res["runs"]], [0, 0])
        self.assertTrue(all("save_root ux0:data/radical-test/SELF00001" in t for t in seen))
        # Two consoles with the same self-contained VPK agree; a different data set doesn't.
        other = dict(res["integrity"], host="192.0.2.11")
        run.check_cross_console_integrity([res["integrity"], other])
        with self.assertRaises(device.Failed):
            run.check_cross_console_integrity([res["integrity"], dict(other, stage_digest="f" * 64)])


if __name__ == "__main__":
    unittest.main()
