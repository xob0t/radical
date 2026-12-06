"""tools/port_locate.py, the locator a game port's scripts/locate.py loads, on fake checkouts in a temporary folder.

    python -I -m unittest discover -s tools/tests

- Radical is found by RADICAL_ROOT, by the deprecated RADICAL (with one warning), or by a `radical` or
  `projects/radical` folder beside the port's repo or one of its parents; a folder without the marker file isn't taken;
  RADICAL and RADICAL_ROOT naming two checkouts, a variable naming a folder without the marker, and no Radical at all
  are errors naming the variable.
- tools/api.json: each version a tool needs must equal the port's; a missing file, bad JSON, a missing key, another
  version, or a key the port doesn't list is an error that says which.
- build/radical.exe: missing, older than a source, or newer than every source (without ninja's build.ninja).
- The report is printed once per checkout; radical_tools puts tools/<subdir> on sys.path and checks the API that folder
  is covered by; the port's other checkouts may be optional; game() takes the variable or the first candidate that
  exists; sources() records every checkout found.
- The bootstrap in port_locate's docstring, written out as a port's scripts/locate.py, finds this Radical, loads
  port_locate from it and passes its API check: the snippet ports copy works with this checkout's tools/api.json.
"""

import importlib.util
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True
RADICAL = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location("port_locate_under_test", RADICAL / "tools" / "port_locate.py")
pl = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(pl)

API = {"pipeline": 4, "run_harness": 2, "vita_target": 9}


def make_radical(root, api=API, exe=True):
    (root / "tools" / "recovered").mkdir(parents=True)
    (root / "tools" / "recovered" / "build.py").write_text("", encoding="utf-8")
    if api is not None:
        (root / "tools" / "api.json").write_text(json.dumps(api), encoding="utf-8")
    (root / "runtime").mkdir()
    (root / "runtime" / "a.cpp").write_text("", encoding="utf-8")
    if exe:
        (root / "build").mkdir()
        (root / "build" / "radical.exe").write_text("", encoding="utf-8")
        later = time.time() + 10
        os.utime(root / "build" / "radical.exe", (later, later))
    return root


class Base(unittest.TestCase):
    def setUp(self):
        self.d = Path(tempfile.mkdtemp(prefix="radical-port-locate-"))
        self.addCleanup(shutil.rmtree, self.d, ignore_errors=True)
        # <d>/projects/port is the port's repo; <d>/projects/radical, when made, is Radical's.
        self.repo = self.d / "projects" / "port"
        self.repo.mkdir(parents=True)
        self.out = io.StringIO()

    def locator(self, env=None, checkouts=(), api=API):
        return pl.Locator(self.repo, api, checkouts=checkouts, env=env or {}, stream=self.out)


class Find(Base):
    def test_sibling(self):
        root = make_radical(self.d / "projects" / "radical")
        self.assertEqual(self.locator().radical_root(), root.resolve())

    def test_projects_folder_from_a_worktree(self):
        root = make_radical(self.d / "projects" / "radical")
        self.repo = self.d / "worktrees" / "port" / "feature-abc"
        self.repo.mkdir(parents=True)
        self.assertEqual(self.locator().radical_root(), root.resolve())

    def test_folder_without_marker_is_not_taken(self):
        (self.d / "projects" / "radical").mkdir()
        with self.assertRaises(pl.LocateError) as e:
            self.locator().radical_root()
        self.assertIn("can't find radical: set RADICAL_ROOT", str(e.exception))

    def test_env(self):
        root = make_radical(self.d / "elsewhere")
        make_radical(self.d / "projects" / "radical")
        self.assertEqual(self.locator({"RADICAL_ROOT": str(root)}).radical_root(), root.resolve())

    def test_env_without_marker(self):
        with self.assertRaises(pl.LocateError) as e:
            self.locator({"RADICAL_ROOT": str(self.d)}).radical_root()
        self.assertIn(f"RADICAL_ROOT={self.d}: no tools/recovered/build.py there", str(e.exception))

    def test_deprecated_alias_warns_once(self):
        root = make_radical(self.d / "elsewhere")
        loc = self.locator({"RADICAL": str(root)})
        self.assertEqual(loc.radical_root(), root.resolve())
        self.assertEqual(loc.radical_root(), root.resolve())
        self.assertEqual(self.out.getvalue().count("RADICAL is deprecated: set RADICAL_ROOT"), 1)

    def test_alias_naming_another_checkout(self):
        a, b = make_radical(self.d / "a"), make_radical(self.d / "b")
        with self.assertRaises(pl.LocateError) as e:
            self.locator({"RADICAL_ROOT": str(a), "RADICAL": str(b)}).radical_root()
        self.assertIn("name two Radical checkouts. RADICAL is a deprecated alias of RADICAL_ROOT", str(e.exception))
        self.assertEqual(self.locator({"RADICAL_ROOT": str(a), "RADICAL": str(a)}).radical_root(), a.resolve())

    def test_error_is_a_system_exit(self):
        with self.assertRaises(SystemExit):
            self.locator().radical_root()


