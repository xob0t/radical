"""tools/gate/gate.py's comparison of two runs and its registry.

    python -I -m unittest discover -s tools/tests
"""

import importlib.util
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
_spec = importlib.util.spec_from_file_location("gate", Path(__file__).resolve().parents[1] / "gate" / "gate.py")
gate = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(gate)


def facts(**kw):
    f = {"rc": 0, "exceptions": 2, "log_lines": 100, "traces": ["RUB_TRACE f=2 a", "RUB_TRACE f=5 b dead=True"],
         "death": 5, "state": [(1, "aa"), (2, "bb")], "shots": {"shot-100-backbuffer.png": "x"}}
    f.update(kw)
    return f


class CompareTest(unittest.TestCase):
    def test_identical_runs_pass(self):
        r = gate.compare(facts(), facts(), {"shots": [100], "death": 5})
        self.assertEqual(r["status"], "PASS")
        self.assertIsNone(r["first"])
        self.assertEqual(r["notes"], [])

    def test_first_frame_is_the_earliest_difference(self):
        cand = facts(traces=["RUB_TRACE f=2 a", "RUB_TRACE f=5 c"], death=None, state=[(1, "aa"), (2, "cc")],
                     shots={"shot-100-backbuffer.png": "y"})
        r = gate.compare(facts(), cand, {"shots": [100]})
        self.assertEqual(r["status"], "DIFF")
        self.assertEqual(r["first"], 2)  # the state hash parts at f=2, before the trace (f=5) and the shot (100)
        self.assertIn("death frame 5→None", r["notes"])

    def test_a_failed_run_fails(self):
        r = gate.compare(facts(), facts(rc=3), {})
        self.assertEqual(r["status"], "FAIL")
        self.assertIn("candidate exit 3", r["notes"])

    def test_exception_count_change_is_a_diff(self):
        r = gate.compare(facts(), facts(exceptions=3), {})
        self.assertEqual(r["status"], "DIFF")

    def test_stale_baseline_is_noted(self):
        r = gate.compare(facts(), facts(), {"death": 9})
        self.assertEqual(r["status"], "PASS")
        self.assertIn("base death 5 ≠ baseline 9", r["notes"])


class ReportTest(unittest.TestCase):
    def test_a_first_diff_at_frame_0_is_shown(self):
        md = gate.report_md([{"game": "g", "route": "r", "frames": 9, "status": "DIFF", "first": 0, "notes": [],
                              "death": (None, None)}], {"base": "b", "candidate": "c", "tier": "fast", "runtime": "x",
                                                        "elapsed": "1 min"})
        self.assertIn("| **DIFF** | 0 |", md)


class CollectTest(unittest.TestCase):
    def test_reads_log_state_and_shots(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d)
            (out / "work" / "run").mkdir(parents=True)
            (out / "work" / "render").mkdir()
            (out / "work" / "run" / "radical.log").write_text(
                "I Debug    RUB_TRACE f=2 boss hp=3\nE managed  exception in X.Start: System.NullReferenceException\n"
                "I Debug    RUB_TRACE f=5 boss dead=True\nI Debug    other\n", encoding="utf-8")
            (out / "work" / "state.tsv").write_text("STATE f=1 h=00ff n=10\nSTATE f=2 h=0a0b n=11\n", encoding="utf-8")
            (out / "work" / "render" / "shot-100-backbuffer.png").write_bytes(b"png")
            f = gate.collect(out, {"traces": ["RUB_TRACE "], "death_prefix": "RUB_TRACE", "route": {}})
            self.assertEqual(f["exceptions"], 1)
            self.assertEqual(f["death"], 5)
            self.assertEqual(f["traces"][0], "RUB_TRACE f=2 boss hp=3")
            self.assertEqual(f["state"], [(1, "00ff"), (2, "0a0b")])
            self.assertEqual(list(f["shots"]), ["shot-100-backbuffer.png"])


class StageTest(unittest.TestCase):
    def test_copies_files_and_folders_and_skips_optional_ones(self):
        with tempfile.TemporaryDirectory() as d:
            pwt, dest = Path(d) / "port", Path(d) / "cache"
            (pwt / "work" / "fmod").mkdir(parents=True)
            (pwt / "work" / "fmod" / "events.json").write_text("{}", encoding="utf-8")
            (pwt / "work" / "skins").mkdir()
            (pwt / "work" / "skins" / "a.bin").write_bytes(b"x")
            gate.Builder.stage([{"env": "EVENTS", "path": "work/fmod/events.json"},
                                {"env": "SKINS", "path": "work/skins"},
                                {"env": "VIDEO", "path": "work/video", "optional": True}], pwt, dest)
            self.assertEqual((dest / "staged" / "EVENTS").read_text(encoding="utf-8"), "{}")
            self.assertTrue((dest / "staged" / "SKINS" / "a.bin").is_file())
            self.assertFalse((dest / "staged" / "VIDEO").exists())
            with self.assertRaises(SystemExit):
                gate.Builder.stage([{"env": "X", "path": "work/missing"}], pwt, dest)


class RegistryTest(unittest.TestCase):
    def test_every_route_has_frames_and_a_tier(self):
        reg = json.loads((Path(gate.HERE) / "games.json").read_text(encoding="utf-8"))["games"]
        for g, e in reg.items():
            self.assertIn(e["runtime"]["kind"], ("dn2cpp", "prebuilt"), g)
            for name, r in e["routes"].items():
                self.assertGreater(r["frames"], 0, name)
                self.assertTrue(set(r["tier"].split()) <= {"fast", "full"}, name)
                self.assertTrue(r["tier"].split(), name)

    def test_local_entries_merge_over_the_tracked_ones(self):
        reg = gate.load_registry({"gate": {"games": {"private": {"port": "p", "routes": {}}}}})
        self.assertIn("private", reg)
        self.assertIn("rubinite", reg)


if __name__ == "__main__":
    unittest.main()
