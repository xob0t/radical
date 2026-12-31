"""The standalone engine test command, without invoking CMake or a player."""

import importlib.util
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("engine_test", Path(__file__).resolve().parents[1] / "test.py")
engine = importlib.util.module_from_spec(spec)
spec.loader.exec_module(engine)


class EngineTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.enterContext(patch.object(engine, "BUILD", self.root))
        self.enterContext(patch.object(engine, "SUITE", self.root))
        self.enterContext(patch.dict(os.environ, RADICAL_DN2CPP_ROOT=str(self.root)))
        self.commands = self.enterContext(patch.object(subprocess, "run"))
        self.commands.return_value.returncode = 0

    def test_full_build_runs_native_and_both_complete_suites(self):
        engine.main([])
        configure, build, native, check, test, legacy_check, legacy_test = [c.args[0] for c in self.commands.call_args_list]
        self.assertIn("-DRADICAL_PHYSICS3D:BOOL=ON", configure)
        self.assertIn("-DRADICAL_NAVMESH:BOOL=ON", configure)
        self.assertIn(f"-DRADICAL_TEST_PYTHON:FILEPATH={Path(sys.executable).as_posix()}", configure)
        self.assertIn("--build", build)
        self.assertEqual(native[0], "ctest")
        self.assertIn("^engine$", native)
        self.assertIn("--no-tests=error", native)
        for cmd in (check, legacy_check):
            self.assertIn("check", cmd)
        for cmd in (test, legacy_test):
            self.assertIn("test", cmd)
            self.assertIn("--all", cmd)
            self.assertIn("--strict", cmd)
        self.assertNotIn("--unity-2020", test)
        self.assertIn("--unity-2020", legacy_test)

    def test_filtered_run_expands_probe_once_and_only_builds_engine(self):
        (self.root / "build.ninja").touch()
        engine.configure()
        opts = [s[2:] for s in self.commands.call_args.args[0] if str(s).startswith("-D")]
        (self.root / "CMakeCache.txt").write_text("\n".join(opts))
        self.commands.reset_mock()
        cases = self.root / "2020" / "cases"
        cases.mkdir(parents=True)
        for name in ("left", "right"):
            (cases / f"{name}.json").write_text('{"probe":"movement"}')
        engine.main(["movement", "left"])
        build, check, test = [c.args[0] for c in self.commands.call_args_list]
        self.assertIn("--target", build)
        self.assertIn("radical", build)
        self.assertIn("--unity-2020", check)
        self.assertIn("--unity-2020", test)
        self.assertEqual(test.count("left"), 1)
        self.assertIn("right", test)
        self.assertNotIn("--all", test)
        self.assertIn("--strict", test)

    def test_stale_options_reconfigure(self):
        (self.root / "build.ninja").touch()
        (self.root / "CMakeCache.txt").write_text("RADICAL_PHYSICS3D:BOOL=OFF")
        engine.configure()
        self.assertIn("-DRADICAL_PHYSICS3D:BOOL=ON", self.commands.call_args.args[0])

    def test_unknown_selector_aborts_before_build(self):
        with self.assertRaisesRegex(SystemExit, "typo"):
            engine.main(["typo"])
        self.commands.assert_not_called()

    def test_exact_case_wins_over_probe_with_same_name(self):
        cases = self.root / "cases"
        cases.mkdir()
        for name in ("float", "float-ieee32"):
            (cases / f"{name}.json").write_text('{"probe":"float"}')
        self.assertEqual(engine.select(["float"]), [([], ["float"])])

    def test_unavailable_conformance_suite_fails_gate(self):
        self.commands.side_effect = lambda cmd, **kw: subprocess.CompletedProcess(cmd, 77 if "test" in cmd else 0)
        with self.assertRaises(SystemExit) as result:
            engine.main([])
        self.assertNotEqual(result.exception.code, 0)


if __name__ == "__main__":
    unittest.main()
