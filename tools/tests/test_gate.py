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


def full(n=3, **kw):
    """A complete run of an n-frame route: a state record for frames 0..n-1 and its one requested shot."""
    return facts(**{"state": [(i, f"h{i}") for i in range(n)], "frames_done": n, "quit": False, **kw})


ROUTE = {"frames": 3, "shots": [100]}


class CompletenessTest(unittest.TestCase):
    """Missing evidence is a FAIL: a PASS says everything the route asks for was there on both sides and identical."""

    def assertFails(self, r, note):
        self.assertEqual(r["status"], "FAIL", r)
        self.assertIn(note, r["notes"])

    def test_complete_runs_pass(self):
        r = gate.compare(full(), full(), ROUTE)
        self.assertEqual((r["status"], r["notes"]), ("PASS", []))

    def test_fewer_state_records_than_frames_fails(self):
        self.assertFails(gate.compare(full(), full(state=[(0, "h0"), (1, "h1")]), ROUTE),
                         "candidate: state hash records for 2 of 3 frames (none from f=2)")
        self.assertFails(gate.compare(full(state=[(0, "h0"), (2, "h2")]), full(), ROUTE),
                         "base: state hash records for 2 of 3 frames (none from f=1)")

    def test_the_audits_counterexample_never_passes(self):
        # base [(1, aa), (2, bb)], candidate [(1, aa)], otherwise identical. With the route's frames known, the short
        # side is incomplete (FAIL); without them the frame sets still differ (DIFF), never PASS.
        b, c = facts(state=[(1, "aa"), (2, "bb")]), facts(state=[(1, "aa")])
        self.assertEqual(gate.compare(b, c, {"frames": 3})["status"], "FAIL")
        r = gate.compare(b, c, {})
        self.assertEqual((r["status"], r["first"]), ("DIFF", 2))

    def test_no_state_on_one_side_fails(self):
        self.assertFails(gate.compare(full(), full(state=[]), ROUTE),
                         "candidate: no state hash records (state.tsv missing or empty)")

    def test_no_state_on_either_side_fails(self):
        r = gate.compare(full(state=[]), full(state=[]), ROUTE)
        self.assertFails(r, "base: no state hash records (state.tsv missing or empty)")
        self.assertIn("candidate: no state hash records (state.tsv missing or empty)", r["notes"])

    def test_a_requested_shot_missing_on_both_sides_fails(self):
        r = gate.compare(full(shots={}), full(shots={}), ROUTE)
        self.assertFails(r, "base: no shot at 100")
        self.assertIn("candidate: no shot at 100", r["notes"])

    def test_a_requested_shot_missing_on_one_side_fails(self):
        self.assertFails(gate.compare(full(), full(shots={}), ROUTE), "candidate: no shot at 100")

    def test_unrequested_shots_are_not_required(self):
        own = {"menu.png": "m"}  # a shot_dirs PNG with no frame in its name
        r = gate.compare(full(shots=own), full(shots=own), {"frames": 3})
        self.assertEqual(r["status"], "PASS")

    def test_a_game_that_quits_needs_records_up_to_its_quit(self):
        quit_ = dict(state=[(0, "h0"), (1, "h1")], frames_done=2, quit=True)
        self.assertEqual(gate.compare(full(**quit_), full(**quit_), ROUTE)["status"], "PASS")
        self.assertFails(gate.compare(full(**quit_), full(**{**quit_, "state": [(0, "h0")]}), ROUTE),
                         "candidate: state hash records for 1 of 2 frames (none from f=1)")

    def test_a_run_that_stops_early_without_quitting_fails(self):
        # Frames completed short of the route with no Application.Quit (a window closed, a stuck suspend).
        stopped = full(state=[(0, "h0"), (1, "h1")], frames_done=2, quit=False)
        self.assertEqual(gate.compare(full(), stopped, ROUTE)["status"], "FAIL")

    def test_one_side_quitting_early_is_a_diff_from_where_it_stopped(self):
        r = gate.compare(full(), full(state=[(0, "h0"), (1, "h1")], frames_done=2, quit=True), ROUTE)
        self.assertEqual((r["status"], r["first"]), ("DIFF", 2))
        self.assertIn("state hash frames 3→2", r["notes"])

    def test_the_stale_death_baseline_stays_a_note(self):
        r = gate.compare(full(), full(), {**ROUTE, "death": 9})
        self.assertEqual(r["status"], "PASS")
        self.assertIn("base death 5 ≠ baseline 9", r["notes"])

    def test_a_failed_run_still_names_what_it_left_out(self):
        r = gate.compare(full(), full(rc=3, state=[(0, "h0")], shots={}), ROUTE)
        self.assertEqual(r["status"], "FAIL")
        self.assertIn("candidate exit 3", r["notes"])
        self.assertIn("candidate: no shot at 100", r["notes"])

    def test_replay_fails_when_a_run_is_incomplete(self):
        runs = {("g", "r", "run1"): full(), ("g", "r", "run2"): full(state=[(0, "h0")])}
        r = gate.replay_result(runs, "g", "r", ROUTE, 2)
        self.assertEqual(r["status"], "FAIL")
        self.assertTrue(any("state hash records for 1 of 3" in n for n in r["notes"]), r["notes"])

    def test_missing_evidence_lists_each_gap(self):
        self.assertEqual(gate.missing_evidence(full(), ROUTE), [])
        self.assertEqual(gate.missing_evidence(full(state=[], shots={}), {"frames": 3, "shots": [100, 200]}),
                         ["no state hash records (state.tsv missing or empty)", "no shot at 100, 200"])