class Api(Base):
    def setUp(self):
        super().setUp()
        self.root = self.d / "projects" / "radical"

    def test_match(self):
        make_radical(self.root)
        loc = self.locator()
        self.assertEqual(loc.radical(needs=("pipeline", "vita_target")), self.root.resolve())
        report = self.out.getvalue()
        self.assertIn(f"radical: {self.root.resolve()} (git ", report)
        self.assertIn("pipeline API 4, run_harness API 2, vita_target API 9; build/radical.exe newer than", report)
        loc.radical()
        self.assertEqual(self.out.getvalue().count("radical: "), 1)  # once per checkout

    def test_other_version(self):
        make_radical(self.root, api=dict(API, vita_target=8))
        with self.assertRaises(pl.LocateError) as e:
            self.locator().radical(needs=("vita_target",), exe=False)
        self.assertIn("has vita_target API 8; this repo is written for 9", str(e.exception))
        self.locator().radical(needs=("pipeline",), exe=False)  # only what the tool needs is checked

    def test_missing_key(self):
        make_radical(self.root, api={"pipeline": 4})
        with self.assertRaises(pl.LocateError) as e:
            self.locator().radical(needs=("run_harness",), exe=False)
        self.assertIn("has run_harness API none; this repo is written for 2", str(e.exception))

    def test_key_the_port_does_not_list(self):
        make_radical(self.root)
        with self.assertRaises(pl.LocateError) as e:
            self.locator().radical(needs=("texture_pack",), exe=False)
        self.assertIn("names no texture_pack API version", str(e.exception))

    def test_no_api_json(self):
        make_radical(self.root, api=None)
        with self.assertRaises(pl.LocateError) as e:
            self.locator().radical(exe=False)
        self.assertIn("has no tools/api.json: it is older than the Radical this repo needs (pipeline 4, run_harness 2",
                      str(e.exception))

    def test_bad_json(self):
        make_radical(self.root)
        (self.root / "tools" / "api.json").write_text("{", encoding="utf-8")
        with self.assertRaises(pl.LocateError) as e:
            self.locator().radical(exe=False)
        self.assertIn("api.json", str(e.exception))
        (self.root / "tools" / "api.json").write_text("[4]", encoding="utf-8")
        with self.assertRaises(pl.LocateError) as e:
            self.locator().radical(exe=False)
        self.assertIn("not a JSON object", str(e.exception))

    def test_given_root(self):
        other = make_radical(self.d / "given")
        self.assertEqual(self.locator().radical(root=other, exe=False), other.resolve())
        with self.assertRaises(pl.LocateError) as e:
            self.locator().radical(root=self.d, exe=False)
        self.assertIn("no tools/recovered/build.py there", str(e.exception))


class Exe(Base):
    def test_status(self):
        root = make_radical(self.d / "r", exe=False)
        ok, why = pl.exe_status(root)
        self.assertFalse(ok)
        self.assertIn("no ", why)
        self.assertIn("cmake -G Ninja -B build", why)
        (root / "build").mkdir()
        exe = root / "build" / "radical.exe"
        exe.write_text("", encoding="utf-8")
        old = time.time() - 100
        os.utime(exe, (old, old))
        ok, why = pl.exe_status(root)
        self.assertFalse(ok)
        self.assertIn("older than a source in runtime/ or hosts/", why)
        new = time.time() + 100
        os.utime(exe, (new, new))
        self.assertEqual(pl.exe_status(root), (True, "newer than every source in runtime/ and hosts/ (no ninja to ask)"))

    def test_stale_exe_stops_radical(self):
        root = make_radical(self.d / "projects" / "radical", exe=False)
        with self.assertRaises(pl.LocateError) as e:
            self.locator().radical()
        self.assertIn(f"Rebuild it: cmake --build {root.resolve() / 'build'}", str(e.exception))
        self.assertEqual(self.locator().radical(exe=False), root.resolve())


