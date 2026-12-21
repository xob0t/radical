"""Shared execution, candidate publication, and integration checkpoints."""
import concurrent.futures as cf
import io
import json
import runpy
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from contextlib import redirect_stderr
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "gate"))
import batch
import gate


class InputKeyTest(unittest.TestCase):
    def test_tool_and_gameassembly_dependencies(self):
        # Use real Git trees so the test covers nested inputs, absent files and directory object IDs.
        shaders = runpy.run_path(str(gate.REPO / "tools/recovered/precompile_shaders.py"))["SHADER_SOURCE_FILES"]
        tools_only = ("tools/tests/test_gate.py", "runtime/assets/assets.cpp", "CMakeLists.txt",
                      "hosts/vita/game.cmake", "hosts/vita/vita.cmake", "hosts/vita/relpack.cmake", *shaders)
        both = ("tools/recovered/build.py", "runtime/dn2cpp/dn2cpp_vita.cmake", "runtime/core/mutex.h",
                "runtime/core/thread_sema.h", "runtime/core/cond_var.h")
        unrelated = ("docs/gate.md", "runtime/player/player.cpp", "runtime/core/log.h", "hosts/pc/main.cpp")
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            gate.git(repo, "init")

            def keys():
                gate.git(repo, "add", "-A")
                tree = gate.git(repo, "write-tree")
                return (gate.subtree_key(repo, tree, gate.TOOL_TEST_INPUTS),
                        gate.subtree_key(repo, tree, gate.GA_INPUTS))

            for name in (*tools_only, *both, *unrelated):
                path = repo / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"original")
            before = keys()
            for name in (*tools_only, *both, *unrelated):
                with self.subTest(name=name):
                    (repo / name).write_bytes(b"changed")
                    after = keys()
                    self.assertEqual(before[0] != after[0], name not in unrelated)
                    self.assertEqual(before[1] != after[1], name in both)
                    before = after


class BuilderTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        repo = root / "repo"
        (repo / "tools/tests").mkdir(parents=True)
        # A real Ninja build with no compiler. Its output records the configured build type.
        (repo / "CMakeLists.txt").write_text(
            'cmake_minimum_required(VERSION 3.20)\nproject(fixture NONE)\nadd_custom_target(radical)\n'
            'file(WRITE "${CMAKE_BINARY_DIR}/' + gate.EXE + '" "${CMAKE_BUILD_TYPE}")\n')
        (repo / "tools/tests/test_host.py").write_text(
            'import unittest\nfrom pathlib import Path\nclass Test(unittest.TestCase):\n'
            f'    def test_clean(self): self.assertFalse(Path("build/{gate.EXE}").exists())\n')
        gate.git(repo, "init")
        gate.git(repo, "add", "-A")
        gate.git(repo, "-c", "user.name=Gate", "-c", "user.email=gate@example.invalid",
                 "-c", "commit.gpgsign=false", "commit", "-m", "fixture")
        self.commit = gate.git(repo, "rev-parse", "HEAD")
        checkout = patch.object(gate, "REPO", repo)
        checkout.start()
        self.addCleanup(checkout.stop)
        cfg = {"gate": {"cache": str(root / "cache"), "worktrees": str(root / "wt")}}
        self.b = gate.Builder(cfg, SimpleNamespace(build_type="Debug", build_jobs=1), {}, repo)
        self.addCleanup(self.b.leases.release)
        self.b.build_log = root / "build.log"

    @unittest.skipUnless(shutil.which("cmake") and shutil.which("ninja"), "needs CMake and Ninja")
    def test_build_type_switch_and_legacy_cache(self):
        b = self.b
        debug = b.exe(self.commit)
        self.assertEqual(debug.read_text(), "Debug")
        b.args.build_type = "Release"
        release = b.exe(self.commit)
        self.assertEqual(release.read_text(), "Release")
        self.assertEqual(debug.read_text(), "Debug")
        old = gate.subtree_key(gate.REPO, self.commit, gate.EXE_INPUTS, "exe", "Release", b.toolchain())
        self.assertNotEqual(release.parent.name, old[:16])
        (b.src / "build/CMakeCache.txt").unlink()
        self.assertEqual(b.exe(self.commit), release)  # immutable entry needs no build tree
        b.args.build_type = "MinSizeRel"
        self.assertEqual(b.exe(self.commit).read_text(), "MinSizeRel")

    @unittest.skipUnless(shutil.which("cmake") and shutil.which("ninja"), "needs CMake and Ninja")
    def test_mismatched_build_is_never_published(self):
        with patch.object(gate, "configured_build_type", return_value="Release"):
            with self.assertRaisesRegex(SystemExit, "refusing to cache"):
                self.b.exe(self.commit)
        self.assertFalse(list((self.b.cache / "radical").glob(f"*/{gate.EXE}")))

    def test_cached_tool_suite_cannot_pick_up_a_previous_host(self):
        b = self.b
        gate.ensure_worktree(gate.REPO, b.src, self.commit)
        (b.src / "build").mkdir(parents=True)
        (b.src / "build" / gate.EXE).write_bytes(b"stale")
        with patch.object(gate, "dn2cpp_pin", return_value="pin"), patch.object(b, "dn2cpp", return_value="unused"):
            result = b.tool_tests(self.commit, b.build_log.parent)
            self.assertEqual(result["status"], "PASS", result)
            self.assertEqual(result["suites"][0]["ran"], 1)
            self.assertTrue(b.tool_tests(self.commit, b.build_log.parent)["cached"])


class QueueTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.cache = gate.RunCache(self.root / "runs", {"gate": {"base_cache": {"verify": 0}}})
        self.started = time.time()

    def job(self, side="candidate", key="abc", same=False):
        return {"side": side, "game": "test", "name": "level", "cache_fields": {"exe": key},
                "cache_key": key, "same_key": same, "out": self.root / (side + key), "route": {"frames": 1}}

    def execute(self, job, **kw):
        return gate.queued_run(job, self.cache, 1, self.started, "stamp", "commit", **kw)

    @staticmethod
    def fresh(job):
        return {"rc": 0, "log_lines": 1, "state": [(0, "hash")], "shots": {}}

    def test_candidate_becomes_next_base_only_for_its_key(self):
        with patch.object(gate, "run_route", side_effect=self.fresh) as run:
            observed = self.execute(self.job())
            base = self.job("base")
            self.assertEqual(self.execute(base), observed)
            self.assertEqual(base["restored"]["side"], "candidate")
            self.assertEqual(base["restored"]["commit"], "commit")
            self.assertTrue((base["out"] / "cached.json").exists())
            self.execute(self.job("base", "different"))
            self.assertEqual(run.call_count, 2)

    def test_identical_sides_cannot_compare_a_sample_to_itself(self):
        with patch.object(gate, "run_route", side_effect=self.fresh) as run:
            self.execute(self.job(same=True))  # candidate wins the race
            self.assertIsNone(self.cache.lookup("test", "abc"))
            self.execute(self.job("base"))
            self.execute(self.job(same=True))
            self.assertEqual(run.call_count, 3)

    def test_verification_replay_and_prior_candidate_are_fresh(self):
        with patch.object(gate, "run_route", side_effect=self.fresh) as run:
            self.execute(self.job())
            self.execute(self.job("base"), force=True)
            self.execute(self.job("candidate"), force=True)
            self.execute(self.job("run1"))
            self.started = time.time() + 1
            self.execute(self.job())
            self.assertEqual(run.call_count, 5)

    def test_incomplete_or_failed_samples_do_not_seed(self):
        for missing in ({"state": []}, {"log_lines": 0}, {"rc": 1}):
            with patch.object(gate, "run_route", return_value={**self.fresh(None), **missing}):
                self.execute(self.job())
            self.assertIsNone(self.cache.lookup("test", "abc"))

    def test_concurrent_miss_runs_once_and_restores_the_waiter(self):
        first, second = self.job(), self.job()
        second["out"] = self.root / "waiter"
        with patch.object(gate, "run_route", side_effect=self.fresh) as run, cf.ThreadPoolExecutor(2) as pool:
            a, b = list(pool.map(self.execute, [first, second]))
            self.assertEqual(a, b)
            self.assertEqual(run.call_count, 1)
            self.assertEqual(sum("restored" in j for j in (first, second)), 1)

    def test_slots_limit_different_keys_and_release_on_exception(self):
        entered = threading.Event()
        with self.assertRaises(RuntimeError):
            with gate.run_slot(self.root, 1, "crash"):
                raise RuntimeError()

        def other():
            with gate.run_slot(self.root, 1, "two"):
                entered.set()

        with cf.ThreadPoolExecutor(1) as pool:
            with gate.run_slot(self.root, 1, "one"):
                future = pool.submit(other)
                self.assertFalse(entered.wait(.2))
            future.result(timeout=3)
            self.assertTrue(entered.is_set())