class ExpectTest(unittest.TestCase):
    """A route's `expect` fails any run whose traces lack one of its substrings, even when both sides agree."""

    def test_both_sides_meeting_expect_pass(self):
        run = full(traces=["PLAY end 4-2", "PLAY done levels=34 frame=100"])
        r = gate.compare(run, run, {**ROUTE, "expect": ["PLAY done levels=34"]})
        self.assertEqual((r["status"], r["notes"]), ("PASS", []))

    def test_identical_runs_missing_expect_fail(self):
        stuck = full(traces=["PLAY end 4-1"])
        r = gate.compare(stuck, stuck, {**ROUTE, "expect": ["PLAY done levels=34"]})
        self.assertEqual(r["status"], "FAIL")
        self.assertIn("base lacks expected 'PLAY done levels=34'", r["notes"])
        self.assertIn("candidate lacks expected 'PLAY done levels=34'", r["notes"])

    def test_only_candidate_missing_expect_names_candidate(self):
        done = full(traces=["PLAY done levels=34"])
        stuck = full(traces=["PLAY end 4-1"])
        r = gate.compare(done, stuck, {**ROUTE, "expect": ["PLAY done levels=34"]})
        self.assertEqual(r["status"], "FAIL")
        self.assertFalse(any(n.startswith("base lacks") for n in r["notes"]))
        self.assertIn("candidate lacks expected 'PLAY done levels=34'", r["notes"])

    def test_replay_fails_when_all_or_one_run_misses_expect(self):
        done = full(traces=["PLAY done levels=34"])
        stuck = full(traces=["PLAY end 4-1"])
        route = {**ROUTE, "expect": ["PLAY done levels=34"]}
        r = gate.replay_result({("g", "r", "run1"): stuck, ("g", "r", "run2"): stuck}, "g", "r", route, 2)
        self.assertEqual(r["status"], "FAIL")
        self.assertIn("run1 lacks expected 'PLAY done levels=34'", r["notes"])
        self.assertIn("run2: run2 lacks expected 'PLAY done levels=34'", r["notes"])
        r2 = gate.replay_result({("g", "r", "run1"): done, ("g", "r", "run2"): stuck}, "g", "r", route, 2)
        self.assertEqual(r2["status"], "FAIL")
        self.assertFalse(any(n.startswith("run1 lacks") for n in r2["notes"]))
        self.assertTrue(any(n.startswith("run2:") and "run2 lacks expected" in n for n in r2["notes"]), r2["notes"])

    def test_only_base_missing_expect_names_base_and_preserves_first_diff(self):
        stuck = full(traces=["PLAY f=10 end 4-1"])
        done = full(traces=["PLAY f=10 end 4-1", "PLAY f=25 done levels=34"])
        r = gate.compare(stuck, done, {**ROUTE, "expect": ["done levels=34"]})
        self.assertEqual(r["status"], "FAIL")
        self.assertEqual(r["first"], 25)
        self.assertIn("base lacks expected 'done levels=34'", r["notes"])
        self.assertFalse(any(n.startswith("candidate lacks") for n in r["notes"]))

    def test_compare_cache_entry_strips_expect(self):
        stuck = full(traces=["PLAY end 4-1"])
        route = {**ROUTE, "expect": ["PLAY done levels=34"]}
        self.assertEqual(gate.compare_cache_entry(stuck, stuck, route)["status"], "PASS")
        other = full(traces=["PLAY end 4-2"])
        self.assertEqual(gate.compare_cache_entry(stuck, other, route)["status"], "DIFF")

    def test_invalid_expect_shapes_rejected(self):
        run = full(traces=["PLAY end Level 4-1 forced"])
        for bad in ("PLAY done", [""], ["ok", ""], [123], {"a": "b"}):
            with self.assertRaises(ValueError):
                gate.missing_expected(run, {"expect": bad})
        self.assertEqual(gate.missing_expected(run, {"expect": None}), [])
        self.assertEqual(gate.missing_expected(run, {"expect": []}), [])

    def test_load_registry_validates_expect(self):
        base_game = {"port": "p", "traces": ["PLAY "], "routes": {"r": {"tier": "fast", "frames": 10}}}
        for bad in ("PLAY done", [""], [123]):
            cfg = {"gate": {"games": {"m": {**base_game, "routes": {"r": {"tier": "fast", "frames": 10, "expect": bad}}}}}}
            with self.assertRaises(SystemExit):
                gate.load_registry(cfg)
        no_traces = {"gate": {"games": {"m": {"port": "p", "traces": [],
                                              "routes": {"r": {"tier": "fast", "frames": 10, "expect": ["PLAY done"]}}}}}}
        with self.assertRaises(SystemExit):
            gate.load_registry(no_traces)
        valid = {"gate": {"games": {"m": {**base_game, "routes": {"r": {"tier": "fast", "frames": 10,
                                                                        "expect": ["PLAY done"]}}}}}}
        reg = gate.load_registry(valid)
        self.assertEqual(reg["m"]["routes"]["r"]["expect"], ["PLAY done"])

    def test_missing_expected_lists_each_absent_substring(self):
        run = full(traces=["PLAY step1"])
        self.assertEqual(gate.missing_expected(run, {"expect": ["step1", "step2", "done"]}), ["step2", "done"])
        self.assertEqual(gate.missing_expected(run, {}), [])


