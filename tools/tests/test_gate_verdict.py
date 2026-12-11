"""tools/gate/verdict.py: the gate's pure comparison and report code, and gate.py's re-exports of it.

    python -I -m unittest discover -s tools/tests
"""

import importlib.util
import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
GATE = Path(__file__).resolve().parents[1] / "gate"


def load(name):
    spec = importlib.util.spec_from_file_location(name, GATE / f"{name}.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


gate = load("gate")
verdict = sys.modules["verdict"]  # the module gate.py imported


class ModuleTest(unittest.TestCase):
    def test_gate_reexports_the_verdict_code(self):
        for name in ("compare", "missing_evidence", "replay_result", "report_md", "colab_result", "shot_frame",
                     "FRAME", "SHOT"):
            self.assertIs(getattr(gate, name), getattr(verdict, name), name)

    def test_verdict_needs_no_gate_machinery(self):
        # Pure: it loads on its own, without gate.py's local config, caches or subprocess helpers.
        v = load("verdict")
        for name in ("subprocess", "shutil", "local_config", "RunCache", "Builder", "FileLock"):
            self.assertFalse(hasattr(v, name), name)
        self.assertEqual(v.shot_frame("shot-1500-backbuffer.png"), 1500)
        self.assertIsNone(v.shot_frame("menu.png"))


def ab(**kw):
    rep = {"base": {"rc": 0}, "pr": {"rc": 0}, "traces_identical": True, "first_trace_diff": None,
           "shot_results": [], "death_frame": {"base": 2766, "pr": 2766}}
    rep.update(kw)
    return rep


class ColabResultTest(unittest.TestCase):
    def test_identical_ab_passes(self):
        r = verdict.colab_result(ab(), {"death": 2766})
        self.assertEqual((r["status"], r["first"], r["death"]), ("PASS", None, (2766, 2766)))

    def test_trace_split_is_a_diff_from_its_frame(self):
        r = verdict.colab_result(ab(traces_identical=False, first_trace_diff={
            "line": 4, "base": "RUB_TRACE f=812 hp=3", "pr": "RUB_TRACE f=812 hp=2"}), {})
        self.assertEqual((r["status"], r["first"]), ("DIFF", 812))
        self.assertIn("traces part at line 5 (f=812)", r["notes"])

    def test_a_failed_side_fails(self):
        r = verdict.colab_result(ab(pr={"rc": 139}), {})
        self.assertEqual(r["status"], "FAIL")
        self.assertIn("pr exit 139", r["notes"])

    def test_death_moves_and_stale_baseline(self):
        r = verdict.colab_result(ab(death_frame={"base": 2766, "pr": 2801}), {"death": 2700})
        self.assertEqual(r["status"], "DIFF")
        self.assertIn("death frame 2766→2801", r["notes"])
        self.assertIn("base death 2766 ≠ baseline 2700", r["notes"])


if __name__ == "__main__":
    unittest.main()