class Checkouts(Base):
    PORT = pl.Checkout("old-port", env="OLD_PORT", aliases=("OLD_VITA_PORT",), marker="tools/Engine.cs")

    def make_port(self, where):
        (where / "tools").mkdir(parents=True)
        (where / "tools" / "Engine.cs").write_text("", encoding="utf-8")
        return where

    def test_found_by_folder_and_env(self):
        found = self.make_port(self.d / "projects" / "old-port")
        self.assertEqual(self.locator(checkouts=[self.PORT]).checkout("old-port"), found.resolve())
        other = self.make_port(self.d / "other")
        self.assertEqual(self.locator({"OLD_VITA_PORT": str(other)}, [self.PORT]).checkout("old-port"), other.resolve())
        self.assertIn("OLD_VITA_PORT is deprecated: set OLD_PORT to the old-port checkout instead", self.out.getvalue())

    def test_required_and_optional(self):
        with self.assertRaises(pl.LocateError) as e:
            self.locator(checkouts=[self.PORT]).checkout("old-port")
        self.assertIn("can't find old-port: set OLD_PORT", str(e.exception))
        self.assertIsNone(self.locator(checkouts=[self.PORT]).checkout("old-port", required=False))
        optional = pl.Checkout("opt", env="OPT", marker="x", required=False)
        self.assertIsNone(self.locator(checkouts=[optional]).checkout("opt"))
        with self.assertRaises(pl.LocateError):
            self.locator().checkout("unknown")

    def test_sources(self):
        root = make_radical(self.d / "projects" / "radical")
        port = self.make_port(self.d / "projects" / "old-port")
        optional = pl.Checkout("absent", env="ABSENT", marker="x", required=False)
        with mock.patch.object(pl, "git_revision", lambda p: "rev"):
            info = self.locator(checkouts=[self.PORT, optional]).sources("my-port")
        self.assertEqual(info, {"my-port": "rev",
                                "radical": {"path": str(root.resolve()), "git": "rev", "api": API},
                                "old-port": {"path": str(port.resolve()), "git": "rev"}})

    def test_game(self):
        loc = self.locator({"GAME": str(self.d / "g")})
        self.assertEqual(loc.game("GAME", self.d / "default"), (self.d / "g").resolve())
        second = self.d / "second"
        second.mkdir()
        self.assertEqual(self.locator().game("GAME", [self.d / "first", second]), second)
        self.assertEqual(self.locator().game("GAME", self.d / "missing"), self.d / "missing")
        with self.assertRaises(pl.LocateError):
            self.locator().game("GAME", [])


class Tools(Base):
    def test_radical_tools(self):
        root = make_radical(self.d / "projects" / "radical")
        before = list(sys.path)
        self.addCleanup(lambda: sys.path.__setitem__(slice(None), before))
        loc = self.locator()
        with mock.patch.object(loc, "radical", wraps=loc.radical) as radical:
            self.assertEqual(loc.radical_tools("coverage", "recovered", exe=False, needs=("vita_target",)),
                             root.resolve())
        radical.assert_called_once_with(needs=("pipeline", "run_harness", "vita_target"), exe=False)
        self.assertEqual(sys.path[:2], [str(root.resolve() / "tools" / "recovered"),
                                        str(root.resolve() / "tools" / "coverage")])

    def test_port_helpers_checked_automatically(self):
        make_radical(self.d / "projects" / "radical", api={**API, "port_helpers": 1})
        loc = self.locator(api={**API, "port_helpers": 2})
        with self.assertRaises(pl.LocateError) as e:
            loc.radical(exe=False)
        self.assertIn("port_helpers API 1; this repo is written for 2", str(e.exception))
        with self.assertRaises(pl.LocateError) as e:
            loc.radical_tools("recovered", exe=False)
        self.assertIn("port_helpers API 1; this repo is written for 2", str(e.exception))


class Bootstrap(unittest.TestCase):
    """The docstring's scripts/locate.py, run as a port would: against this checkout of Radical."""

    def test_docstring_bootstrap(self):
        doc = pl.__doc__
        start = doc.index("    import importlib.util, os, sys")
        end = doc.index("\n", doc.index("        return LOCATOR.checkout(\"t2d-no-fate-vita\")"))
        snippet = textwrap.dedent(doc[start:end])
        want = json.loads((RADICAL / "tools" / "api.json").read_text(encoding="utf-8"))
        api = dict(re.findall(r'"(\w+)": (\d+)', snippet[snippet.index("API = "):snippet.index("\n", snippet.index("API = "))]))
        for k, v in api.items():
            self.assertEqual(want.get(k), int(v), f"the docstring's API {k} is not this Radical's")
        with tempfile.TemporaryDirectory(prefix="radical-port-locate-") as d:
            d = Path(d)
            (d / "port" / "scripts").mkdir(parents=True)
            (d / "port" / "scripts" / "locate.py").write_text(snippet, encoding="utf-8")
            (d / "old" / "tools" / "downgrade" / "repairs").mkdir(parents=True)
            (d / "old" / "tools" / "downgrade" / "repairs" / "Engine.cs").write_text("", encoding="utf-8")
            probe = ("import sys; sys.path.insert(0, sys.argv[1]); import locate; "
                     "print(locate.radical(exe=False, needs=tuple(locate.API))); print(locate.port())")
            env = dict(os.environ, RADICAL_ROOT=str(RADICAL), T2D_PORT=str(d / "old"))
            env.pop("RADICAL", None)
            env.pop("T2D_VITA_PORT", None)
            r = subprocess.run([sys.executable, "-I", "-c", probe, str(d / "port" / "scripts")], capture_output=True,
                               text=True, env=env, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.splitlines(), [str(RADICAL), str((d / "old").resolve())])
        self.assertIn(f"radical: {RADICAL} (git ", r.stderr)


if __name__ == "__main__":
    unittest.main()