class ReportTest(unittest.TestCase):
    def test_a_first_diff_at_frame_0_is_shown(self):
        md = gate.report_md([{"game": "g", "route": "r", "frames": 9, "status": "DIFF", "first": 0, "notes": [],
                              "death": (None, None)}], {"base": "b", "candidate": "c", "tier": "fast", "runtime": "x",
                                                        "elapsed": "1 min"})
        self.assertIn("| **DIFF** | 0 |", md)

    def test_pipes_in_route_notes_are_escaped(self):
        md = gate.report_md([{"game": "g", "route": "r", "frames": 9, "status": "FAIL", "first": None,
                              "notes": ["base lacks expected 'a|b'"], "death": (None, None)}],
                            {"base": "b", "candidate": "c", "tier": "fast", "runtime": "x", "elapsed": "1 min"})
        self.assertIn("base lacks expected 'a\\|b'", md)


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
            self.assertEqual((f["frames_done"], f["quit"]), (None, False))  # no icall report

    def test_reads_frames_completed_and_quit_from_the_icall_report(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d)
            (out / "work" / "run").mkdir(parents=True)
            rep = out / "work" / "run" / "icall-report.txt"
            head = "Radical icall report\n\nEngine icalls bound: 9 (implemented 9, stubbed 0)\nFrames completed: 5434\n"
            rep.write_text(head + "Application.Quit(0) was called\n  in [frame 5433 Update]\n", encoding="utf-8")
            f = gate.collect(out, {"traces": [], "route": {}})
            self.assertEqual((f["frames_done"], f["quit"]), (5434, True))
            rep.write_text(head + "\nTest probes (--probe)\n", encoding="utf-8")
            f = gate.collect(out, {"traces": [], "route": {}})
            self.assertEqual((f["frames_done"], f["quit"]), (5434, False))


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
                self.assertTrue(set(r["tier"].split()) <= {"smoke", "fast", "full"}, name)
                self.assertTrue(r["tier"].split(), name)

    def test_local_entries_merge_over_the_tracked_ones(self):
        reg = gate.load_registry({"gate": {"games": {"private": {"port": "p", "routes": {}}}}})
        self.assertIn("private", reg)
        self.assertIn("rubinite", reg)


if __name__ == "__main__":
    unittest.main()
