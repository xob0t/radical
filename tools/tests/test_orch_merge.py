"""Tests for tools/orch/merge.py using real local git repos and a mocked `gh` client (no GitHub access).

    python -I -m unittest discover -s tools/tests
"""

import datetime as dt
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True
_spec = importlib.util.spec_from_file_location(
    "orch_merge", Path(__file__).resolve().parents[1] / "orch" / "merge.py"
)
merge = importlib.util.module_from_spec(_spec)
sys.modules["orch_merge"] = merge
_spec.loader.exec_module(merge)


def _git(cwd: Path, *args: str) -> str:
    res = subprocess.run(
        ["git", "-C", str(cwd), *args],
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=True,
    )
    return res.stdout.strip()


def _commit_file(repo: Path, rel: str, content: str, msg: str) -> str:
    p = repo / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(content, encoding="utf-8", newline="\n")
    _git(repo, "add", rel)
    _git(repo, "-c", "user.name=tester", "-c", "user.email=t@test.local", "commit", "-m", msg)
    return _git(repo, "rev-parse", "HEAD")


def _orch_refs(repo: Path) -> list[str]:
    out = _git(repo, "for-each-ref", "--format=%(refname)", "refs/orch/")
    return [line for line in out.splitlines() if line.strip()]


def _pid_alive(pid: int) -> bool:
    if os.name == "nt":
        res = subprocess.run(
            ["tasklist", "/FI", f"PID eq {pid}", "/FO", "CSV", "/NH"],
            capture_output=True,
            text=True,
            check=False,
        )
        return f'"{pid}"' in res.stdout
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


class FakeGhRepo:
    """In-memory GitHub PR simulator backed by a real local bare git repo."""

    def __init__(self, bare: Path, author_clone: Path) -> None:
        self.bare = bare
        self.author_clone = author_clone
        self.prs: dict[int, dict] = {}
        self.merge_calls: list[dict] = []
        self.freeze_parent_heads: set[int] = set()

    def add_pr(
        self,
        number: int,
        *,
        branch: str,
        base: str,
        head_sha: str,
        title: str = "",
        state: str = "OPEN",
        draft: bool = False,
        mergeable: str = "MERGEABLE",
        created_at: str = "2026-12-06T08:00:00Z",
    ) -> None:
        # Mirror GitHub's refs/pull/<n>/head ref in the bare remote.
        _git(self.bare, "update-ref", f"refs/pull/{number}/head", head_sha)
        self.prs[number] = {
            "number": number,
            "title": title or f"PR {number}",
            "state": state,
            "isDraft": draft,
            "headRefName": branch,
            "headRefOid": head_sha,
            "baseRefName": base,
            "mergeable": mergeable,
            "mergeStateStatus": "CLEAN",
            "createdAt": created_at,
            "updatedAt": created_at,
            "reviewDecision": None,
        }

    def client(self) -> merge.GhClient:
        gh = merge.GhClient(runner=self._fake_gh_runner, gh_bin="fake-gh")
        return gh

    def _fake_gh_runner(self, argv, **_kwargs) -> merge.CmdResult:
        # Expect: fake-gh pr <view|list|merge> ...
        cmd = list(argv)
        if len(cmd) < 3 or cmd[1] != "pr":
            return merge.CmdResult(1, "", f"unexpected gh command: {cmd}")
        sub = cmd[2]
        if sub == "view":
            pr_num = int(cmd[3])
            if pr_num not in self.prs:
                return merge.CmdResult(1, "", f"PR #{pr_num} not found")
            return merge.CmdResult(0, json.dumps(self.prs[pr_num]), "")
        if sub == "list":
            open_prs = [p for p in self.prs.values() if p["state"] == "OPEN"]
            return merge.CmdResult(0, json.dumps(open_prs), "")
        if sub == "merge":
            pr_num = int(cmd[3])
            pr = self.prs[pr_num]
            method = "squash" if "--squash" in cmd else ("merge" if "--merge" in cmd else "rebase")
            match_idx = cmd.index("--match-head-commit") + 1
            matched_sha = cmd[match_idx]
            if matched_sha.lower() != pr["headRefOid"].lower():
                return merge.CmdResult(1, "", f"head commit mismatch: {matched_sha} != {pr['headRefOid']}")
            self.merge_calls.append({"pr": pr_num, "method": method, "matched_sha": matched_sha})
            self._simulate_merge_on_bare(pr_num, method)
            return merge.CmdResult(0, f"Merged PR #{pr_num}\n", "")
        return merge.CmdResult(1, "", f"unsupported gh pr subcommand: {sub}")

    def _simulate_merge_on_bare(self, pr_num: int, method: str) -> None:
        pr = self.prs[pr_num]
        base_branch = pr["baseRefName"]
        head_sha = pr["headRefOid"]
        _git(self.author_clone, "fetch", "origin")
        _git(self.author_clone, "checkout", "-B", base_branch, f"origin/{base_branch}")
        if method == "squash":
            _git(self.author_clone, "merge", "--squash", head_sha)
            _git(
                self.author_clone,
                "-c",
                "user.name=gh-bot",
                "-c",
                "user.email=bot@test.local",
                "commit",
                "-m",
                f"{pr['title']} (#{pr_num})",
            )
        else:
            _git(
                self.author_clone,
                "-c",
                "user.name=gh-bot",
                "-c",
                "user.email=bot@test.local",
                "merge",
                "--no-ff",
                "-m",
                f"Merge PR #{pr_num}",
                head_sha,
            )
        new_base_sha = _git(self.author_clone, "rev-parse", "HEAD")
        _git(self.author_clone, "push", "origin", base_branch)
        pr["state"] = "MERGED"
        # Advance any open PR whose headRefName is base_branch (simulating GitHub updating the parent PR).
        for other in self.prs.values():
            if (
                other["state"] == "OPEN"
                and other["headRefName"] == base_branch
                and other["number"] not in self.freeze_parent_heads
            ):
                other["headRefOid"] = new_base_sha
                _git(self.bare, "update-ref", f"refs/pull/{other['number']}/head", new_base_sha)


class MergeToolTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        root = Path(self._tmp.name)
        self.bare = root / "remote.git"
        self.author = root / "author"
        self.checkout = root / "main-checkout"

        self.bare.mkdir()
        _git(self.bare, "init", "--bare", "-b", "main")
        _git(root, "clone", str(self.bare), str(self.author))
        self.base_sha = _commit_file(self.author, "README.md", "base\n", "initial commit")
        _git(self.author, "push", "-u", "origin", "main")
        _git(root, "clone", str(self.bare), str(self.checkout))
        self.gh_repo = FakeGhRepo(self.bare, self.author)

    def tearDown(self):
        self._tmp.cleanup()

    def _make_branch_pr(self, pr_num: int, branch: str, base: str, files: dict[str, str], **kwargs) -> str:
        _git(self.author, "checkout", "-B", branch, base)
        sha = ""
        for rel, body in files.items():
            sha = _commit_file(self.author, rel, body, f"{branch}: {rel}")
        _git(self.author, "push", "-u", "origin", branch)
        self.gh_repo.add_pr(pr_num, branch=branch, base=base, head_sha=sha, **kwargs)
        return sha

    def test_status_table_and_json(self):
        sha1 = self._make_branch_pr(10, "feat/a", "main", {"a.txt": "a\n"}, title="Feature A", created_at="2026-12-06T08:00:00Z")
        sha2 = self._make_branch_pr(
            11, "feat/b", "feat/a", {"b.txt": "b\n"}, title="Stacked on A", draft=True, created_at="2026-12-06T09:30:00Z"
        )
        now = dt.datetime(2026, 12, 6, 10, 0, 0, tzinfo=dt.timezone.utc)

        buf = io.StringIO()
        rows = merge.status_prs("owner/repo", gh=self.gh_repo.client(), now=now, out=buf)
        text = buf.getvalue()
        self.assertEqual(len(rows), 2)
        self.assertIn("#10", text)
        self.assertIn(sha1[:12], text)
        self.assertIn("2h", text)
        self.assertIn("ready", text)
        self.assertIn("#11", text)
        self.assertIn(sha2[:12], text)
        self.assertIn("30m", text)
        self.assertIn("stacked->#10", text)
        self.assertIn("draft", text)

        jbuf = io.StringIO()
        merge.status_prs("owner/repo", as_json=True, gh=self.gh_repo.client(), now=now, out=jbuf)
        parsed = json.loads(jbuf.getvalue())
        self.assertEqual(parsed["open_prs"][1]["stack_parent_pr"], 10)
        self.assertTrue(parsed["open_prs"][1]["stacked"])
        self.assertTrue(parsed["open_prs"][1]["draft"])

    def test_blocked_batch_stops_merges_except_pinned_fix(self):
        sha = self._make_branch_pr(42, "feat/fix", "main", {"fix.txt": "ok"}, title="Fix")
        path = self.checkout / "work" / "gate-batch" / "state.json"
        path.parent.mkdir(parents=True)
        path.write_text(json.dumps({"blocked": self.base_sha}), encoding="utf-8")
        for fix in (None, sha):
            with self.assertRaisesRegex(merge.OrchError, "Integration batch blocked"):
                merge.land_pr("owner/repo", 42, sha, checkout=self.checkout, batch_fix=fix,
                              gh=self.gh_repo.client())
        self.assertEqual(self.gh_repo.merge_calls, [])
        merge.land_pr("owner/repo", 42, sha, checkout=self.checkout, batch_fix=self.base_sha,
                      gh=self.gh_repo.client())
        self.assertEqual(len(self.gh_repo.merge_calls), 1)

    def test_land_happy_path_test_cmd_and_fast_forward(self):
        sha = self._make_branch_pr(42, "feat/clean", "main", {"hello.txt": "world\n"}, title="Add hello")
        out = io.StringIO()
        check_cmd = f'{sys.executable} -I -c "from pathlib import Path; assert Path(\'hello.txt\').read_text() == \'world\\n\'"'
        res = merge.land_pr(
            "owner/repo",
            42,
            sha,
            checkout=self.checkout,
            test_cmds=[check_cmd],
            gh=self.gh_repo.client(),
            out=out,
        )
        self.assertFalse(res["dry_run"])
        self.assertTrue(res["fast_forwarded"])
        self.assertEqual(res["tested_base_sha"], self.base_sha)
        self.assertEqual(
            self.gh_repo.merge_calls,
            [{"pr": 42, "method": "squash", "matched_sha": sha}],
        )
        # Main checkout was fast-forwarded and has the landed file.
        self.assertEqual((self.checkout / "hello.txt").read_text(encoding="utf-8"), "world\n")
        # Scratch worktree and temp refs were cleaned up.
        wt_list = _git(self.checkout, "worktree", "list")
        self.assertEqual(len(wt_list.splitlines()), 1)
        self.assertEqual(_orch_refs(self.checkout), [])

    def test_land_refuses_sha_mismatch(self):
        self._make_branch_pr(42, "feat/clean", "main", {"hello.txt": "world\n"})
        wrong_sha = "0" * 40
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_pr("owner/repo", 42, wrong_sha, checkout=self.checkout, gh=self.gh_repo.client())
        self.assertIn("headRefOid mismatch", str(ctx.exception))
        self.assertEqual(self.gh_repo.merge_calls, [])

    def test_land_refuses_mismatched_fetched_ref(self):
        sha = self._make_branch_pr(42, "feat/stale-ref", "main", {"hello.txt": "v1\n"})
        # Tamper with refs/pull/42/head on the remote so fetched ref differs from pr_view's headRefOid.
        _git(self.bare, "update-ref", "refs/pull/42/head", self.base_sha)

        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_pr("owner/repo", 42, sha, checkout=self.checkout, gh=self.gh_repo.client())
        self.assertIn("does not match expected SHA", str(ctx.exception))
        self.assertEqual(self.gh_repo.merge_calls, [])
        self.assertEqual(_orch_refs(self.checkout), [])

    def test_land_refuses_draft_and_stacked_pr(self):
        sha_draft = self._make_branch_pr(50, "feat/draft", "main", {"d.txt": "1\n"}, draft=True)
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_pr("owner/repo", 50, sha_draft, checkout=self.checkout, gh=self.gh_repo.client())
        self.assertIn("draft", str(ctx.exception))

        sha_stacked = self._make_branch_pr(51, "feat/sub", "feat/draft", {"s.txt": "1\n"})
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_pr("owner/repo", 51, sha_stacked, checkout=self.checkout, gh=self.gh_repo.client())
        self.assertIn("land-stack", str(ctx.exception))
        self.assertEqual(self.gh_repo.merge_calls, [])

    def test_land_conflict_lists_files_and_does_not_merge(self):
        # Create PR branch from base, then advance origin/main with conflicting changes to two files.
        pr_sha = self._make_branch_pr(
            43, "feat/conflict", "main", {"a.txt": "from-pr\n", "b.txt": "from-pr\n"}
        )
        _git(self.author, "checkout", "main")
        _commit_file(self.author, "a.txt", "from-main\n", "main edits a")
        _commit_file(self.author, "b.txt", "from-main\n", "main edits b")
        _git(self.author, "push", "origin", "main")

        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_pr("owner/repo", 43, pr_sha, checkout=self.checkout, gh=self.gh_repo.client())
        msg = str(ctx.exception)
        self.assertIn("conflicted", msg)
        self.assertIn("a.txt", msg)
        self.assertIn("b.txt", msg)
        self.assertEqual(self.gh_repo.merge_calls, [])
        self.assertEqual(len(_git(self.checkout, "worktree", "list").splitlines()), 1)
        self.assertEqual(_orch_refs(self.checkout), [])

    def test_land_aborts_when_test_cmd_fails(self):
        sha = self._make_branch_pr(44, "feat/failtest", "main", {"x.txt": "1\n"})
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_pr(
                "owner/repo",
                44,
                sha,
                checkout=self.checkout,
                test_cmds=[f'{sys.executable} -I -c "import sys; sys.exit(3)"'],
                gh=self.gh_repo.client(),
                out=io.StringIO(),
            )
        self.assertIn("exit code 3", str(ctx.exception))
        self.assertEqual(self.gh_repo.merge_calls, [])
        self.assertEqual(len(_git(self.checkout, "worktree", "list").splitlines()), 1)
        self.assertEqual(_orch_refs(self.checkout), [])

    def test_land_skips_fast_forward_on_dirty_other_branch_tracked_edits_and_post_merge_error(self):
        # 1. Untracked file in checkout.
        sha1 = self._make_branch_pr(45, "feat/dirty-untracked", "main", {"f1.txt": "ok\n"})
        (self.checkout / "untracked.tmp").write_text("dirty\n", encoding="utf-8")
        out1 = io.StringIO()
        res1 = merge.land_pr("owner/repo", 45, sha1, checkout=self.checkout, gh=self.gh_repo.client(), out=out1)
        self.assertFalse(res1["fast_forwarded"])
        self.assertIn("merged; fast-forward skipped (", res1["fast_forward_note"])
        self.assertIn("not clean", res1["fast_forward_note"])
        (self.checkout / "untracked.tmp").unlink()

        # 2. Tracked file edited in checkout.
        sha2 = self._make_branch_pr(46, "feat/dirty-tracked", "main", {"f2.txt": "ok\n"})
        (self.checkout / "README.md").write_text("local tracked edit\n", encoding="utf-8")
        out2 = io.StringIO()
        res2 = merge.land_pr("owner/repo", 46, sha2, checkout=self.checkout, gh=self.gh_repo.client(), out=out2)
        self.assertFalse(res2["fast_forwarded"])
        self.assertIn("merged; fast-forward skipped (", res2["fast_forward_note"])
        self.assertIn("not clean", res2["fast_forward_note"])
        _git(self.checkout, "checkout", "--", "README.md")

        # 3. Checkout on another branch.
        _git(self.checkout, "checkout", "-b", "topic/other")
        sha3 = self._make_branch_pr(47, "feat/other-branch", "main", {"f3.txt": "ok\n"})
        out3 = io.StringIO()
        res3 = merge.land_pr("owner/repo", 47, sha3, checkout=self.checkout, gh=self.gh_repo.client(), out=out3)
        self.assertFalse(res3["fast_forwarded"])
        self.assertIn("merged; fast-forward skipped (", res3["fast_forward_note"])
        self.assertIn("topic/other", res3["fast_forward_note"])
        _git(self.checkout, "checkout", "main")

        # 4. Post-merge fast-forward fetch failure must report skipped and NOT fail (exit code 0).
        sha4 = self._make_branch_pr(48, "feat/ff-fetch-err", "main", {"f4.txt": "ok\n"})
        gh = self.gh_repo.client()
        orig_pr_merge = gh.pr_merge

        def merge_then_break_remote(*args, **kwargs):
            orig_pr_merge(*args, **kwargs)
            _git(self.checkout, "remote", "set-url", "origin", str(self.bare.parent / "missing.git"))

        gh.pr_merge = merge_then_break_remote
        out4 = io.StringIO()
        with mock.patch.object(merge, "GhClient", return_value=gh):
            with mock.patch("sys.stdout", out4):
                rc = merge.main(["land", "owner/repo", "48", sha4, "--checkout", str(self.checkout)])
        self.assertEqual(rc, 0)
        self.assertIn("merged; fast-forward skipped (git fetch failed:", out4.getvalue())

    def test_land_aborts_when_main_moves_before_merge(self):
        sha = self._make_branch_pr(49, "feat/race-main", "main", {"r.txt": "1\n"})
        # Simulate origin/main advancing after test-merge starts (during --test-cmd) and before gh pr merge.
        advance_script = (
            f"import subprocess; "
            f"subprocess.run(['git', '-C', {str(self.author)!r}, 'checkout', 'main'], check=True); "
            f"open({str(self.author / 'race.txt')!r}, 'w').write('moved\\n'); "
            f"subprocess.run(['git', '-C', {str(self.author)!r}, 'add', 'race.txt'], check=True); "
            f"subprocess.run(['git', '-C', {str(self.author)!r}, '-c', 'user.name=t', '-c', 'user.email=t@t', "
            f"'commit', '-m', 'main moved'], check=True); "
            f"subprocess.run(['git', '-C', {str(self.author)!r}, 'push', 'origin', 'main'], check=True)"
        )
        cmd = f'{sys.executable} -I -c "{advance_script}"'
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_pr(
                "owner/repo",
                49,
                sha,
                checkout=self.checkout,
                test_cmds=[cmd],
                gh=self.gh_repo.client(),
                out=io.StringIO(),
            )
        self.assertIn("moved since pre-flight test-merge", str(ctx.exception))
        self.assertEqual(self.gh_repo.merge_calls, [])
        self.assertEqual(_orch_refs(self.checkout), [])

    def test_land_cleans_up_after_interrupt_in_test_cmd(self):
        sha = self._make_branch_pr(52, "feat/interrupt", "main", {"i.txt": "1\n"})

        def interrupting_runner(argv, **kwargs):
            if kwargs.get("shell"):
                raise KeyboardInterrupt()
            return merge.default_runner(argv, **kwargs)

        with self.assertRaises(KeyboardInterrupt):
            merge.land_pr(
                "owner/repo",
                52,
                sha,
                checkout=self.checkout,
                test_cmds=["echo interrupted"],
                gh=self.gh_repo.client(),
                runner=interrupting_runner,
                out=io.StringIO(),
            )
        self.assertEqual(self.gh_repo.merge_calls, [])
        self.assertEqual(len(_git(self.checkout, "worktree", "list").splitlines()), 1)
        self.assertEqual(_orch_refs(self.checkout), [])

    def test_land_test_timeout_kills_process_tree_and_cleans_up(self):
        sha = self._make_branch_pr(53, "feat/timeout", "main", {"t.txt": "1\n"})
        pid_file = Path(self._tmp.name) / "grandchild.pid"
        # Spawn a child Python process that sleeps for 60s and records its PID so we verify the whole tree is killed.
        spawn_code = (
            "import subprocess, sys, time; "
            "p = subprocess.Popen([sys.executable, '-I', '-c', 'import time; time.sleep(60)']); "
            f"open({str(pid_file)!r}, 'w').write(str(p.pid)); "
            "time.sleep(60)"
        )
        cmd = f'{sys.executable} -I -c "{spawn_code}"'
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_pr(
                "owner/repo",
                53,
                sha,
                checkout=self.checkout,
                test_cmds=[cmd],
                test_timeout_s=1.0,
                gh=self.gh_repo.client(),
                out=io.StringIO(),
            )
        self.assertIn("timed out", str(ctx.exception))
        self.assertEqual(self.gh_repo.merge_calls, [])
        self.assertEqual(len(_git(self.checkout, "worktree", "list").splitlines()), 1)
        self.assertEqual(_orch_refs(self.checkout), [])
        if pid_file.is_file():
            child_pid = int(pid_file.read_text(encoding="utf-8").strip())
            # Give the OS a brief moment to reap the killed child process.
            deadline = time.monotonic() + 3.0
            while _pid_alive(child_pid) and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertFalse(_pid_alive(child_pid), f"grandchild PID {child_pid} survived timeout kill")

    def test_land_dry_run_does_not_mutate(self):
        sha = self._make_branch_pr(46, "feat/dry", "main", {"dry.txt": "ok\n"})
        out = io.StringIO()
        res = merge.land_pr(
            "owner/repo",
            46,
            sha,
            checkout=self.checkout,
            test_cmds=["ctest --test-dir build -j6"],
            dry_run=True,
            gh=self.gh_repo.client(),
            out=out,
        )
        self.assertTrue(res["dry_run"])
        self.assertEqual(self.gh_repo.merge_calls, [])
        self.assertIn("--squash --match-head-commit " + sha, out.getvalue())
        self.assertIn("+refs/heads/main:refs/orch/base", out.getvalue())
        self.assertFalse((self.checkout / "dry.txt").exists())

    def test_land_stack_requires_expected_sha_or_unpinned(self):
        sha10 = self._make_branch_pr(10, "stack/p1", "main", {"p1.txt": "1\n"})
        sha11 = self._make_branch_pr(11, "stack/p2", "stack/p1", {"p2.txt": "2\n"})

        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_stack(
                "owner/repo",
                10,
                [11],
                expected_shas={10: sha10},
                checkout=self.checkout,
                gh=self.gh_repo.client(),
            )
        self.assertIn("#11", str(ctx.exception))
        self.assertIn("--unpinned", str(ctx.exception))

        # Unknown PR in expected_shas is rejected.
        with self.assertRaises(merge.OrchError) as ctx2:
            merge.land_stack(
                "owner/repo",
                10,
                [11],
                expected_shas={10: sha10, 11: sha11, 99: sha11},
                checkout=self.checkout,
                gh=self.gh_repo.client(),
            )
        self.assertIn("#99", str(ctx2.exception))

        # Explicit unpinned=True succeeds.
        res = merge.land_stack(
            "owner/repo",
            10,
            [11],
            unpinned=True,
            checkout=self.checkout,
            gh=self.gh_repo.client(),
            sleep_fn=lambda _: None,
            out=io.StringIO(),
        )
        self.assertTrue(res["fast_forwarded"])

    def test_land_stack_three_pr_chain_merge_order(self):
        sha10 = self._make_branch_pr(10, "stack/p1", "main", {"p1.txt": "1\n"}, title="Layer 1")
        sha11 = self._make_branch_pr(11, "stack/p2", "stack/p1", {"p2.txt": "2\n"}, title="Layer 2")
        sha12 = self._make_branch_pr(12, "stack/p3", "stack/p2", {"p3.txt": "3\n"}, title="Layer 3")

        check_cmd = (
            f'{sys.executable} -I -c "from pathlib import Path; '
            "assert all(Path(f).is_file() for f in ('p1.txt', 'p2.txt', 'p3.txt'))\""
        )
        out = io.StringIO()
        res = merge.land_stack(
            "owner/repo",
            10,
            [11, 12],
            expected_shas={10: sha10, 11: sha11, 12: sha12},
            checkout=self.checkout,
            test_cmds=[check_cmd],
            gh=self.gh_repo.client(),
            sleep_fn=lambda _: None,
            out=out,
        )
        self.assertTrue(res["fast_forwarded"])
        # Order must be: #12 merge into #11, #11 merge into #10, #10 squash into main.
        self.assertEqual([(c["pr"], c["method"]) for c in self.gh_repo.merge_calls], [
            (12, "merge"),
            (11, "merge"),
            (10, "squash"),
        ])
        # #11's matched SHA must be its updated post-merge SHA (not initial sha11), and #10's must be post-merge too.
        self.assertEqual(self.gh_repo.merge_calls[0]["matched_sha"], sha12)
        self.assertNotEqual(self.gh_repo.merge_calls[1]["matched_sha"], sha11)
        self.assertNotEqual(self.gh_repo.merge_calls[2]["matched_sha"], sha10)
        # All three files landed in main checkout.
        for fn in ("p1.txt", "p2.txt", "p3.txt"):
            self.assertTrue((self.checkout / fn).is_file())
        self.assertEqual(_orch_refs(self.checkout), [])

    def test_land_stack_aborts_on_push_to_parent_mid_stack(self):
        # Variant A: an unreviewed commit lands on parent branch BEFORE child merges, changing ^1 and tree.
        sha10 = self._make_branch_pr(10, "stack/p1", "main", {"p1.txt": "1\n"})
        sha11 = self._make_branch_pr(11, "stack/p2", "stack/p1", {"p2.txt": "2\n"})
        gh = self.gh_repo.client()
        orig_pr_merge = gh.pr_merge

        def inject_parent_push_before_child(repo, pr, **kwargs):
            if pr == 11:
                _git(self.author, "checkout", "stack/p1")
                rogue_sha = _commit_file(self.author, "rogue.txt", "unreviewed\n", "rogue push")
                _git(self.author, "push", "origin", "stack/p1")
                self.gh_repo.prs[10]["headRefOid"] = rogue_sha
                _git(self.bare, "update-ref", "refs/pull/10/head", rogue_sha)
            return orig_pr_merge(repo, pr, **kwargs)

        gh.pr_merge = inject_parent_push_before_child
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_stack(
                "owner/repo",
                10,
                [11],
                expected_shas={10: sha10, 11: sha11},
                checkout=self.checkout,
                gh=gh,
                sleep_fn=lambda _: None,
                out=io.StringIO(),
            )
        self.assertIn("unexpected parents", str(ctx.exception))
        # Parent #10 must NOT have been squashed into main!
        self.assertEqual([(c["pr"], c["method"]) for c in self.gh_repo.merge_calls], [(11, "merge")])
        self.assertEqual(_orch_refs(self.checkout), [])

        # Variant B: an unreviewed commit lands on parent branch AFTER child merges (advancing parent past merge commit).
        self.gh_repo.merge_calls.clear()
        sha20 = self._make_branch_pr(20, "stack/q1", "main", {"q1.txt": "1\n"})
        sha21 = self._make_branch_pr(21, "stack/q2", "stack/q1", {"q2.txt": "2\n"})
        gh2 = self.gh_repo.client()
        orig_pr_merge2 = gh2.pr_merge

        def inject_parent_push_after_child(repo, pr, **kwargs):
            res = orig_pr_merge2(repo, pr, **kwargs)
            if pr == 21:
                _git(self.author, "fetch", "origin")
                _git(self.author, "checkout", "-B", "stack/q1", "origin/stack/q1")
                rogue_sha = _commit_file(self.author, "rogue2.txt", "unreviewed2\n", "rogue push after merge")
                _git(self.author, "push", "origin", "stack/q1")
                self.gh_repo.prs[20]["headRefOid"] = rogue_sha
                _git(self.bare, "update-ref", "refs/pull/20/head", rogue_sha)
            return res

        gh2.pr_merge = inject_parent_push_after_child
        with self.assertRaises(merge.OrchError) as ctx2:
            merge.land_stack(
                "owner/repo",
                20,
                [21],
                expected_shas={20: sha20, 21: sha21},
                checkout=self.checkout,
                gh=gh2,
                sleep_fn=lambda _: None,
                out=io.StringIO(),
            )
        self.assertIn("unexpected parents", str(ctx2.exception))
        self.assertEqual([(c["pr"], c["method"]) for c in self.gh_repo.merge_calls], [(21, "merge")])

    def test_land_stack_aborts_when_main_moves_before_squash(self):
        sha10 = self._make_branch_pr(10, "stack/m1", "main", {"m1.txt": "1\n"})
        sha11 = self._make_branch_pr(11, "stack/m2", "stack/m1", {"m2.txt": "2\n"})
        gh = self.gh_repo.client()
        orig_pr_merge = gh.pr_merge

        def move_main_after_child(repo, pr, **kwargs):
            res = orig_pr_merge(repo, pr, **kwargs)
            if pr == 11:
                _git(self.author, "checkout", "main")
                _commit_file(self.author, "other_land.txt", "concurrent\n", "main advanced")
                _git(self.author, "push", "origin", "main")
            return res

        gh.pr_merge = move_main_after_child
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_stack(
                "owner/repo",
                10,
                [11],
                expected_shas={10: sha10, 11: sha11},
                checkout=self.checkout,
                gh=gh,
                sleep_fn=lambda _: None,
                out=io.StringIO(),
            )
        msg = str(ctx.exception)
        self.assertIn("moved since pre-flight test-merge", msg)
        self.assertIn("already merged in stack: #11->#10", msg)
        self.assertIn("resume command:", msg)
        self.assertEqual([(c["pr"], c["method"]) for c in self.gh_repo.merge_calls], [(11, "merge")])

    def test_land_stack_child_merge_failure_and_resume_skips_merged(self):
        sha10 = self._make_branch_pr(10, "stack/r1", "main", {"r1.txt": "1\n"})
        sha11 = self._make_branch_pr(11, "stack/r2", "stack/r1", {"r2.txt": "2\n"})
        sha12 = self._make_branch_pr(12, "stack/r3", "stack/r2", {"r3.txt": "3\n"})
        gh = self.gh_repo.client()
        orig_pr_merge = gh.pr_merge

        def fail_on_pr11(repo, pr, **kwargs):
            if pr == 11:
                raise merge.OrchError("simulated GitHub merge error on #11")
            return orig_pr_merge(repo, pr, **kwargs)

        gh.pr_merge = fail_on_pr11
        out1 = io.StringIO()
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_stack(
                "owner/repo",
                10,
                [11, 12],
                expected_shas={10: sha10, 11: sha11, 12: sha12},
                checkout=self.checkout,
                gh=gh,
                sleep_fn=lambda _: None,
                out=out1,
            )
        err_msg = str(ctx.exception)
        self.assertIn("already merged in stack: #12->#11", err_msg)
        self.assertIn("resume command:", err_msg)
        new_sha11 = self.gh_repo.prs[11]["headRefOid"]
        self.assertIn(f"11={new_sha11}", err_msg)
        self.assertEqual([(c["pr"], c["method"]) for c in self.gh_repo.merge_calls], [(12, "merge")])

        # Resume with updated expected_shas: #12 is already MERGED into #11 and must be skipped.
        self.gh_repo.merge_calls.clear()
        gh.pr_merge = orig_pr_merge
        out2 = io.StringIO()
        res = merge.land_stack(
            "owner/repo",
            10,
            [11, 12],
            expected_shas={10: sha10, 11: new_sha11, 12: sha12},
            checkout=self.checkout,
            gh=gh,
            sleep_fn=lambda _: None,
            out=out2,
        )
        self.assertTrue(res["fast_forwarded"])
        self.assertEqual([s["pr"] for s in res["skipped_children"]], [12])
        self.assertEqual([(c["pr"], c["method"]) for c in self.gh_repo.merge_calls], [
            (11, "merge"),
            (10, "squash"),
        ])
        for fn in ("r1.txt", "r2.txt", "r3.txt"):
            self.assertTrue((self.checkout / fn).is_file())

    def test_land_stack_head_wait_timeout_with_backoff(self):
        sha10 = self._make_branch_pr(10, "stack/w1", "main", {"w1.txt": "1\n"})
        sha11 = self._make_branch_pr(11, "stack/w2", "stack/w1", {"w2.txt": "2\n"})
        self.gh_repo.freeze_parent_heads.add(10)

        sleeps: list[float] = []
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_stack(
                "owner/repo",
                10,
                [11],
                expected_shas={10: sha10, 11: sha11},
                head_wait_timeout_s=10.0,
                checkout=self.checkout,
                gh=self.gh_repo.client(),
                sleep_fn=sleeps.append,
                out=io.StringIO(),
            )
        msg = str(ctx.exception)
        self.assertIn("did not advance", msg)
        self.assertIn("within 10s", msg)
        self.assertIn("already merged in stack: #11->#10", msg)
        self.assertIn("resume command:", msg)
        self.assertEqual(sleeps, [0.5, 1.0, 2.0, 4.0, 2.5])
        self.assertEqual([(c["pr"], c["method"]) for c in self.gh_repo.merge_calls], [(11, "merge")])

    def test_land_stack_preflight_conflict_aborts_before_github_mutates(self):
        sha20 = self._make_branch_pr(20, "stack/a", "main", {"shared.txt": "layer1\n"})
        sha21 = self._make_branch_pr(21, "stack/b", "stack/a", {"other.txt": "layer2\n"})
        # Advance main with a conflicting edit to shared.txt.
        _git(self.author, "checkout", "main")
        _commit_file(self.author, "shared.txt", "main-conflict\n", "main edit")
        _git(self.author, "push", "origin", "main")

        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_stack(
                "owner/repo",
                20,
                [21],
                expected_shas={20: sha20, 21: sha21},
                checkout=self.checkout,
                gh=self.gh_repo.client(),
            )
        self.assertIn("shared.txt", str(ctx.exception))
        self.assertEqual(self.gh_repo.merge_calls, [])
        self.assertEqual(_orch_refs(self.checkout), [])

    def test_land_stack_bad_topology_and_dry_run(self):
        sha30 = self._make_branch_pr(30, "stack/root", "main", {"r.txt": "1\n"})
        sha31 = self._make_branch_pr(31, "stack/unrelated", "main", {"u.txt": "2\n"})
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_stack(
                "owner/repo",
                30,
                [31],
                expected_shas={30: sha30, 31: sha31},
                checkout=self.checkout,
                gh=self.gh_repo.client(),
            )
        self.assertIn("not the head branch", str(ctx.exception))

        sha32 = self._make_branch_pr(32, "stack/child", "stack/root", {"c.txt": "3\n"})
        out = io.StringIO()
        res = merge.land_stack(
            "owner/repo",
            30,
            [32],
            expected_shas={30: sha30, 32: sha32},
            checkout=self.checkout,
            dry_run=True,
            gh=self.gh_repo.client(),
            out=out,
        )
        self.assertTrue(res["dry_run"])
        self.assertEqual(res["child_merge_order"], [32])
        self.assertEqual(self.gh_repo.merge_calls, [])


if __name__ == "__main__":
    unittest.main()
