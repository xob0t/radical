#!/usr/bin/env python3
"""Orchestration helper for inspecting and landing GitHub PRs and PR stacks safely.

    python -I tools/orch/merge.py status <owner/repo>
    python -I tools/orch/merge.py land <owner/repo> <pr> <expected_head_sha> [--test-cmd ...] [--checkout <path>]
    python -I tools/orch/merge.py land-stack <owner/repo> <parent_pr> <child_pr> [<child_pr> ...] \
        --expected-sha <pr>=<sha> ... [--checkout <path>]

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
import signal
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
DEFAULT_HEAD_WAIT_TIMEOUT_S = 60.0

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


def _popen_kwargs(idle: bool, new_process_group: bool) -> dict[str, Any]:
    kwargs: dict[str, Any] = {}
    if os.name == "nt":
        flags = 0
        if idle:
            flags |= getattr(subprocess, "IDLE_PRIORITY_CLASS", 0x00000040)
        if new_process_group:
            flags |= getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0x00000200)
        if flags:
            kwargs["creationflags"] = flags
    else:
        if new_process_group:
            kwargs["start_new_session"] = True
        if idle:
            kwargs["preexec_fn"] = lambda: os.nice(19)
    return kwargs


def _kill_process_tree(proc: subprocess.Popen[Any]) -> None:
    if proc.poll() is None:
        if os.name == "nt":
            try:
                subprocess.run(
                    ["taskkill", "/F", "/T", "/PID", str(proc.pid)],
                    capture_output=True,
                    timeout=15,
                    check=False,
                )
            except (OSError, subprocess.TimeoutExpired):
                pass
            if proc.poll() is None:
                try:
                    proc.kill()
                except OSError:
                    pass
        else:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except OSError:
                try:
                    proc.kill()
                except OSError:
                    pass
    try:
        proc.communicate(timeout=5)
    except (subprocess.TimeoutExpired, OSError, ValueError):
        for stream in (proc.stdout, proc.stderr):
            if stream is not None:
                try:
                    stream.close()
                except OSError:
                    pass
        try:
            proc.wait(timeout=5)
        except (subprocess.TimeoutExpired, OSError):
            pass


def default_runner(
    argv: Sequence[str] | str,
    *,
    cwd: Path | str | None = None,
    shell: bool = False,
    idle: bool = False,
    env: dict[str, str] | None = None,
    timeout: float | None = None,
    new_process_group: bool = False,
) -> CmdResult:
    kwargs = _popen_kwargs(idle=idle, new_process_group=new_process_group)
    if new_process_group or timeout is not None:
        proc = subprocess.Popen(
            argv,
            cwd=str(cwd) if cwd is not None else None,
            shell=shell,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
            **kwargs,
        )
        try:
            stdout, stderr = proc.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            _kill_process_tree(proc)
            raise
        except KeyboardInterrupt:
            _kill_process_tree(proc)
            raise
        return CmdResult(proc.returncode, stdout or "", stderr or "")

    proc_res = subprocess.run(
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
    return CmdResult(proc_res.returncode, proc_res.stdout, proc_res.stderr)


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


def _check_batch(runner: Runner, checkout: Path, base: str, fix: str | None = None) -> None:
    """Only repositories with an initialized local main batch participate."""
    if base != "main":
        return
    common = _git(runner, checkout, "rev-parse", "--path-format=absolute", "--git-common-dir")
    path = Path(common.stdout.strip()).parent / "work" / "gate-batch" / "state.json"
    try:
        blocked = json.loads(path.read_text(encoding="utf-8")).get("blocked")
    except FileNotFoundError:
        return
    except (OSError, ValueError, AttributeError) as exc:
        raise OrchError(f"Cannot read integration checkpoint {path}: {exc}") from exc
    if blocked and fix != blocked:
        raise OrchError(f"Integration batch blocked on {blocked}. Review {path} before landing more PRs. "
                        "For a corrective PR use land --batch-fix <blocked SHA>, then run batch.py --retry.")


def _check_remote_base_unchanged(
    runner: Runner,
    checkout: Path,
    remote: str,
    base: str,
    tested_base_sha: str,
) -> None:
    ref_name = f"refs/heads/{base}"
    res = _git(runner, checkout, "ls-remote", remote, ref_name)
    remote_sha: str | None = None
    for line in res.stdout.splitlines():
        parts = line.strip().split()
        if len(parts) >= 2 and parts[1] == ref_name:
            remote_sha = parts[0].lower()
            break
    if not remote_sha:
        raise OrchError(
            f"could not resolve {ref_name} on remote '{remote}' via git ls-remote before merge"
        )
    if remote_sha != tested_base_sha:
        raise OrchError(
            f"remote {remote}/{base} moved since pre-flight test-merge "
            f"(tested {tested_base_sha}, remote is now {remote_sha}); aborting merge"
        )


def _fast_forward_checkout(
    runner: Runner,
    checkout: Path,
    remote: str,
    base: str,
    out: Any,
) -> tuple[bool, str]:
    def _skip(reason: str) -> tuple[bool, str]:
        msg = f"merged; fast-forward skipped ({reason})"
        print(msg, file=out)
        return False, msg

    try:
        branch_res = _git(runner, checkout, "rev-parse", "--abbrev-ref", "HEAD", check=False)
        if branch_res.returncode != 0:
            return _skip("could not determine current branch")
        branch = branch_res.stdout.strip()
        if branch != base:
            return _skip(f"on branch '{branch}', not '{base}'")
        status_res = _git(runner, checkout, "status", "--porcelain", check=False)
        if status_res.returncode != 0 or status_res.stdout.strip():
            return _skip("working tree is not clean")
        fetch_res = _git(
            runner,
            checkout,
            "fetch",
            remote,
            f"+refs/heads/{base}:refs/remotes/{remote}/{base}",
            check=False,
        )
        if fetch_res.returncode != 0:
            detail = (fetch_res.stderr or fetch_res.stdout).strip() or f"exit code {fetch_res.returncode}"
            return _skip(f"git fetch failed: {detail}")
        ff = _git(runner, checkout, "merge", "--ff-only", f"{remote}/{base}", check=False)
        if ff.returncode != 0:
            detail = (ff.stderr or ff.stdout).strip() or f"exit code {ff.returncode}"
            return _skip(f"git merge --ff-only failed: {detail}")
        head_res = _git(runner, checkout, "rev-parse", "--short=12", "HEAD", check=False)
        new_head = head_res.stdout.strip() if head_res.returncode == 0 else "HEAD"
        msg = f"fast-forwarded {checkout} ({base}) to {new_head}"
        print(msg, file=out)
        return True, msg
    except Exception as exc:
        return _skip(str(exc))


def _run_test_commands(
    runner: Runner,
    worktree: Path,
    test_cmds: Sequence[str],
    idle: bool,
    out: Any,
    *,
    timeout_s: float | None = None,
) -> None:
    for cmd in test_cmds:
        print(f"running test command in {worktree}: {cmd}", file=out)
        try:
            res = runner(
                cmd,
                cwd=worktree,
                shell=True,
                idle=idle,
                timeout=timeout_s,
                new_process_group=True,
            )
        except subprocess.TimeoutExpired as exc:
            t_str = f"{timeout_s:g}s" if timeout_s is not None else "timeout"
            raise OrchError(f"test command timed out after {t_str}: {cmd}") from exc
        if res.stdout:
            print(res.stdout, end="" if res.stdout.endswith("\n") else "\n", file=out)
        if res.stderr:
            print(res.stderr, end="" if res.stderr.endswith("\n") else "\n", file=out)
        if res.returncode != 0:
            raise OrchError(f"test command failed with exit code {res.returncode}: {cmd}")


def _cleanup_worktree(
    runner: Runner,
    checkout: Path,
    scratch: Path | None,
    temp_refs: Sequence[str],
) -> None:
    if scratch is not None and scratch.exists():
        for attempt in range(3):
            _git(runner, checkout, "worktree", "remove", "--force", str(scratch), check=False)
            if scratch.exists():
                shutil.rmtree(scratch, ignore_errors=True)
            if not scratch.exists():
                break
            if attempt < 2:
                time.sleep(0.1)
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


def _validate_timeout(value: float | None, flag: str) -> float | None:
    if value is not None and value <= 0:
        raise OrchError(f"{flag} must be a positive number of seconds (got {value})")
    return value


def land_pr(
    repo: str,
    pr: int,
    expected_sha: str,
    *,
    checkout: str | Path | None = None,
    batch_fix: str | None = None,
    test_cmds: Sequence[str] = (),
    test_timeout_s: float | None = None,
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
    test_timeout_s = _validate_timeout(test_timeout_s, "--test-timeout")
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
    base_ref = "refs/orch/base"
    merge_cmd = gh.merge_argv(
        repo, pr, method="squash", expected_sha=expected_sha, delete_branch=delete_branch
    )

    if dry_run:
        print(f"[dry-run] PR #{pr} ({info.get('title', '')}) verified at head {expected_sha}", file=out)
        print(f"[dry-run] git -C {checkout_path} fetch --force {remote} +refs/pull/{pr}/head:{temp_ref}", file=out)
        print(f"[dry-run] git -C {checkout_path} fetch --force {remote} +refs/heads/{base}:{base_ref}", file=out)
        print(f"[dry-run] git -C {checkout_path} worktree add --detach <scratch> {base_ref}", file=out)
        print(f"[dry-run] git -C <scratch> merge --no-commit --no-ff {expected_sha}", file=out)
        for cmd in test_cmds:
            print(f"[dry-run] test-cmd (idle={idle}, timeout={test_timeout_s}): {cmd}", file=out)
        print(f"[dry-run] git -C {checkout_path} ls-remote {remote} refs/heads/{base} (verify unchanged)", file=out)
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

    temp_refs: list[str] = []
    scratch: Path | None = None
    try:
        # Force-fetch the PR ref and base branch with explicit refspecs.
        _git(runner, checkout_path, "fetch", "--force", remote, f"+refs/pull/{pr}/head:{temp_ref}")
        temp_refs.append(temp_ref)
        fetched_sha = _git(runner, checkout_path, "rev-parse", f"{temp_ref}^{{commit}}").stdout.strip().lower()
        if fetched_sha != expected_sha:
            raise OrchError(
                f"fetched refs/pull/{pr}/head ({fetched_sha}) does not match expected SHA {expected_sha}"
            )

        _git(runner, checkout_path, "fetch", "--force", remote, f"+refs/heads/{base}:{base_ref}")
        temp_refs.append(base_ref)
        tested_base_sha = _git(runner, checkout_path, "rev-parse", f"{base_ref}^{{commit}}").stdout.strip().lower()

        scratch_parent = Path(work_dir).resolve() if work_dir else None
        if scratch_parent is not None:
            scratch_parent.mkdir(parents=True, exist_ok=True)
        scratch = Path(tempfile.mkdtemp(prefix=f"orch-pr{pr}-", dir=scratch_parent))
        # git worktree add wants a non-existent or empty target; remove the empty dir created by mkdtemp
        scratch.rmdir()

        _git(runner, checkout_path, "worktree", "add", "--detach", str(scratch), tested_base_sha)
        merge_res = _git(
            runner, scratch, *GIT_TEST_IDENTITY, "merge", "--no-commit", "--no-ff", expected_sha, check=False
        )
        if merge_res.returncode != 0:
            conflicts = _conflict_files(runner, scratch)
            _git(runner, scratch, "merge", "--abort", check=False)
            if conflicts:
                file_list = "\n".join(f"  - {f}" for f in conflicts)
                raise OrchError(
                    f"test-merge of PR #{pr} onto {remote}/{base} ({tested_base_sha[:12]}) "
                    f"conflicted in {len(conflicts)} file(s):\n{file_list}"
                )
            detail = (merge_res.stderr or merge_res.stdout).strip()
            raise OrchError(f"test-merge of PR #{pr} onto {remote}/{base} failed:\n{detail}")

        print(
            f"test-merge of PR #{pr} ({expected_sha[:12]}) onto {remote}/{base} ({tested_base_sha[:12]}) succeeded cleanly",
            file=out,
        )
        if test_cmds:
            _run_test_commands(
                runner, scratch, test_cmds, idle=idle, out=out, timeout_s=test_timeout_s
            )
    finally:
        _cleanup_worktree(runner, checkout_path, scratch, temp_refs)

    _check_remote_base_unchanged(runner, checkout_path, remote, base, tested_base_sha)
    _check_batch(runner, checkout_path, base, batch_fix)
    gh.pr_merge(repo, pr, method="squash", expected_sha=expected_sha, delete_branch=delete_branch)
    print(f"squash-merged PR #{pr} ({expected_sha[:12]}) into {repo}:{base}", file=out)
    ff_ok, ff_msg = _fast_forward_checkout(runner, checkout_path, remote, base, out)
    return {
        "dry_run": False,
        "repo": repo,
        "pr": pr,
        "head_sha": expected_sha,
        "base": base,
        "tested_base_sha": tested_base_sha,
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


def _verify_parent_layer_merge(
    runner: Runner,
    checkout_path: Path,
    remote: str,
    *,
    target_parent: int,
    child: int,
    old_parent_sha: str,
    child_sha: str,
    new_parent_sha: str,
    expected_tree: str,
) -> None:
    verify_ref = f"refs/orch/verify-pr-{target_parent}"
    try:
        _git(
            runner,
            checkout_path,
            "fetch",
            "--force",
            remote,
            f"+refs/pull/{target_parent}/head:{verify_ref}",
        )
        fetched_sha = _git(
            runner, checkout_path, "rev-parse", f"{verify_ref}^{{commit}}"
        ).stdout.strip().lower()
        if fetched_sha != new_parent_sha:
            raise OrchError(
                f"parent PR #{target_parent} fetched ref ({fetched_sha}) does not match "
                f"GitHub headRefOid ({new_parent_sha}) after merging child #{child}; aborting before squash"
            )

        parents_line = _git(
            runner, checkout_path, "rev-list", "--parents", "-n", "1", new_parent_sha
        ).stdout.strip()
        tokens = [t.lower() for t in parents_line.split()]
        if (
            len(tokens) != 3
            or tokens[0] != new_parent_sha
            or tokens[1] != old_parent_sha
            or tokens[2] != child_sha
        ):
            actual_parents = tokens[1:] if len(tokens) > 1 else []
            raise OrchError(
                f"parent PR #{target_parent} head {new_parent_sha} after merging child #{child} "
                f"has unexpected parents {actual_parents} (expected ^1={old_parent_sha}, ^2={child_sha}); "
                "aborting before squash"
            )

        actual_tree = _git(
            runner, checkout_path, "rev-parse", f"{new_parent_sha}^{{tree}}"
        ).stdout.strip().lower()
        if actual_tree != expected_tree:
            raise OrchError(
                f"parent PR #{target_parent} tree {actual_tree} after merging child #{child} "
                f"does not match pre-flight tree {expected_tree}; aborting before squash"
            )
    finally:
        _git(runner, checkout_path, "update-ref", "-d", verify_ref, check=False)


def _format_stack_resume_cmd(
    *,
    repo: str,
    parent_pr: int,
    child_prs: Sequence[int],
    ordered_prs: Sequence[int],
    live_sha_of: dict[int, str],
    unpinned: bool,
    checkout_path: Path,
    checkout_was_explicit: bool,
    remote: str,
    base: str,
    test_cmds: Sequence[str],
    test_timeout_s: float | None,
    head_wait_timeout_s: float,
    idle: bool,
    allow_draft: bool,
    delete_branch: bool,
) -> str:
    argv: list[str] = [
        "python",
        "-I",
        "tools/orch/merge.py",
        "land-stack",
        repo,
        str(parent_pr),
        *(str(c) for c in child_prs),
    ]
    if unpinned:
        argv.append("--unpinned")
    else:
        for pr_num in ordered_prs:
            argv.extend(["--expected-sha", f"{pr_num}={live_sha_of[pr_num]}"])
    if checkout_was_explicit:
        argv.extend(["--checkout", str(checkout_path)])
    if remote != "origin":
        argv.extend(["--remote", remote])
    if base != "main":
        argv.extend(["--base", base])
    for cmd in test_cmds:
        argv.extend(["--test-cmd", cmd])
    if test_timeout_s is not None:
        argv.extend(["--test-timeout", f"{test_timeout_s:g}"])
    if head_wait_timeout_s != DEFAULT_HEAD_WAIT_TIMEOUT_S:
        argv.extend(["--head-wait-timeout", f"{head_wait_timeout_s:g}"])
    if idle:
        argv.append("--idle")
    if allow_draft:
        argv.append("--allow-draft")
    if delete_branch:
        argv.append("--delete-branch")
    return format_cmd(argv)


def land_stack(
    repo: str,
    parent_pr: int,
    child_prs: Sequence[int],
    *,
    expected_shas: dict[int, str] | None = None,
    unpinned: bool = False,
    checkout: str | Path | None = None,
    test_cmds: Sequence[str] = (),
    test_timeout_s: float | None = None,
    head_wait_timeout_s: float = DEFAULT_HEAD_WAIT_TIMEOUT_S,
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
    clock_fn: Callable[[], float] = time.monotonic,
    out: Any = None,
) -> dict[str, Any]:
    out = out or sys.stdout
    repo = validate_repo(repo)
    test_timeout_s = _validate_timeout(test_timeout_s, "--test-timeout")
    if head_wait_timeout_s < 0:
        raise OrchError(f"--head-wait-timeout must be >= 0 (got {head_wait_timeout_s})")
    if not child_prs:
        raise OrchError("land-stack requires at least one child PR; use 'land' for a single PR")
    ordered_prs = [parent_pr, *child_prs]
    if len(set(ordered_prs)) != len(ordered_prs):
        raise OrchError(f"duplicate PR numbers in stack: {ordered_prs}")

    pins = {
        int(pr_num): validate_sha(sha, f"--expected-sha for #{pr_num}")
        for pr_num, sha in (expected_shas or {}).items()
    }
    unknown_pins = sorted(set(pins) - set(ordered_prs))
    if unknown_pins:
        raise OrchError(
            f"--expected-sha specifies PR(s) not in stack: {', '.join(f'#{p}' for p in unknown_pins)}"
        )
    if not unpinned:
        missing_pins = [p for p in ordered_prs if p not in pins]
        if missing_pins:
            missing_str = ", ".join(f"#{p}" for p in missing_pins)
            raise OrchError(
                f"land-stack requires --expected-sha for every PR in the stack (missing: {missing_str}); "
                "pass --expected-sha <pr>=<40-char-sha> for each PR or pass --unpinned to opt out"
            )

    gh = gh or GhClient(runner=runner)

    infos: dict[int, dict[str, Any]] = {}
    already_merged_candidates: set[int] = set()
    for pr_num in ordered_prs:
        info = gh.pr_view(repo, pr_num)
        state = info.get("state")
        if pr_num == parent_pr:
            _check_pr_ready(info, allow_draft=allow_draft)
        elif state == "MERGED":
            already_merged_candidates.add(pr_num)
        else:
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

    for child in child_prs:
        if child not in already_merged_candidates and parent_of[child] in already_merged_candidates:
            raise OrchError(
                f"child PR #{child} is OPEN but its parent PR #{parent_of[child]} is already MERGED"
            )

    checkout_path = resolve_checkout(checkout, runner)
    # Merge deepest children first (reverse topological order) so each child merges into its parent's branch
    # before that parent merges into its own parent, and finally squash the root parent into base.
    merge_order = list(reversed(child_prs))
    pending_merge_order = [c for c in merge_order if c not in already_merged_candidates]
    base_ref = "refs/orch/base"

    if dry_run:
        print(f"[dry-run] validated stack in {repo} (base '{base}'):", file=out)
        print(
            f"  parent #{parent_pr}: {parent_info['headRefName']} ({parent_info['headRefOid'][:12]}) -> {base}",
            file=out,
        )
        for c in child_prs:
            ci = infos[c]
            suffix = " [already MERGED - will verify ancestor and skip]" if c in already_merged_candidates else ""
            print(
                f"  child  #{c}: {ci['headRefName']} ({ci['headRefOid'][:12]}) -> #{parent_of[c]} ({ci['baseRefName']}){suffix}",
                file=out,
            )
        print(f"[dry-run] git -C {checkout_path} fetch --force {remote} +refs/heads/{base}:{base_ref}", file=out)
        print(f"[dry-run] pre-flight layer merges + combined stack onto {base_ref} in scratch worktree", file=out)
        for cmd in test_cmds:
            print(f"[dry-run] test-cmd (idle={idle}, timeout={test_timeout_s}): {cmd}", file=out)
        for c in pending_merge_order:
            cmd = gh.merge_argv(
                repo, c, method="merge", expected_sha=str(infos[c]["headRefOid"]).lower(), delete_branch=delete_branch
            )
            print(f"[dry-run] merge child #{c} into #{parent_of[c]}: {format_cmd(cmd)}", file=out)
        print(f"[dry-run] git -C {checkout_path} ls-remote {remote} refs/heads/{base} (verify unchanged)", file=out)
        print(
            f"[dry-run] squash-merge #{parent_pr} into {base} with --squash --match-head-commit <verified_sha>",
            file=out,
        )
        print(f"[dry-run] fast-forward {checkout_path} ({base}) if clean and on '{base}'", file=out)
        return {
            "dry_run": True,
            "repo": repo,
            "parent_pr": parent_pr,
            "child_merge_order": pending_merge_order,
            "skipped_children": [c for c in merge_order if c in already_merged_candidates],
            "base": base,
        }

    # Pre-flight: force-fetch base and every PR in the stack, verify already-merged children,
    # compute expected tree for every layer merge, and test-merge the combined stack onto base + run tests.
    temp_refs: list[str] = []
    scratch: Path | None = None
    expected_layer_tree: dict[tuple[int, int], str] = {}
    skipped_children: list[dict[str, Any]] = []
    live_sha_of: dict[int, str] = {p: str(infos[p]["headRefOid"]).lower() for p in ordered_prs}

    try:
        _git(runner, checkout_path, "fetch", "--force", remote, f"+refs/heads/{base}:{base_ref}")
        temp_refs.append(base_ref)
        tested_base_sha = _git(runner, checkout_path, "rev-parse", f"{base_ref}^{{commit}}").stdout.strip().lower()

        for pr_num in ordered_prs:
            ref = f"refs/orch/pr-{pr_num}"
            _git(runner, checkout_path, "fetch", "--force", remote, f"+refs/pull/{pr_num}/head:{ref}")
            temp_refs.append(ref)
            fetched_sha = _git(runner, checkout_path, "rev-parse", f"{ref}^{{commit}}").stdout.strip().lower()
            expected = live_sha_of[pr_num]
            if fetched_sha != expected:
                raise OrchError(
                    f"fetched refs/pull/{pr_num}/head ({fetched_sha}) does not match live GitHub head {expected}"
                )

        # Verify any MERGED children are actually ancestors of their expected parent's current head.
        for child in merge_order:
            if child in already_merged_candidates:
                target_parent = parent_of[child]
                child_sha = live_sha_of[child]
                parent_sha = live_sha_of[target_parent]
                anc = _git(
                    runner, checkout_path, "merge-base", "--is-ancestor", child_sha, parent_sha, check=False
                )
                if anc.returncode != 0:
                    raise OrchError(
                        f"child PR #{child} is MERGED, but its head {child_sha} is not an ancestor "
                        f"of parent PR #{target_parent} head {parent_sha}"
                    )
                skipped_children.append({"pr": child, "parent": target_parent, "head_sha": child_sha})
                print(
                    f"skipping child PR #{child} ({child_sha[:12]}): already merged into #{target_parent}",
                    file=out,
                )

        scratch_parent = Path(work_dir).resolve() if work_dir else None
        if scratch_parent is not None:
            scratch_parent.mkdir(parents=True, exist_ok=True)
        scratch = Path(tempfile.mkdtemp(prefix=f"orch-stack-{parent_pr}-", dir=scratch_parent))
        scratch.rmdir()

        _git(runner, checkout_path, "worktree", "add", "--detach", str(scratch), tested_base_sha)

        # Simulate each pending layer merge in exact execution order to record its expected tree SHA.
        sim_head: dict[int, str] = dict(live_sha_of)
        for child in pending_merge_order:
            target_parent = parent_of[child]
            _git(runner, scratch, "checkout", "--detach", sim_head[target_parent])
            mres = _git(
                runner,
                scratch,
                *GIT_TEST_IDENTITY,
                "merge",
                "--no-ff",
                "-m",
                f"preflight merge PR #{child} into #{target_parent}",
                sim_head[child],
                check=False,
            )
            if mres.returncode != 0:
                conflicts = _conflict_files(runner, scratch)
                _git(runner, scratch, "merge", "--abort", check=False)
                if conflicts:
                    file_list = "\n".join(f"  - {f}" for f in conflicts)
                    raise OrchError(
                        f"stack pre-flight merge of PR #{child} into #{target_parent} "
                        f"conflicted in {len(conflicts)} file(s):\n{file_list}"
                    )
                detail = (mres.stderr or mres.stdout).strip()
                raise OrchError(
                    f"stack pre-flight merge of PR #{child} into #{target_parent} failed:\n{detail}"
                )
            sim_head[target_parent] = _git(runner, scratch, "rev-parse", "HEAD").stdout.strip().lower()
            expected_layer_tree[(target_parent, child)] = _git(
                runner, scratch, "rev-parse", "HEAD^{tree}"
            ).stdout.strip().lower()

        # Test-merge the combined stack onto tested_base_sha and run any test commands.
        _git(runner, scratch, "checkout", "--detach", tested_base_sha)
        base_mres = _git(
            runner,
            scratch,
            *GIT_TEST_IDENTITY,
            "merge",
            "--no-commit",
            "--no-ff",
            sim_head[parent_pr],
            check=False,
        )
        if base_mres.returncode != 0:
            conflicts = _conflict_files(runner, scratch)
            _git(runner, scratch, "merge", "--abort", check=False)
            if conflicts:
                file_list = "\n".join(f"  - {f}" for f in conflicts)
                raise OrchError(
                    f"stack pre-flight merge of {ordered_prs} onto {remote}/{base} ({tested_base_sha[:12]}) "
                    f"conflicted in {len(conflicts)} file(s):\n{file_list}"
                )
            detail = (base_mres.stderr or base_mres.stdout).strip()
            raise OrchError(
                f"stack pre-flight merge of {ordered_prs} onto {remote}/{base} failed:\n{detail}"
            )

        print(
            f"stack pre-flight merge of {ordered_prs} onto {remote}/{base} ({tested_base_sha[:12]}) succeeded cleanly",
            file=out,
        )
        if test_cmds:
            _run_test_commands(
                runner, scratch, test_cmds, idle=idle, out=out, timeout_s=test_timeout_s
            )
    finally:
        _cleanup_worktree(runner, checkout_path, scratch, temp_refs)

    # Execute GitHub merges: each pending child into its parent via merge commit, deepest first.
    merged_children: list[dict[str, Any]] = []
    try:
        for child in pending_merge_order:
            child_sha = live_sha_of[child]
            target_parent = parent_of[child]
            old_parent_sha = live_sha_of[target_parent]
            _check_batch(runner, checkout_path, base)
            gh.pr_merge(repo, child, method="merge", expected_sha=child_sha, delete_branch=delete_branch)
            merged_children.append({"pr": child, "parent": target_parent, "head_sha": child_sha})
            print(f"merge-committed child PR #{child} ({child_sha[:12]}) into #{target_parent}", file=out)

            refreshed_target = _wait_for_head_update(
                gh,
                repo,
                target_parent,
                old_parent_sha,
                timeout_s=head_wait_timeout_s,
                sleep_fn=sleep_fn,
                clock_fn=clock_fn,
            )
            _check_pr_ready(refreshed_target, allow_draft=allow_draft)
            new_parent_sha = str(refreshed_target["headRefOid"]).lower()
            _verify_parent_layer_merge(
                runner,
                checkout_path,
                remote,
                target_parent=target_parent,
                child=child,
                old_parent_sha=old_parent_sha,
                child_sha=child_sha,
                new_parent_sha=new_parent_sha,
                expected_tree=expected_layer_tree[(target_parent, child)],
            )
            live_sha_of[target_parent] = new_parent_sha

        # Verify base did not move before squashing the root parent PR into base.
        _check_remote_base_unchanged(runner, checkout_path, remote, base, tested_base_sha)
        _check_batch(runner, checkout_path, base)
        parent_new_sha = live_sha_of[parent_pr]
        gh.pr_merge(repo, parent_pr, method="squash", expected_sha=parent_new_sha, delete_branch=delete_branch)
        print(f"squash-merged parent PR #{parent_pr} ({parent_new_sha[:12]}) into {repo}:{base}", file=out)
    except OrchError as exc:
        if merged_children or skipped_children:
            merged_summary = ", ".join(
                f"#{m['pr']}->#{m['parent']} ({m['head_sha'][:12]})"
                for m in [*skipped_children, *merged_children]
            )
            resume_cmd = _format_stack_resume_cmd(
                repo=repo,
                parent_pr=parent_pr,
                child_prs=child_prs,
                ordered_prs=ordered_prs,
                live_sha_of=live_sha_of,
                unpinned=unpinned,
                checkout_path=checkout_path,
                checkout_was_explicit=checkout is not None,
                remote=remote,
                base=base,
                test_cmds=test_cmds,
                test_timeout_s=test_timeout_s,
                head_wait_timeout_s=head_wait_timeout_s,
                idle=idle,
                allow_draft=allow_draft,
                delete_branch=delete_branch,
            )
            report = (
                f"{exc}\n"
                f"already merged in stack: {merged_summary}\n"
                f"resume command: {resume_cmd}"
            )
            print(report, file=out)
            raise OrchError(report) from exc
        raise

    ff_ok, ff_msg = _fast_forward_checkout(runner, checkout_path, remote, base, out)
    return {
        "dry_run": False,
        "repo": repo,
        "parent_pr": parent_pr,
        "parent_final_sha": parent_new_sha,
        "tested_base_sha": tested_base_sha,
        "merged_children": merged_children,
        "skipped_children": skipped_children,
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
    timeout_s: float = DEFAULT_HEAD_WAIT_TIMEOUT_S,
    initial_delay_s: float = 0.5,
    max_delay_s: float = 5.0,
    sleep_fn: Callable[[float], None] = time.sleep,
    clock_fn: Callable[[], float] = time.monotonic,
) -> dict[str, Any]:
    start = clock_fn()
    slept = 0.0
    delay = max(0.05, initial_delay_s)
    info = gh.pr_view(repo, pr)
    while str(info.get("headRefOid", "")).lower() == old_sha:
        elapsed = max(clock_fn() - start, slept)
        remaining = timeout_s - elapsed
        if remaining <= 0:
            raise OrchError(
                f"PR #{pr} headRefOid did not advance after merging child PR within {timeout_s:g}s (still {old_sha})"
            )
        wait = min(delay, remaining)
        sleep_fn(wait)
        slept += wait
        delay = min(delay * 2.0, max_delay_s)
        info = gh.pr_view(repo, pr)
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
    p_land.add_argument("--test-timeout", type=float, default=None, help="Per --test-cmd timeout in seconds (default: none)")
    p_land.add_argument("--checkout", help="Main checkout path (for fetch, scratch worktree, and fast-forward)")
    p_land.add_argument("--remote", default="origin", help="Git remote name (default: origin)")
    p_land.add_argument("--base", default="main", help="Target base branch (default: main)")
    p_land.add_argument("--work-dir", help="Parent directory for scratch worktrees (default: system temp)")
    p_land.add_argument("--idle", action="store_true", help="Run --test-cmd at idle CPU priority")
    p_land.add_argument("--allow-draft", action="store_true", help="Allow landing a draft PR")
    p_land.add_argument("--delete-branch", action="store_true", help="Pass --delete-branch to gh pr merge")
    p_land.add_argument("--batch-fix", metavar="BLOCKED_SHA", help="Land a fix for this blocked integration batch")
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
        help="Required pin <pr>=<40-char-sha> for every PR in the stack (repeatable; or pass --unpinned)",
    )
    p_stack.add_argument(
        "--unpinned",
        action="store_true",
        help="Allow landing a stack without --expected-sha pins for every PR",
    )
    p_stack.add_argument("--test-cmd", action="append", default=[], help="Test command to run on combined stack in scratch worktree")
    p_stack.add_argument("--test-timeout", type=float, default=None, help="Per --test-cmd timeout in seconds (default: none)")
    p_stack.add_argument(
        "--head-wait-timeout",
        type=float,
        default=DEFAULT_HEAD_WAIT_TIMEOUT_S,
        help=f"Seconds to wait with backoff for parent head updates after each child merge (default: {DEFAULT_HEAD_WAIT_TIMEOUT_S:g})",
    )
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
                batch_fix=args.batch_fix,
                checkout=args.checkout,
                test_cmds=args.test_cmd,
                test_timeout_s=args.test_timeout,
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
                unpinned=args.unpinned,
                checkout=args.checkout,
                test_cmds=args.test_cmd,
                test_timeout_s=args.test_timeout,
                head_wait_timeout_s=args.head_wait_timeout,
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
    except KeyboardInterrupt:
        print("error: interrupted", file=sys.stderr)
        return 130
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
