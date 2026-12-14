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
