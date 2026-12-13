"""tools/gate/verdict.py: the gate's pure comparison and report code, and gate.py's re-exports of it.

    python -I -m unittest discover -s tools/tests
"""

import hashlib
import importlib.util
import json
import sys
import tempfile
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
        for name in ("compare", "missing_evidence", "missing_expected", "validate_expect", "replay_result", "report_md",
                     "colab_result", "shot_frame", "FRAME", "SHOT"):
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
    def test_identical_ab_passes_with_reduced_coverage(self):
        r = verdict.colab_result(ab(), {"death": 2766})
        self.assertEqual((r["status"], r["first"], r["death"]), ("PASS", None, (2766, 2766)))
        self.assertEqual(r["coverage"], "reduced")
        self.assertIn("reduced coverage: Colab (Linux, null renderer) compares traces, death frames and exit codes only",
                      r["notes"])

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

    def test_expect_is_noted_not_checked_on_colab(self):
        r = verdict.colab_result(ab(), {"death": 2766, "expect": ["PLAY done"]})
        self.assertEqual(r["status"], "PASS")
        self.assertIn("expect not checked on Colab", r["notes"])


class ColabReportTest(unittest.TestCase):
    META = {"base": "b", "candidate": "c", "tier": "full", "runtime": "colab", "elapsed": "9 min",
            "colab_tool": {"name": "colab_build.py", "sha256": "0123456789abcdef" * 4, "bytes": 336424}}

    def test_colab_rows_say_reduced_and_the_footer_names_the_tool(self):
        rows = [{"game": "rubinite", "route": "beast-win", "frames": 16025, "first": None, "death": (2766, 2766),
                 **verdict.colab_result(ab(), {"death": 2766})},
                {"game": "t2d", "route": "level1", "frames": 3100, "status": "PASS", "first": None, "notes": [],
                 "death": (None, None)}]
        md = verdict.report_md(rows, self.META)
        self.assertIn("| rubinite | beast-win | 16025 | **PASS** (reduced) |", md)
        self.assertIn("| t2d | level1 | 3100 | **PASS** |  |", md)
        self.assertIn("2 pass, 0 diff, 0 fail (1 with reduced coverage: Colab compares traces, death frames and exit "
                      "codes only).", md)
        self.assertIn("Colab tool: colab_build.py sha256 0123456789abcdef (336424 bytes).", md)

    def test_a_local_gate_has_no_colab_footer(self):
        md = verdict.report_md([], {**self.META, "colab_tool": None})
        self.assertNotIn("Colab", md)
        self.assertIn("0 pass, 0 diff, 0 fail. Runtime", md)


class ChecksReportTest(unittest.TestCase):
    META = {"base": "b", "candidate": "c", "tier": "tooling", "runtime": "no game runs", "elapsed": "4 min"}

    def test_checks_table_failures_and_the_base(self):
        checks = [
            {"check": "vita", "game": "t2d", "status": "FAIL", "seconds": 212, "base": "PASS",
             "error": "error: castclass requires the runtime identity of 'X' | y"},
            {"check": "vita", "game": "rubinite", "status": "PASS", "cached": True, "summary": "277 C++ files, 369 MiB"},
            {"check": "tool tests", "game": "", "status": "FAIL", "seconds": 300, "base": "FAIL", "suites": [
                {"dir": "tools/tests", "status": "PASS", "ran": 10, "error": ""},
                {"dir": "tools/recovered/tests", "status": "FAIL", "ran": 206, "error": "2 failed: a (b)"}]},
        ]
        md = verdict.report_md([], {**self.META, "checks": checks})
        self.assertIn("No game runs.", md)
        self.assertNotIn("| Game | Route |", md)
        self.assertIn("| vita | t2d | **FAIL** | 212 s | `error: castclass requires the runtime identity of 'X' \\| y`; "
                      "base: PASS (the change brought it) |", md)
        self.assertIn("| vita | rubinite | **PASS** | cached | 277 C++ files, 369 MiB |", md)
        self.assertIn("| tool tests |  | **FAIL** | 300 s | `tools/recovered/tests`: 2 failed: a (b); "
                      "base: FAIL (not this change's) |", md)
        self.assertIn("0 pass, 0 diff, 0 fail; checks 1 pass, 2 fail.", md)

    def test_passing_tool_tests_count_the_tests(self):
        c = {"check": "tool tests", "status": "PASS", "suites": [{"dir": "a", "status": "PASS", "ran": 3},
                                                                  {"dir": "b", "status": "PASS", "ran": 4}]}
        self.assertEqual(verdict.check_notes(c), "7 tests in 2 folders")


