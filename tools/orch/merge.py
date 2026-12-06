#!/usr/bin/env python3
"""Orchestration helper for inspecting and landing GitHub PRs and PR stacks safely.

    python -I tools/orch/merge.py status <owner/repo>
    python -I tools/orch/merge.py land <owner/repo> <pr> <expected_head_sha> [--test-cmd ...] [--checkout <path>]
    python -I tools/orch/merge.py land-stack <owner/repo> <parent_pr> <child_pr> [<child_pr> ...] [--checkout <path>]

All commands support --dry-run (for mutating commands) and accept explicit repo and checkout paths without
hardcoding local paths or project names.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Sequence

REPO_RE = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
SHA_RE = re.compile(r"^[0-9a-fA-F]{40}$")
GIT_TEST_IDENTITY = ["-c", "user.name=radical-orch", "-c", "user.email=orch@radical.local"]

PR_VIEW_FIELDS = (
    "number,title,state,isDraft,headRefName,headRefOid,baseRefName,mergeable,mergeStateStatus"
)
PR_LIST_FIELDS = (
    "number,title,state,isDraft,headRefName,headRefOid,baseRefName,"
    "createdAt,updatedAt,mergeable,mergeStateStatus,reviewDecision"
)


class OrchError(RuntimeError):
    """Expected orchestration failure (mismatched SHA, merge conflict, bad state, failed command)."""


@dataclass
class CmdResult:
    returncode: int
    stdout: str
    stderr: str


Runner = Callable[..., CmdResult]


def _idle_popen_kwargs(idle: bool) -> dict[str, Any]:
    if not idle:
        return {}
    if os.name == "nt":
        return {"creationflags": getattr(subprocess, "IDLE_PRIORITY_CLASS", 0x00000040)}
    return {"preexec_fn": lambda: os.nice(19)}


def default_runner(
    argv: Sequence[str] | str,
    *,
    cwd: Path | str | None = None,
    shell: bool = False,
    idle: bool = False,
    env: dict[str, str] | None = None,
) -> CmdResult:
    kwargs = _idle_popen_kwargs(idle)
    proc = subprocess.run(
        argv,
        cwd=str(cwd) if cwd is not None else None,
        shell=shell,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        env=env,
        **kwargs,
    )
    return CmdResult(proc.returncode, proc.stdout, proc.stderr)


def format_cmd(argv: Sequence[str] | str) -> str:
    if isinstance(argv, str):
        return argv
    return " ".join(shlex.quote(str(a)) for a in argv)


def validate_repo(repo: str) -> str:
    if not REPO_RE.match(repo):
        raise OrchError(f"invalid repository '{repo}': expected <owner>/<repo>")
    return repo


def validate_sha(sha: str, label: str = "expected_head_sha") -> str:
    if not SHA_RE.match(sha):
        raise OrchError(f"invalid {label} '{sha}': expected a full 40-character hex commit SHA")
    return sha.lower()


def resolve_checkout(checkout: str | Path | None, runner: Runner) -> Path:
    if checkout is not None:
        path = Path(checkout).resolve()
        if not path.is_dir():
            raise OrchError(f"checkout path does not exist or is not a directory: {path}")
        return path
    res = runner(["git", "rev-parse", "--path-format=absolute", "--git-common-dir"])
    if res.returncode == 0 and res.stdout.strip():
        common = Path(res.stdout.strip())
        if common.name == ".git":
            return common.parent
    res = runner(["git", "rev-parse", "--show-toplevel"])
    if res.returncode == 0 and res.stdout.strip():
        return Path(res.stdout.strip())
    raise OrchError("cannot determine git checkout; pass --checkout <path>")


class GhClient:
    """Thin wrapper around the `gh` CLI so tests can mock it without touching GitHub."""

    def __init__(self, runner: Runner = default_runner, gh_bin: str | None = None) -> None:
        self.runner = runner
        self.gh_bin = gh_bin or os.environ.get("RADICAL_GH_BIN") or "gh"

    def _run_json(self, args: list[str]) -> Any:
        argv = [self.gh_bin, *args]
        res = self.runner(argv)
        if res.returncode != 0:
            detail = (res.stderr or res.stdout).strip()
            raise OrchError(f"gh failed ({res.returncode}): {format_cmd(argv)}\n{detail}")
        try:
            return json.loads(res.stdout)
        except json.JSONDecodeError as exc:
            raise OrchError(f"gh returned invalid JSON for {format_cmd(argv)}: {exc}") from exc

    def pr_view(self, repo: str, pr: int) -> dict[str, Any]:
        return self._run_json(["pr", "view", str(pr), "--repo", repo, "--json", PR_VIEW_FIELDS])

    def pr_list(self, repo: str, limit: int = 100) -> list[dict[str, Any]]:
        data = self._run_json(
            ["pr", "list", "--repo", repo, "--state", "open", "--limit", str(limit), "--json", PR_LIST_FIELDS]
        )
        if not isinstance(data, list):
            raise OrchError("unexpected response from gh pr list (not a list)")
        return data

    def merge_argv(
        self,
        repo: str,
        pr: int,
        *,
        method: str,
        expected_sha: str,
        delete_branch: bool = False,
    ) -> list[str]:
        flag = {"squash": "--squash", "merge": "--merge", "rebase": "--rebase"}[method]
        argv = [
            self.gh_bin,
            "pr",
            "merge",
            str(pr),
            "--repo",
            repo,
            flag,
            "--match-head-commit",
            expected_sha,
        ]
        if delete_branch:
            argv.append("--delete-branch")
        return argv

    def pr_merge(
        self,
        repo: str,
        pr: int,
        *,
        method: str,
        expected_sha: str,
        delete_branch: bool = False,
    ) -> None:
        argv = self.merge_argv(
            repo, pr, method=method, expected_sha=expected_sha, delete_branch=delete_branch
        )
        res = self.runner(argv)
        if res.returncode != 0:
            detail = (res.stderr or res.stdout).strip()
            raise OrchError(f"gh pr merge failed for #{pr} ({res.returncode}):\n{detail}")


def _git(runner: Runner, repo_dir: Path, *args: str, check: bool = True) -> CmdResult:
    argv = ["git", "-C", str(repo_dir), *args]
    res = runner(argv)
    if check and res.returncode != 0:
        detail = (res.stderr or res.stdout).strip()
        raise OrchError(f"git failed ({res.returncode}): {format_cmd(argv)}\n{detail}")
    return res


def _conflict_files(runner: Runner, worktree: Path) -> list[str]:
    res = _git(runner, worktree, "diff", "--name-only", "--diff-filter=U", check=False)
    files = [line.strip() for line in res.stdout.splitlines() if line.strip()]
    if files:
        return sorted(set(files))
    st = _git(runner, worktree, "status", "--porcelain", check=False)
    for line in st.stdout.splitlines():
        if len(line) >= 4 and line[:2] in {"UU", "AA", "DD", "DU", "UD", "AU", "UA"}:
            files.append(line[3:].strip())
    return sorted(set(files))


def _fast_forward_checkout(
    runner: Runner,
    checkout: Path,
    remote: str,
    base: str,
    out: Any,
) -> tuple[bool, str]:
    branch_res = _git(runner, checkout, "rev-parse", "--abbrev-ref", "HEAD", check=False)
    if branch_res.returncode != 0:
        msg = f"skipped fast-forward of {checkout}: could not determine current branch"
        print(msg, file=out)
        return False, msg
    branch = branch_res.stdout.strip()
    if branch != base:
        msg = f"skipped fast-forward of {checkout}: on branch '{branch}' (not '{base}')"
        print(msg, file=out)
        return False, msg
    status_res = _git(runner, checkout, "status", "--porcelain", check=False)
    if status_res.returncode != 0 or status_res.stdout.strip():
        msg = f"skipped fast-forward of {checkout}: working tree is not clean"
        print(msg, file=out)
        return False, msg
    _git(runner, checkout, "fetch", remote, base)
    ff = _git(runner, checkout, "merge", "--ff-only", f"{remote}/{base}", check=False)
    if ff.returncode != 0:
        detail = (ff.stderr or ff.stdout).strip()
        msg = f"skipped fast-forward of {checkout}: git merge --ff-only failed ({detail})"
        print(msg, file=out)
        return False, msg
    new_head = _git(runner, checkout, "rev-parse", "--short=12", "HEAD").stdout.strip()
    msg = f"fast-forwarded {checkout} ({base}) to {new_head}"
    print(msg, file=out)
    return True, msg


def _run_test_commands(
    runner: Runner,
    worktree: Path,
    test_cmds: Sequence[str],
    idle: bool,
    out: Any,
) -> None:
    for cmd in test_cmds:
        print(f"running test command in {worktree}: {cmd}", file=out)
        res = runner(cmd, cwd=worktree, shell=True, idle=idle)
        if res.stdout:
            print(res.stdout, end="" if res.stdout.endswith("\n") else "\n", file=out)
        if res.stderr:
            print(res.stderr, end="" if res.stderr.endswith("\n") else "\n", file=out)
        if res.returncode != 0:
            raise OrchError(f"test command failed with exit code {res.returncode}: {cmd}")


def _cleanup_worktree(runner: Runner, checkout: Path, scratch: Path, temp_refs: Sequence[str]) -> None:
    if scratch.exists():
        _git(runner, checkout, "worktree", "remove", "--force", str(scratch), check=False)
        if scratch.exists():
            shutil.rmtree(scratch, ignore_errors=True)
    _git(runner, checkout, "worktree", "prune", check=False)
    for ref in temp_refs:
        _git(runner, checkout, "update-ref", "-d", ref, check=False)


def _check_pr_ready(pr_info: dict[str, Any], *, allow_draft: bool) -> None:
    num = pr_info.get("number")
    state = pr_info.get("state")
    if state != "OPEN":
        raise OrchError(f"PR #{num} is not OPEN (state={state})")
    if pr_info.get("isDraft") and not allow_draft:
        raise OrchError(f"PR #{num} is a draft; pass --allow-draft to override")


def land_pr(
    repo: str,
    pr: int,
    expected_sha: str,
    *,
    checkout: str | Path | None = None,
    test_cmds: Sequence[str] = (),
    remote: str = "origin",
    base: str = "main",
    dry_run: bool = False,
    idle: bool = False,
    allow_draft: bool = False,
    delete_branch: bool = False,
    work_dir: str | Path | None = None,
    gh: GhClient | None = None,
    runner: Runner = default_runner,
    out: Any = None,
) -> dict[str, Any]:
    out = out or sys.stdout
    repo = validate_repo(repo)
    expected_sha = validate_sha(expected_sha)
    gh = gh or GhClient(runner=runner)

    info = gh.pr_view(repo, pr)
    _check_pr_ready(info, allow_draft=allow_draft)

    live_sha = str(info.get("headRefOid", "")).lower()
    if live_sha != expected_sha:
        raise OrchError(
            f"PR #{pr} headRefOid mismatch: expected {expected_sha}, live GitHub head is {live_sha}"
        )

    pr_base = info.get("baseRefName")
    if pr_base != base:
        raise OrchError(
            f"PR #{pr} targets '{pr_base}', not '{base}'; use land-stack for stacked PRs or pass --base {pr_base}"
        )

    checkout_path = resolve_checkout(checkout, runner)
    temp_ref = f"refs/orch/pr-{pr}"
    merge_cmd = gh.merge_argv(
        repo, pr, method="squash", expected_sha=expected_sha, delete_branch=delete_branch
    )

    if dry_run:
        print(f"[dry-run] PR #{pr} ({info.get('title', '')}) verified at head {expected_sha}", file=out)
        print(f"[dry-run] git -C {checkout_path} fetch --force {remote} +refs/pull/{pr}/head:{temp_ref}", file=out)
        print(f"[dry-run] git -C {checkout_path} fetch {remote} {base}", file=out)
        print(f"[dry-run] git -C {checkout_path} worktree add --detach <scratch> {remote}/{base}", file=out)
        print(f"[dry-run] git -C <scratch> merge --no-commit --no-ff {expected_sha}", file=out)
        for cmd in test_cmds:
            print(f"[dry-run] test-cmd (idle={idle}): {cmd}", file=out)
        print(f"[dry-run] {format_cmd(merge_cmd)}", file=out)
        print(f"[dry-run] fast-forward {checkout_path} ({base}) if clean and on '{base}'", file=out)
        return {
            "dry_run": True,
            "repo": repo,
            "pr": pr,
            "head_sha": expected_sha,
            "base": base,
            "checkout": str(checkout_path),
        }

    # Force-fetch the PR ref and base branch.
    _git(runner, checkout_path, "fetch", "--force", remote, f"+refs/pull/{pr}/head:{temp_ref}")
    _git(runner, checkout_path, "fetch", remote, base)
    fetched_sha = _git(runner, checkout_path, "rev-parse", f"{temp_ref}^{{commit}}").stdout.strip().lower()
    if fetched_sha != expected_sha:
        _git(runner, checkout_path, "update-ref", "-d", temp_ref, check=False)
        raise OrchError(
            f"fetched refs/pull/{pr}/head ({fetched_sha}) does not match expected SHA {expected_sha}"
        )

    scratch_parent = Path(work_dir).resolve() if work_dir else None
    if scratch_parent is not None:
        scratch_parent.mkdir(parents=True, exist_ok=True)
    scratch = Path(tempfile.mkdtemp(prefix=f"orch-pr{pr}-", dir=scratch_parent))
    # git worktree add wants a non-existent or empty target; remove the empty dir created by mkdtemp
    scratch.rmdir()
    try:
        _git(runner, checkout_path, "worktree", "add", "--detach", str(scratch), f"{remote}/{base}")
        merge_res = _git(
            runner, scratch, *GIT_TEST_IDENTITY, "merge", "--no-commit", "--no-ff", expected_sha, check=False
        )
        if merge_res.returncode != 0:
            conflicts = _conflict_files(runner, scratch)
            _git(runner, scratch, "merge", "--abort", check=False)
            if conflicts:
                file_list = "\n".join(f"  - {f}" for f in conflicts)
                raise OrchError(
                    f"test-merge of PR #{pr} onto {remote}/{base} conflicted in {len(conflicts)} file(s):\n{file_list}"
                )
            detail = (merge_res.stderr or merge_res.stdout).strip()
            raise OrchError(f"test-merge of PR #{pr} onto {remote}/{base} failed:\n{detail}")

        print(f"test-merge of PR #{pr} ({expected_sha[:12]}) onto {remote}/{base} succeeded cleanly", file=out)
        if test_cmds:
            _run_test_commands(runner, scratch, test_cmds, idle=idle, out=out)
    finally:
        _cleanup_worktree(runner, checkout_path, scratch, [temp_ref])

    gh.pr_merge(repo, pr, method="squash", expected_sha=expected_sha, delete_branch=delete_branch)
    print(f"squash-merged PR #{pr} ({expected_sha[:12]}) into {repo}:{base}", file=out)
    ff_ok, ff_msg = _fast_forward_checkout(runner, checkout_path, remote, base, out)
    return {
        "dry_run": False,
        "repo": repo,
        "pr": pr,
        "head_sha": expected_sha,
        "base": base,
        "fast_forwarded": ff_ok,
        "fast_forward_note": ff_msg,
    }


def _parse_expected_shas(items: Sequence[str]) -> dict[int, str]:
    pins: dict[int, str] = {}
    for item in items:
        if "=" not in item:
            raise OrchError(f"invalid --expected-sha '{item}': expected <pr>=<40-char-sha>")
        left, right = item.split("=", 1)
        try:
            pr_num = int(left)
        except ValueError as exc:
            raise OrchError(f"invalid PR number in --expected-sha '{item}'") from exc
        pins[pr_num] = validate_sha(right, f"--expected-sha for #{pr_num}")
    return pins


def land_stack(
    repo: str,
    parent_pr: int,
    child_prs: Sequence[int],
    *,
    expected_shas: dict[int, str] | None = None,
    checkout: str | Path | None = None,
    test_cmds: Sequence[str] = (),
    remote: str = "origin",
    base: str = "main",
    dry_run: bool = False,
    idle: bool = False,
    allow_draft: bool = False,
    delete_branch: bool = False,
    work_dir: str | Path | None = None,
    gh: GhClient | None = None,
    runner: Runner = default_runner,
    sleep_fn: Callable[[float], None] = time.sleep,
    out: Any = None,
) -> dict[str, Any]:
    out = out or sys.stdout
    repo = validate_repo(repo)
    if not child_prs:
        raise OrchError("land-stack requires at least one child PR; use 'land' for a single PR")
    ordered_prs = [parent_pr, *child_prs]
    if len(set(ordered_prs)) != len(ordered_prs):
        raise OrchError(f"duplicate PR numbers in stack: {ordered_prs}")

    gh = gh or GhClient(runner=runner)
    pins = expected_shas or {}

    infos: dict[int, dict[str, Any]] = {}
    for pr_num in ordered_prs:
        info = gh.pr_view(repo, pr_num)
        _check_pr_ready(info, allow_draft=allow_draft)
        live_sha = str(info.get("headRefOid", "")).lower()
        if pr_num in pins and live_sha != pins[pr_num]:
            raise OrchError(
                f"PR #{pr_num} headRefOid mismatch: expected {pins[pr_num]}, live GitHub head is {live_sha}"
            )
        infos[pr_num] = info

    parent_info = infos[parent_pr]
    if parent_info.get("baseRefName") != base:
        raise OrchError(
            f"parent PR #{parent_pr} targets '{parent_info.get('baseRefName')}', expected '{base}'"
        )

    # Validate stack topology: each child's base branch must be the head branch of an earlier PR in the list.
    head_to_pr: dict[str, int] = {str(parent_info["headRefName"]): parent_pr}
    parent_of: dict[int, int] = {}
    for child in child_prs:
        c_info = infos[child]
        c_base = str(c_info.get("baseRefName", ""))
        if c_base not in head_to_pr:
            known = ", ".join(f"#{p} ({b})" for b, p in head_to_pr.items())
            raise OrchError(
                f"child PR #{child} targets '{c_base}', which is not the head branch of any preceding PR ({known})"
            )
        parent_of[child] = head_to_pr[c_base]
        head_to_pr[str(c_info["headRefName"])] = child

    checkout_path = resolve_checkout(checkout, runner)
    # Merge deepest children first (reverse topological order) so each child merges into its parent's branch
    # before that parent merges into its own parent, and finally squash the root parent into base.
    merge_order = list(reversed(child_prs))

    if dry_run:
        print(f"[dry-run] validated stack in {repo} (base '{base}'):", file=out)
        print(
            f"  parent #{parent_pr}: {parent_info['headRefName']} ({parent_info['headRefOid'][:12]}) -> {base}",
            file=out,
        )
        for c in child_prs:
            ci = infos[c]
            print(
                f"  child  #{c}: {ci['headRefName']} ({ci['headRefOid'][:12]}) -> #{parent_of[c]} ({ci['baseRefName']})",
                file=out,
            )
        print(f"[dry-run] pre-flight test-merge all {len(ordered_prs)} PRs onto {remote}/{base} in scratch worktree", file=out)
        for cmd in test_cmds:
            print(f"[dry-run] test-cmd (idle={idle}): {cmd}", file=out)
        for c in merge_order:
            cmd = gh.merge_argv(
                repo, c, method="merge", expected_sha=str(infos[c]["headRefOid"]).lower(), delete_branch=delete_branch
            )
            print(f"[dry-run] merge child #{c} into #{parent_of[c]}: {format_cmd(cmd)}", file=out)
        print(
            f"[dry-run] re-read #{parent_pr} live headRefOid and squash-merge into {base} with --squash --match-head-commit <new_sha>",
            file=out,
        )
        print(f"[dry-run] fast-forward {checkout_path} ({base}) if clean and on '{base}'", file=out)
        return {
            "dry_run": True,
            "repo": repo,
            "parent_pr": parent_pr,
            "child_merge_order": merge_order,
            "base": base,
        }

    # Pre-flight: force-fetch every PR in the stack and verify full combined merge + tests BEFORE mutating GitHub.
    temp_refs: list[str] = []
    _git(runner, checkout_path, "fetch", remote, base)
    for pr_num in ordered_prs:
        ref = f"refs/orch/pr-{pr_num}"
        _git(runner, checkout_path, "fetch", "--force", remote, f"+refs/pull/{pr_num}/head:{ref}")
        temp_refs.append(ref)
        fetched_sha = _git(runner, checkout_path, "rev-parse", f"{ref}^{{commit}}").stdout.strip().lower()
        expected = str(infos[pr_num]["headRefOid"]).lower()
        if fetched_sha != expected:
            for r in temp_refs:
                _git(runner, checkout_path, "update-ref", "-d", r, check=False)
            raise OrchError(
                f"fetched refs/pull/{pr_num}/head ({fetched_sha}) does not match live GitHub head {expected}"
            )

    scratch_parent = Path(work_dir).resolve() if work_dir else None
    if scratch_parent is not None:
        scratch_parent.mkdir(parents=True, exist_ok=True)
    scratch = Path(tempfile.mkdtemp(prefix=f"orch-stack-{parent_pr}-", dir=scratch_parent))
    scratch.rmdir()
    try:
        _git(runner, checkout_path, "worktree", "add", "--detach", str(scratch), f"{remote}/{base}")
        for pr_num in ordered_prs:
            sha = str(infos[pr_num]["headRefOid"]).lower()
            mres = _git(
                runner,
                scratch,
                *GIT_TEST_IDENTITY,
                "merge",
                "--no-ff",
                "-m",
                f"preflight merge PR #{pr_num}",
                sha,
                check=False,
            )
            if mres.returncode != 0:
                conflicts = _conflict_files(runner, scratch)
                _git(runner, scratch, "merge", "--abort", check=False)
                if conflicts:
                    file_list = "\n".join(f"  - {f}" for f in conflicts)
                    raise OrchError(
                        f"stack pre-flight merge of PR #{pr_num} onto {remote}/{base} conflicted in {len(conflicts)} file(s):\n{file_list}"
                    )
                detail = (mres.stderr or mres.stdout).strip()
                raise OrchError(f"stack pre-flight merge of PR #{pr_num} failed:\n{detail}")
        print(
            f"stack pre-flight merge of {ordered_prs} onto {remote}/{base} succeeded cleanly",
            file=out,
        )
        if test_cmds:
            _run_test_commands(runner, scratch, test_cmds, idle=idle, out=out)
    finally:
        _cleanup_worktree(runner, checkout_path, scratch, temp_refs)

    # Execute GitHub merges: each child into its parent via merge commit, deepest first.
    # Track each PR's latest known head SHA so both linear chains and fan-out stacks wait for
    # the exact parent branch update after every child merge.
    live_sha_of: dict[int, str] = {p: str(infos[p]["headRefOid"]).lower() for p in ordered_prs}
    merged_children: list[dict[str, Any]] = []
    for child in merge_order:
        child_sha = live_sha_of[child]
        target_parent = parent_of[child]
        gh.pr_merge(repo, child, method="merge", expected_sha=child_sha, delete_branch=delete_branch)
        print(f"merge-committed child PR #{child} ({child_sha[:12]}) into #{target_parent}", file=out)
        refreshed_target = _wait_for_head_update(
            gh, repo, target_parent, live_sha_of[target_parent], sleep_fn=sleep_fn
        )
        _check_pr_ready(refreshed_target, allow_draft=allow_draft)
        live_sha_of[target_parent] = str(refreshed_target["headRefOid"]).lower()
        merged_children.append({"pr": child, "parent": target_parent, "head_sha": child_sha})

    # Squash-merge the root parent PR (now containing all children) into base.
    parent_new_sha = live_sha_of[parent_pr]
    gh.pr_merge(repo, parent_pr, method="squash", expected_sha=parent_new_sha, delete_branch=delete_branch)
    print(f"squash-merged parent PR #{parent_pr} ({parent_new_sha[:12]}) into {repo}:{base}", file=out)

    ff_ok, ff_msg = _fast_forward_checkout(runner, checkout_path, remote, base, out)
    return {
        "dry_run": False,
        "repo": repo,
        "parent_pr": parent_pr,
        "parent_final_sha": parent_new_sha,
        "merged_children": merged_children,
        "base": base,
        "fast_forwarded": ff_ok,
        "fast_forward_note": ff_msg,
    }


def _wait_for_head_update(
    gh: GhClient,
    repo: str,
    pr: int,
    old_sha: str,
    *,
    attempts: int = 5,
    delay_s: float = 1.0,
    sleep_fn: Callable[[float], None] = time.sleep,
) -> dict[str, Any]:
    info = gh.pr_view(repo, pr)
    for _ in range(attempts - 1):
        if str(info.get("headRefOid", "")).lower() != old_sha:
            return info
        sleep_fn(delay_s)
        info = gh.pr_view(repo, pr)
    if str(info.get("headRefOid", "")).lower() == old_sha:
        raise OrchError(
            f"PR #{pr} headRefOid did not advance after merging child PRs (still {old_sha})"
        )
    return info


def format_age(created_at: str, now: dt.datetime | None = None) -> str:
    if not created_at:
        return "?"
    now = now or dt.datetime.now(dt.timezone.utc)
    iso = created_at.replace("Z", "+00:00")
    try:
        created = dt.datetime.fromisoformat(iso)
    except ValueError:
        return "?"
    if created.tzinfo is None:
        created = created.replace(tzinfo=dt.timezone.utc)
    secs = max(0, int((now - created).total_seconds()))
    if secs < 60:
        return f"{secs}s"
    mins = secs // 60
    if mins < 60:
        return f"{mins}m"
    hours = mins // 60
    if hours < 48:
        rem_m = mins % 60
        return f"{hours}h{rem_m:02d}m" if rem_m else f"{hours}h"
    days = hours // 24
    rem_h = hours % 24
    return f"{days}d{rem_h}h" if rem_h else f"{days}d"


def status_prs(
    repo: str,
    *,
    base: str = "main",
    limit: int = 100,
    full_sha: bool = False,
    as_json: bool = False,
    gh: GhClient | None = None,
    runner: Runner = default_runner,
    now: dt.datetime | None = None,
    out: Any = None,
) -> list[dict[str, Any]]:
    out = out or sys.stdout
    repo = validate_repo(repo)
    gh = gh or GhClient(runner=runner)
    prs = gh.pr_list(repo, limit=limit)
    head_to_num = {str(p.get("headRefName", "")): p.get("number") for p in prs}

    rows: list[dict[str, Any]] = []
    for p in sorted(prs, key=lambda x: int(x.get("number", 0))):
        pr_base = str(p.get("baseRefName", ""))
        stacked = pr_base != base
        parent_num = head_to_num.get(pr_base) if stacked else None
        sha = str(p.get("headRefOid", ""))
        rows.append(
            {
                "number": p.get("number"),
                "head_sha": sha,
                "age": format_age(str(p.get("createdAt", "")), now=now),
                "mergeable": p.get("mergeable") or "UNKNOWN",
                "merge_state": p.get("mergeStateStatus") or "",
                "base": pr_base,
                "stacked": stacked,
                "stack_parent_pr": parent_num,
                "draft": bool(p.get("isDraft", False)),
                "head_branch": p.get("headRefName", ""),
                "title": p.get("title", ""),
            }
        )

    if as_json:
        print(json.dumps({"repo": repo, "base": base, "open_prs": rows}, indent=2), file=out)
        return rows

    if not rows:
        print(f"No open PRs in {repo}.", file=out)
        return rows

    sha_w = 40 if full_sha else 12
    headers = ("PR", "HEAD", "AGE", "MERGEABLE", "STACK", "DRAFT", "TITLE")
    table: list[tuple[str, ...]] = []
    for r in rows:
        stack_str = (
            f"stacked->#{r['stack_parent_pr']}"
            if r["stacked"] and r["stack_parent_pr"] is not None
            else (f"stacked->{r['base']}" if r["stacked"] else r["base"])
        )
        draft_str = "draft" if r["draft"] else "ready"
        title = str(r["title"])
        if len(title) > 64:
            title = title[:61] + "..."
        table.append(
            (
                f"#{r['number']}",
                str(r["head_sha"])[:sha_w],
                str(r["age"]),
                str(r["mergeable"]),
                stack_str,
                draft_str,
                title,
            )
        )

    widths = [max(len(h), *(len(row[i]) for row in table)) for i, h in enumerate(headers)]
    fmt = "  ".join(f"{{:<{w}}}" for w in widths[:-1]) + "  {}"
    print(fmt.format(*headers), file=out)
    print(fmt.format(*("-" * w for w in widths)), file=out)
    for row in table:
        print(fmt.format(*row), file=out)
    return rows


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description="Inspect and safely land GitHub PRs and PR stacks.")
    sub = ap.add_subparsers(dest="command", required=True)

    p_land = sub.add_parser("land", help="Verify, test-merge, squash-land, and fast-forward a single PR.")
    p_land.add_argument("repo", help="GitHub repository (<owner>/<repo>)")
    p_land.add_argument("pr", type=int, help="PR number")
    p_land.add_argument("expected_head_sha", help="Full 40-char expected head commit SHA")
    p_land.add_argument("--test-cmd", action="append", default=[], help="Test command to run in scratch worktree (repeatable)")
    p_land.add_argument("--checkout", help="Main checkout path (for fetch, scratch worktree, and fast-forward)")
    p_land.add_argument("--remote", default="origin", help="Git remote name (default: origin)")
    p_land.add_argument("--base", default="main", help="Target base branch (default: main)")
    p_land.add_argument("--work-dir", help="Parent directory for scratch worktrees (default: system temp)")
    p_land.add_argument("--idle", action="store_true", help="Run --test-cmd at idle CPU priority")
    p_land.add_argument("--allow-draft", action="store_true", help="Allow landing a draft PR")
    p_land.add_argument("--delete-branch", action="store_true", help="Pass --delete-branch to gh pr merge")
    p_land.add_argument("--dry-run", action="store_true", help="Verify PR SHA and print steps without mutating")

    p_stack = sub.add_parser(
        "land-stack",
        help="Merge stacked child PRs into their parent branches with merge commits, then squash-merge the parent.",
    )
    p_stack.add_argument("repo", help="GitHub repository (<owner>/<repo>)")
    p_stack.add_argument("parent_pr", type=int, help="Root parent PR targeting base (main)")
    p_stack.add_argument("child_prs", type=int, nargs="+", help="Child PRs ordered base-to-tip")
    p_stack.add_argument(
        "--expected-sha",
        action="append",
        default=[],
        help="Optional pin <pr>=<40-char-sha> (repeatable)",
    )
    p_stack.add_argument("--test-cmd", action="append", default=[], help="Test command to run on combined stack in scratch worktree")
    p_stack.add_argument("--checkout", help="Main checkout path (for fetch, scratch worktree, and fast-forward)")
    p_stack.add_argument("--remote", default="origin", help="Git remote name (default: origin)")
    p_stack.add_argument("--base", default="main", help="Target base branch (default: main)")
    p_stack.add_argument("--work-dir", help="Parent directory for scratch worktrees (default: system temp)")
    p_stack.add_argument("--idle", action="store_true", help="Run --test-cmd at idle CPU priority")
    p_stack.add_argument("--allow-draft", action="store_true", help="Allow landing draft PRs")
    p_stack.add_argument("--delete-branch", action="store_true", help="Pass --delete-branch to gh pr merge")
    p_stack.add_argument("--dry-run", action="store_true", help="Validate stack and print steps without mutating")

    p_status = sub.add_parser("status", help="List open PRs with head SHA, age, mergeability, stack status, and draft state.")
    p_status.add_argument("repo", help="GitHub repository (<owner>/<repo>)")
    p_status.add_argument("--base", default="main", help="Default branch name for stack detection (default: main)")
    p_status.add_argument("--limit", type=int, default=100, help="Max open PRs to fetch (default: 100)")
    p_status.add_argument("--full-sha", action="store_true", help="Show full 40-char SHAs in table output")
    p_status.add_argument("--json", action="store_true", help="Print machine-readable JSON")
    return ap


def main(argv: Sequence[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    try:
        if args.command == "land":
            land_pr(
                args.repo,
                args.pr,
                args.expected_head_sha,
                checkout=args.checkout,
                test_cmds=args.test_cmd,
                remote=args.remote,
                base=args.base,
                dry_run=args.dry_run,
                idle=args.idle,
                allow_draft=args.allow_draft,
                delete_branch=args.delete_branch,
                work_dir=args.work_dir,
            )
        elif args.command == "land-stack":
            pins = _parse_expected_shas(args.expected_sha)
            land_stack(
                args.repo,
                args.parent_pr,
                args.child_prs,
                expected_shas=pins,
                checkout=args.checkout,
                test_cmds=args.test_cmd,
                remote=args.remote,
                base=args.base,
                dry_run=args.dry_run,
                idle=args.idle,
                allow_draft=args.allow_draft,
                delete_branch=args.delete_branch,
                work_dir=args.work_dir,
            )
        elif args.command == "status":
            status_prs(
                args.repo,
                base=args.base,
                limit=args.limit,
                full_sha=args.full_sha,
                as_json=args.json,
            )
        else:
            ap.error(f"unknown command: {args.command}")
    except OrchError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
