"""Execution, fixture requirements and comparison of Unity conformance probes."""
import io
import os
import subprocess
import sys
import tempfile
import unittest
from contextlib import ExitStack, redirect_stderr, redirect_stdout
from pathlib import Path
from threading import Barrier
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "conformance"))
import conformance as conf


class FixtureReuse(unittest.TestCase):
    def test_sources_digest_follows_manifest(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp)
            (src / "Probe.cs").write_text("class Probe {}\n")
            with patch.object(conf, "UNITY_SRC", src), patch.object(conf, "UNITY_VERSION", "6000.3.23f1"):
                first = conf.sources_digest()
                with patch.dict(conf.MANIFEST["dependencies"], {"com.unity.extra": "1.0.0"}):
                    self.assertNotEqual(first, conf.sources_digest())

    def test_key_follows_pack_compiler_inputs_and_variant_flags(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(conf, "ROOT", Path(tmp)), \
                patch.object(subprocess, "check_output", return_value=b"bridge.cpp\0"):
            root = Path(tmp)
            (root / "bridge.cpp").write_text("first")
            for name in ("local", "shared"):
                (root / name / conf.MANAGED).mkdir(parents=True)
                (root / name / conf.STAMP).write_text("same player")
                (root / name / conf.MANAGED / "test.dll").write_bytes(b"managed")
            player = root / "local"
            key = conf.assembly_key(player)
            self.assertEqual(key, conf.assembly_key(root / "shared"))
            with patch.object(conf, "PACK_ASSEMBLIES", ["different"]):
                self.assertNotEqual(key, conf.assembly_key(player))
            with patch.dict(conf.BUILDS, mono=["new-flag"]):
                self.assertNotEqual(key, conf.assembly_key(player))
            (root / "bridge.cpp").write_text("second")
            self.assertNotEqual(key, conf.assembly_key(player))

    def test_worktree_reuses_matching_main_only_and_preserves_local_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            main, checkout = Path(tmp) / "main", Path(tmp) / "topic"
            args = SimpleNamespace(work=checkout / "work" / conf.project_dir())
            root = main / "work" / conf.project_dir()
            ga = conf.game_assembly(SimpleNamespace(work=root), "mono")
            ga.parent.mkdir(parents=True)
            ga.touch()
            build = root / "radical-mono"
            (build / "pack").mkdir()
            (build / "pack/game-pack.json").touch()
            (build / "assembly.sha256").write_text("current")
            with patch.object(conf, "ROOT", checkout), patch.object(conf, "main_checkout", return_value=main), \
                    patch.object(conf, "find_player"), patch.object(conf, "assembly_key", return_value="current"), \
                    patch.dict(os.environ, RADICAL_DN2CPP_UNPINNED="0"), \
                    patch.object(conf, "write_pack", side_effect=RuntimeError("needs a build")):
                conf.cmd_build(args, needed=["mono"])
                self.assertEqual(conf.game_assembly(args, "mono"), ga)
                self.assertTrue(args.work.is_relative_to(checkout))
                # The main checkout can start a rebuild between reading and leasing the stamp.
                with patch.object(Path, "read_text", return_value="current"), \
                        patch.object(Path, "open", side_effect=FileNotFoundError), \
                        redirect_stderr(io.StringIO()) as errors, ExitStack() as leases, self.assertRaises(SystemExit):
                    conf.cmd_build(args, needed=["mono"], leases=leases)
                self.assertIn("shared fixture changed", errors.getvalue())
                (build / "assembly.sha256").write_text("stale")
                with self.assertRaisesRegex(RuntimeError, "needs a build"):
                    conf.cmd_build(args, needed=["mono"])
                self.assertTrue(conf.game_assembly(args, "mono").is_relative_to(checkout))
                self.assertEqual((build / "assembly.sha256").read_text(), "stale")


class ProbeOutcome(unittest.TestCase):
    def outcome(self, output, rc=0, *, xfail=False, extra=(), strict=False, all_cases=False, on_launch=None):
        case = {"id": "probe", "probe": "Probe", "fps": 60}
        if xfail:
            case["xfail"] = "known difference"

        def launch(cmd, **kwargs):
            if on_launch:
                on_launch(cmd, kwargs["env"])
            if output is not None:
                Path(cmd[cmd.index("-conf-out") + 1]).write_text(output, encoding="utf-8")
            if rc == "timeout":
                raise subprocess.TimeoutExpired(cmd, kwargs["timeout"])
            return subprocess.CompletedProcess(cmd, rc)

        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            args = SimpleNamespace(work=work, ids=[], schemas=work, radical_exe=work / "host",
                                   jobs=2, all=all_cases, strict=strict)
            args.radical_exe.touch()
            (work / (conf.UNITY_VERSION + ".bin")).touch()
            (work / "probe.txt").write_text("ok\nEND\n", encoding="utf-8")
            ga = conf.game_assembly(args, "default")
            ga.parent.mkdir(parents=True)
            ga.touch()
            pack = conf.build_dir(args, "default") / "pack" / "game-pack.json"
            pack.parent.mkdir()
            pack.write_text('{"game":{"builds":[{"files":{}}]}}', encoding="utf-8")
            log = io.StringIO()
            with patch.object(conf, "GOLDENS", work), patch.object(conf, "find_player", return_value=work), \
                    patch.object(conf, "pick", return_value=[case, *extra]), patch.object(subprocess, "run", launch), \
                    redirect_stdout(log):
                try:
                    conf.cmd_test(args)
                except SystemExit as exc:
                    return exc.code, log.getvalue()
                return 0, log.getvalue()

    def test_failed_process_even_after_end(self):
        for rc in (139, "timeout"):
            for xfail in (False, True):
                with self.subTest(rc=rc, xfail=xfail):
                    code, log = self.outcome("other\nEND\n" if xfail else "ok\nEND\n", rc, xfail=xfail)
                    self.assertEqual(code, 1, log)
                    self.assertIn(str(rc), log)

    def test_xfail_requires_complete_output(self):
        for output in (None, "partial\n", "ERROR failed\nEND\n", "LOG exception\nEND\n"):
            with self.subTest(output=output):
                code, log = self.outcome(output, xfail=True)
                self.assertEqual(code, 1, log)

    def test_completed_probes(self):
        for xfail in (False, True):
            self.assertEqual(self.outcome("ok\nEND\n", xfail=xfail)[0], int(xfail))
            self.assertEqual(self.outcome("other\nEND\n", xfail=xfail)[0], int(not xfail))

    def test_strict_requires_every_variant(self):
        extra = [{"id": "other", "probe": "Probe", "fps": 60, "build": "mono", "opt_in": True}]
        for strict, all_cases in ((True, False), (False, True), (True, True)):
            code, log = self.outcome("ok\nEND\n", strict=strict, all_cases=all_cases, extra=extra)
            self.assertEqual(code, int(strict and all_cases), log)
            self.assertIn("1 pass", log)
            self.assertEqual("1 skip" in log, all_cases)

    def test_strict_requires_player(self):
        with tempfile.TemporaryDirectory() as tmp, redirect_stderr(io.StringIO()):
            for args, code in (([], conf.SKIP), (["--strict"], 1)):
                with self.assertRaises(SystemExit) as exc:
                    conf.main(["test", "--player", tmp, *args])
                self.assertEqual(exc.exception.code, code)

    def test_parallel_runs_keep_separate_outputs_and_graphics(self):
        both_started = Barrier(2, timeout=5)
        paths = {}

        def verify(cmd, env):
            rid = Path(cmd[cmd.index("-conf-out") + 1]).parent.name
            paths[rid] = cmd[cmd.index("--work") + 1]
            both_started.wait()
            self.assertEqual(env["RADICAL_WINDOW"], "hidden")
            self.assertEqual(env["RADICAL_AUDIO"], "null")
            self.assertEqual(env["RADICAL_ICALL_REPORT"], "0")
            self.assertEqual(env["RADICAL_FRAMES"], "0")
            self.assertNotIn("RADICAL_INPUT_SCRIPT", env)
            self.assertEqual(env.get("RADICAL_GFX"), None if rid == "camera" else "null")
            self.assertGreater(int(cmd[cmd.index("--frames") + 1]), 0)

        extra = [{"id": "camera", "probe": "Camera", "fps": 60, "graphics": True, "golden": "probe"}]
        with patch.dict(os.environ, RADICAL_GFX="null", RADICAL_INPUT_SCRIPT="local.txt"):
            code, log = self.outcome("ok\nEND\n", strict=True, extra=extra, on_launch=verify)
        self.assertEqual(code, 0, log)
        self.assertIn("2 pass", log)
        self.assertNotEqual(paths["camera"], paths["probe"])


class JointResults(unittest.TestCase):
    def test_pose_identity_sign_and_invalid_values(self):
        p = "f:00000000,f:00000000,f:00000000"
        q = p + ",f:3F800000"
        row = f"joint sample=0 bone=3 local={p} rotation={q} world={p} orientation={q}"
        self.assertEqual(conf.joint_errors(row, row.replace("3F800000", "BF800000")), (0, 0))
        for bad in ("7FC00000", "7F800000", "00000000"):
            self.assertIsNone(conf.joint_errors(row, row.replace("3F800000", bad)))
        self.assertIsNone(conf.joint_errors(row, row.replace("bone=3", "bone=4")))
        self.assertIsNone(conf.joint_errors(row, row.split(" world")[0]))
        with redirect_stdout(io.StringIO()):
            self.assertEqual(conf.differences(row, row.replace("00000000", "3F800000", 1), pose=True)[0], 1)
            self.assertEqual(conf.differences(row, row.replace(q, "f:3F800000," + p), pose=True)[0], 1)


class Trajectories(unittest.TestCase):
    def test_first_mismatch_and_peak_for_each_vector(self):
        reference = "frame tick=0 v=p:0,p:0 x=p:0\nframe tick=1 v=p:0,p:0 x=p:0\n"
        got = "frame tick=0 v=p:-1,p:0 x=p:0\nframe tick=1 v=p:3,p:4 x=p:2\n"
        self.assertEqual(conf.trajectory_summary(reference, got), [
            "    v first differs at tick 0, maximum error 0.000500 at tick 1",
            "    x first differs at tick 1, maximum error 0.000200 at tick 1"])
        self.assertEqual(conf.differences(reference, got)[0], 2)
        self.assertEqual(conf.trajectory_summary(reference, reference), [])

    def test_bad_or_unaligned_traces_never_get_distance_scores(self):
        reference = "frame tick=1 x=p:1,p:2\n"
        for got in ("", "frame tick=2 x=p:1,p:2", "frame tick=1 x=p:3", "frame tick=1 x=p:?,p:1"):
            with self.subTest(got=got):
                self.assertEqual(conf.trajectory_summary(reference, got), [])
                self.assertEqual(conf.differences(reference, got)[0], 1)