class FirstErrorTest(unittest.TestCase):
    def test_the_named_tool_log_gives_the_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            tool_log = Path(tmp) / "dn2cpp.log"
            tool_log.write_text("Transpiling...\nerror: castclass requires the runtime identity of "
                                "'System.OrdinalCaseSensitiveComparer' (assembly 'mscorlib')\nmore\n", encoding="utf-8")
            text = f"$ python build.py\n> dotnet ...\nexit 1: dotnet.exe (log: {tool_log})\n"
            self.assertEqual(gate.first_error(text), "error: castclass requires the runtime identity of "
                             "'System.OrdinalCaseSensitiveComparer' (assembly 'mscorlib')")

    def test_without_a_tool_log_the_last_error_line(self):
        self.assertEqual(gate.first_error("$ python x\nok\nrefusing to read the game: changed\nbye\n"),
                         "refusing to read the game: changed")
        self.assertEqual(gate.first_error("one\ntwo\n"), "two")


# A stand-in for the Colab tool: records its command line and answers with the ab-report.json the gate reads.
FAKE_TOOL = """
import json, sys
from pathlib import Path
a = sys.argv[1:]
out = Path(a[a.index("--out") + 1])
out.mkdir(parents=True, exist_ok=True)
(out / "argv.json").write_text(json.dumps(a))
if "--no-report" not in " ".join(a):
    (out / "ab-report.json").write_text(json.dumps({
        "base": {"rc": 0}, "pr": {"rc": 0}, "traces_identical": False,
        "first_trace_diff": {"line": 2, "base": "RUB_TRACE f=40 a", "pr": "RUB_TRACE f=40 b"},
        "shot_results": [], "death_frame": {"base": 90, "pr": 95}}))
"""


class ColabToolTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.tool = self.dir / "colab_build.py"
        self.tool.write_text(FAKE_TOOL, encoding="utf-8")
        self.saved = gate.colab_tool
        gate.colab_tool = lambda: self.tool

    def tearDown(self):
        gate.colab_tool = self.saved
        self.tmp.cleanup()

    def test_identity_is_the_files_digest_and_size(self):
        ident = gate.colab_tool_identity()
        data = self.tool.read_bytes()
        self.assertEqual(ident, {"name": "colab_build.py", "sha256": hashlib.sha256(data).hexdigest(),
                                 "bytes": len(data)})
        self.tool.write_text(FAKE_TOOL + "# edited\n", encoding="utf-8")
        self.assertNotEqual(gate.colab_tool_identity()["sha256"], ident["sha256"])

    def test_no_tool_exits_naming_what_is_missing(self):
        self.tool.unlink()
        with self.assertRaises(SystemExit) as cm:
            gate.colab_tool_identity()
        msg = str(cm.exception)
        self.assertIn("no Colab tool (colab_build.py in the local config folder", msg)
        self.assertIn('docs/gate.md, "Colab"', msg)

    def job(self, **route):
        port = self.dir / "port"
        return {"out": self.dir / "g" / "r" / "colab", "port_wt": port, "radical": self.dir / "radical",
                "base_ref": "a" * 40, "cand_ref": "WORKTREE", "env": {"RADICAL_FIXED_DT": "50", "GAME_X": "1"},
                "staged": {"RUBINITE_FMOD_EVENTS": str(self.dir / "events.json")}, "traces": ["RUB_TRACE "],
                "linked": self.dir / "linked",
                "route": {"frames": 100, "input": "in.txt", "calls": "calls.txt", "death": 90, **route}}

    def test_contract_the_gate_passes_and_reads(self):
        j = self.job()
        r = gate.colab_route(j)
        a = json.loads((j["out"] / "argv.json").read_text())
        self.assertEqual(a[:2], ["run", str(j["port_wt"])])
        for flag, value in (("--radical", str(j["radical"])), ("--base-ref", "a" * 40), ("--pr-ref", "WORKTREE"),
                            ("--frames", "100"), ("--fixed-dt", "50"), ("--out", str(j["out"])),
                            ("--route", str(j["port_wt"] / "in.txt")), ("--calls", str(j["port_wt"] / "calls.txt")),
                            ("--trace-prefix", "RUB_TRACE "), ("--linked", str(j["linked"])),
                            ("--upload-env", f"RUBINITE_FMOD_EVENTS={self.dir / 'events.json'}")):
            self.assertEqual(a[a.index(flag) + 1], value, flag)
        self.assertIn("--ab", a)
        self.assertIn("--no-dxvk", a)
        envs = [a[i + 1] for i, x in enumerate(a) if x == "--env"]
        self.assertEqual(envs, ["GAME_X=1", "RADICAL_STATE_HASH=1"])
        self.assertEqual((r["status"], r["first"], r["death"], r["coverage"]), ("DIFF", 40, (90, 95), "reduced"))

    def test_no_report_is_a_reduced_fail(self):
        j = self.job()
        j["traces"] = ["--no-report"]  # the fake tool then writes no ab-report.json
        r = gate.colab_route(j)
        self.assertEqual((r["status"], r["coverage"]), ("FAIL", "reduced"))
        self.assertIn("colab exit 0, no ab-report.json", r["notes"])