class BatchTest(unittest.TestCase):
    def test_changed_routes_bisect_separately_and_only_after_confirmation(self):
        changed = {("a", "level"): 2, ("b", "level"): 6}
        calls = []

        def check(commit, selected, fresh=False):
            calls.append((commit, selected, fresh))
            return {k for k in selected if k in changed and commit >= changed[k]}

        routes = set(changed) | {("a", "other")}
        self.assertEqual(batch.integrate(list(range(9)), routes, check), {"a/level": 2, "b/level": 6})
        self.assertEqual(calls[:3], [(8, routes, False), (8, set(changed), True), (4, set(changed), False)])
        self.assertTrue(all(("a", "other") not in keys for _, keys, _ in calls[1:]))

    def test_no_bisection_on_pass_or_unstable_diff(self):
        routes = {("a", "r")}
        self.assertEqual(batch.integrate([1, 2], routes, lambda c, r: set()), {})
        with self.assertRaises(ValueError):
            batch.integrate([1, 2], routes, lambda c, r, fresh=False: set() if fresh else r)

    def test_fail_closed_on_missing_duplicate_failed_or_reduced_rows(self):
        row = {"game": "g", "route": "r", "status": "PASS"}
        for rows in ([], [row, row], [dict(row, status="FAIL")], [dict(row, coverage="reduced")]):
            with self.assertRaises(ValueError):
                batch.differences({"rows": rows, "meta": {}}, {("g", "r")})
        with self.assertRaises(ValueError):
            batch.differences({"rows": [row], "meta": {"mismatches": ["bad"]}}, {("g", "r")})
        with self.assertRaisesRegex(ValueError, "failed checks: vita t2d"):
            batch.differences({"rows": [row], "meta": {"checks": [
                {"check": "vita", "game": "t2d", "status": "FAIL"},
                {"check": "tool tests", "game": "", "status": "PASS"}]}}, {("g", "r")})
        self.assertEqual(batch.differences({"rows": [row], "meta": {"checks": [
            {"check": "vita", "game": "t2d", "status": "PASS"}]}}, {("g", "r")}), set())

    def test_only_confirmed_observed_sha_can_be_accepted(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(gate, "main_checkout", return_value=Path(tmp)), \
                patch.object(gate, "git", return_value="newer"):
            path = Path(tmp) / "work/gate-batch/state.json"
            path.parent.mkdir(parents=True)
            batch.save(path, {"verified": "old", "blocked": "changed", "edges": {"a/r": "changed"}})
            with gate.FileLock(path.parent / "batch.lock", "integration batch"):
                self.assertEqual(batch.main(["--status"]), 1)
                self.assertEqual(batch.main([]), 2)
            self.assertEqual(batch.main(["--accept", "changed"]), 0)
            self.assertEqual(json.loads(path.read_text())["verified"], "changed")

    def test_checkpoint_stays_blocked_until_review_or_fix(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(gate, "main_checkout", return_value=Path(tmp)), \
                patch.object(gate, "load_registry", return_value={}), patch.object(gate, "git") as git, \
                patch.object(batch, "run_batch") as run:
            git.side_effect = lambda repo, cmd, arg, *rest: ("b\na" if cmd == "rev-list" else
                                                           "a" if arg.startswith("a^") else "b")
            path = Path(tmp) / "work/gate-batch/state.json"
            self.assertEqual(batch.main(["--init", "a"]), 0)
            run.return_value = {"g/r": "b"}
            self.assertEqual(batch.main([]), 1)
            self.assertEqual(batch.main([]), 1)
            self.assertEqual(run.call_count, 1)
            self.assertEqual(json.loads(path.read_text())["verified"], "a")
            with self.assertRaises(SystemExit):
                batch.main(["--accept", "a"])
            run.side_effect = ValueError("incomplete")
            self.assertEqual(batch.main(["--retry"]), 1)
            with self.assertRaises(SystemExit):
                batch.main(["--accept", "b"])
            run.side_effect = None
            run.return_value = {}
            self.assertEqual(batch.main(["--retry"]), 0)
            self.assertEqual(json.loads(path.read_text())["verified"], "b")

    def test_private_game_fallback_keeps_the_complete_fast_route(self):
        routes = {"long": {"frames": 20, "tier": "fast"}, "short": {"frames": 5, "tier": "fast"},
                  "other": {"frames": 1, "tier": "full"}}
        reg = gate.load_registry({"gate": {"games": {"private": {"routes": routes}}}})
        self.assertEqual([n for n, r in reg["private"]["routes"].items() if "smoke" in r["tier"]], ["short"])
        self.assertEqual(routes["short"]["tier"], "fast")


class BatchPortRefTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.port = self.root / "port"
        self.port.mkdir()
        for args in (("init",), ("config", "user.name", "Gate Test"),
                     ("config", "user.email", "gate@example.invalid"),
                     ("-c", "commit.gpgsign=false", "commit", "--allow-empty", "-m", "old"),
                     ("-c", "tag.gpgsign=false", "tag", "-a", "legacy", "-m", "pre-bump"),
                     ("-c", "commit.gpgsign=false", "commit", "--allow-empty", "-m", "new")):
            subprocess.run(["git", *args], cwd=self.port, check=True, capture_output=True)
        self.old = gate.git(self.port, "rev-parse", "legacy^{commit}")
        self.head = gate.git(self.port, "rev-parse", "HEAD")
        self.registry = {"g": {"port_ref": "HEAD"}, "other": {}}
        self.path = self.root / "work/gate-batch/state.json"
        self.path.parent.mkdir(parents=True)
        self.initial = {"verified": "base", "blocked": "tip", "error": "bad game pack"}
        batch.save(self.path, self.initial)
        real_git = gate.git

        def git(repo, *args):
            if repo == self.port:
                return real_git(repo, *args)
            return "tip\nbase" if args[0] == "rev-list" else "tip"

        for mocked in (patch.object(gate, "main_checkout", return_value=self.root),
                       patch.object(gate.local_config, "load", return_value={}),
                       patch.object(gate, "load_registry", return_value=self.registry),
                       patch.object(gate, "port_checkout", return_value=self.port),
                       patch.object(gate, "git", side_effect=git)):
            mocked.start()
            self.addCleanup(mocked.stop)
        run = patch.object(batch, "run_batch", return_value={})
        self.run = run.start()
        self.addCleanup(run.stop)

    def result(self):
        state = json.loads(self.path.read_text())
        result = json.loads((Path(state["reports"]) / "result.json").read_text())
        self.assertEqual(state, result)
        return result

    def test_override_resolves_tag_and_records_shas_on_verified_and_blocked_results(self):
        for edges in ({}, {"g/level": "tip"}):
            with self.subTest(edges=edges):
                batch.save(self.path, self.initial)
                self.run.return_value = edges
                self.assertEqual(batch.main(["--retry", "--port-ref", "g=legacy"]), int(bool(edges)))
                ports = {"g": self.old, "other": self.head}
                self.assertEqual(self.run.call_args.args[3], ports)
                result = self.result()
                self.assertEqual(result["ports"], ports)
                self.assertEqual(result["verified"], "base" if edges else "tip")
                self.assertEqual(gate.git(self.port, "rev-parse", "HEAD"), self.head)

    def test_repeatable_overrides_use_last_ref_for_each_game(self):
        self.assertEqual(batch.main(["--retry", "--port-ref", "g=HEAD", "--port-ref", "g=legacy",
                                     "--port-ref", "other=legacy"]), 0)
        self.assertEqual(self.result()["ports"], {"g": self.old, "other": self.old})

    def assert_invalid(self, args, message):
        stderr = io.StringIO()
        with redirect_stderr(stderr), self.assertRaises(SystemExit) as exc:
            batch.main(args)
        self.assertEqual(exc.exception.code, 2)
        self.assertIn(message, stderr.getvalue())
        self.run.assert_not_called()
        self.assertEqual(json.loads(self.path.read_text()), self.initial)
        self.assertEqual(list(self.path.parent.iterdir()), [self.path])

    def test_malformed_and_unknown_game_fail_before_writing_state(self):
        for value in ("g", "=HEAD", "g=", ""):
            with self.subTest(value=value):
                self.assert_invalid(["--retry", "--port-ref", value], "expected GAME=REF")
        self.assert_invalid(["--retry", "--port-ref", "missing=HEAD"], "unknown game missing")

    def test_override_requires_retry_and_rejects_non_running_actions(self):
        for action in ([], ["--status"], ["--init", "base"], ["--accept", "tip"]):
            with self.subTest(action=action):
                self.assert_invalid([*action, "--port-ref", "g=legacy"], "--port-ref requires --retry")

    def test_unknown_ref_blocks_without_running_or_advancing_verified(self):
        self.assertEqual(batch.main(["--retry", "--port-ref", "g=does-not-exist"]), 1)
        self.run.assert_not_called()
        result = self.result()
        self.assertEqual(result["verified"], "base")
        self.assertEqual(result["blocked"], "tip")
        self.assertIn("does-not-exist^{commit}", result["error"])


if __name__ == "__main__":
    unittest.main()
