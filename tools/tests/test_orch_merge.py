"""Tests for tools/orch/merge.py using real local git repos and a mocked `gh` client (no GitHub access).

    python -I -m unittest discover -s tools/tests
"""

import datetime as dt
import importlib.util
import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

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


class FakeGhRepo:
    """In-memory GitHub PR simulator backed by a real local bare git repo."""

    def __init__(self, bare: Path, author_clone: Path) -> None:
        self.bare = bare
        self.author_clone = author_clone
        self.prs: dict[int, dict] = {}
        self.merge_calls: list[dict] = []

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
            if other["state"] == "OPEN" and other["headRefName"] == base_branch:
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
        self.assertEqual(
            self.gh_repo.merge_calls,
            [{"pr": 42, "method": "squash", "matched_sha": sha}],
        )
        # Main checkout was fast-forwarded and has the landed file.
        self.assertEqual((self.checkout / "hello.txt").read_text(encoding="utf-8"), "world\n")
        # Scratch worktree and temp ref were cleaned up.
        wt_list = _git(self.checkout, "worktree", "list")
        self.assertEqual(len(wt_list.splitlines()), 1)

    def test_land_refuses_sha_mismatch(self):
        self._make_branch_pr(42, "feat/clean", "main", {"hello.txt": "world\n"})
        wrong_sha = "0" * 40
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_pr("owner/repo", 42, wrong_sha, checkout=self.checkout, gh=self.gh_repo.client())
        self.assertIn("headRefOid mismatch", str(ctx.exception))
        self.assertEqual(self.gh_repo.merge_calls, [])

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

    def test_land_skips_fast_forward_when_checkout_dirty(self):
        sha = self._make_branch_pr(45, "feat/dirtyff", "main", {"f.txt": "ok\n"})
        (self.checkout / "untracked.tmp").write_text("dirty\n", encoding="utf-8")
        out = io.StringIO()
        res = merge.land_pr("owner/repo", 45, sha, checkout=self.checkout, gh=self.gh_repo.client(), out=out)
        self.assertFalse(res["fast_forwarded"])
        self.assertIn("not clean", res["fast_forward_note"])
        self.assertEqual(len(self.gh_repo.merge_calls), 1)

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
        self.assertFalse((self.checkout / "dry.txt").exists())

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

    def test_land_stack_preflight_conflict_aborts_before_github_mutates(self):
        self._make_branch_pr(20, "stack/a", "main", {"shared.txt": "layer1\n"})
        self._make_branch_pr(21, "stack/b", "stack/a", {"other.txt": "layer2\n"})
        # Advance main with a conflicting edit to shared.txt.
        _git(self.author, "checkout", "main")
        _commit_file(self.author, "shared.txt", "main-conflict\n", "main edit")
        _git(self.author, "push", "origin", "main")

        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_stack("owner/repo", 20, [21], checkout=self.checkout, gh=self.gh_repo.client())
        self.assertIn("shared.txt", str(ctx.exception))
        self.assertEqual(self.gh_repo.merge_calls, [])

    def test_land_stack_bad_topology_and_dry_run(self):
        self._make_branch_pr(30, "stack/root", "main", {"r.txt": "1\n"})
        self._make_branch_pr(31, "stack/unrelated", "main", {"u.txt": "2\n"})
        with self.assertRaises(merge.OrchError) as ctx:
            merge.land_stack("owner/repo", 30, [31], checkout=self.checkout, gh=self.gh_repo.client())
        self.assertIn("not the head branch", str(ctx.exception))

        self._make_branch_pr(32, "stack/child", "stack/root", {"c.txt": "3\n"})
        out = io.StringIO()
        res = merge.land_stack(
            "owner/repo", 30, [32], checkout=self.checkout, dry_run=True, gh=self.gh_repo.client(), out=out
        )
        self.assertTrue(res["dry_run"])
        self.assertEqual(res["child_merge_order"], [32])
        self.assertEqual(self.gh_repo.merge_calls, [])


if __name__ == "__main__":
    unittest.main()