def gpu_rows(values, top="P @Main Camera 100kpx 1.00ms"):
    return [{"frame": str(f), "est_ms": str(v), "top": top} for f, v in values]


class GpuCostTest(unittest.TestCase):
    def test_summary_finds_segments_and_spikes(self):
        vals = [(f, 5.0) for f in range(1000)]
        for f in range(200, 260):  # a 60-frame phase over budget, with a 10-frame dip inside it
            vals[f] = (f, 20.0 if not 220 <= f < 230 else 9.0)
        vals[500] = (500, 30.0)  # one frame: a spike, not a segment
        vals[230] = (230, 40.0)
        s = verdict.gpu_cost_summary(gpu_rows(vals), budget=14)
        self.assertEqual((s["frames"], s["p50"], s["max"], s["max_frame"]), (1000, 5.0, 40.0, 230))
        self.assertEqual(s["over"], 51)
        self.assertEqual(s["spikes"], 1)
        self.assertEqual([(g["first"], g["last"], g["over"], g["peak"], g["peak_frame"]) for g in s["segments"]],
                         [(200, 259, 50, 40.0, 230)])
        self.assertIsNone(verdict.gpu_cost_summary([]))

    def test_compare_warns_on_new_segments_and_growth(self):
        base = verdict.gpu_cost_summary(gpu_rows([(f, 20.0 if 100 <= f < 150 else 5.0) for f in range(1000)]), 14)
        same = verdict.gpu_cost_summary(gpu_rows([(f, 20.5 if 110 <= f < 160 else 5.0) for f in range(1000)]), 14)
        self.assertEqual(verdict.gpu_cost_compare(base, same), [])
        new = verdict.gpu_cost_summary(gpu_rows([(f, 20.0 if 100 <= f < 150 or 600 <= f < 640 else 5.0)
                                                 for f in range(1000)]), 14)
        self.assertEqual(verdict.gpu_cost_compare(base, new), ["new segment over 14 ms: f600-639 (peak 20.0 ms)"])
        worse = verdict.gpu_cost_summary(gpu_rows([(f, 25.0 if 100 <= f < 150 else 5.0) for f in range(1000)]), 14)
        self.assertEqual(verdict.gpu_cost_compare(base, worse), ["p99 20.0 → 25.0 ms", "max 20.0 → 25.0 ms"])
        self.assertEqual(verdict.gpu_cost_compare(None, worse), [])

    def test_report_section_is_a_warning_only(self):
        base = verdict.gpu_cost_summary(gpu_rows([(f, 5.0) for f in range(100)]), 14)
        cand = verdict.gpu_cost_summary(gpu_rows([(f, 20.0 if 40 <= f < 60 else 5.0) for f in range(100)],
                                                 top="Shader Graphs/Fire_BakedNoise#0 @Main Camera 4000kpx 30.00ms"), 14)
        rows = [{"game": "g", "route": "r", "frames": 100, "status": "PASS", "first": None, "notes": [],
                 "death": (None, None),
                 "gpu_cost": {"base": base, "cand": cand, "warnings": verdict.gpu_cost_compare(base, cand)}}]
        md = verdict.report_md(rows, {"base": "b", "candidate": "c", "tier": "full", "runtime": "x", "elapsed": "1 min"})
        self.assertIn("1 pass, 0 diff, 0 fail", md)
        self.assertIn("Estimated Vita GPU time", md)
        self.assertIn("| g | r | 5.0 | 5.0 → 20.0 | 5.0 → 20.0 (f40) | 20 | f40-59 (20.0) | "
                      "Shader Graphs/Fire_BakedNoise#0", md)
        self.assertIn("new segment over 14 ms: f40-59", md)

if __name__ == "__main__":
    unittest.main()
