"""A known difference must still come from a completed conformance run."""
import io
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "conformance"))
import conformance as conf


class ProbeOutcome(unittest.TestCase):
    def outcome(self, output, rc=0, *, xfail=False):
        case = {"id": "probe", "probe": "Probe", "fps": 60}
        if xfail:
            case["xfail"] = "known difference"

        def launch(cmd, **kwargs):
            if output is not None:
                Path(cmd[cmd.index("-conf-out") + 1]).write_text(output, encoding="utf-8")
            if rc == "timeout":
                raise subprocess.TimeoutExpired(cmd, kwargs["timeout"])
            return subprocess.CompletedProcess(cmd, rc)

        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            args = SimpleNamespace(work=work, ids=[], schemas=work, radical_exe=work / "host")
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
                    patch.object(conf, "pick", return_value=[case]), patch.object(subprocess, "run", launch), \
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
