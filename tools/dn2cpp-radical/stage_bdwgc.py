#!/usr/bin/env python3
"""Stages a patched copy of third_party/bdwgc-upstream for CMake tests (gc_verify, invoke_valuetype).

Extracts the pinned upstream base commit from the dn2cpp git checkout and applies only the
third_party/bdwgc-upstream hunks of this tree's tools/dn2cpp-radical/dn2cpp-radical.patch into a
build-dir staging folder. This makes gc_verify completely independent of whether work/dn2cpp
currently has this branch's patch, main's patch, or no patch applied, without mutating work/dn2cpp.
Standalone source copies without Git metadata may be unpatched or already patched.
"""
import argparse
import io
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

import re

# The pin: tools/recovered/vita.py's DN2CPP_BASE, read rather than imported (vita.py pulls in the build tooling).
DEFAULT_BASE = re.search(r'^DN2CPP_BASE = "([0-9a-f]{40})"', (Path(__file__).resolve().parents[1] / "recovered" / "vita.py")
                         .read_text(encoding="utf-8"), re.M)[1]
PREFIX = "third_party/bdwgc-upstream/"


def extract_bdwgc_patch(patch_path: Path) -> bytes:
    """Return only unified diff sections touching third_party/bdwgc-upstream/."""
    text = patch_path.read_text(encoding="utf-8", errors="surrogateescape")
    sections = []
    cur = []
    keep = False
    for line in text.splitlines(keepends=True):
        if line.startswith("diff --git "):
            if cur and keep:
                sections.append("".join(cur))
            cur = [line]
            parts = line.split()
            keep = len(parts) >= 4 and (parts[2].startswith("a/" + PREFIX) or parts[3].startswith("b/" + PREFIX))
        else:
            cur.append(line)
    if cur and keep:
        sections.append("".join(cur))
    return "".join(sections).encode("utf-8", errors="surrogateescape")


def sync_tree(src: Path, dst: Path) -> None:
    """Copy src -> dst, overwriting files only when bytes differ so Ninja keeps valid mtimes."""
    dst.mkdir(parents=True, exist_ok=True)
    src_files = set()
    for root, _, files in os.walk(src):
        rel_root = Path(root).relative_to(src)
        (dst / rel_root).mkdir(parents=True, exist_ok=True)
        for name in files:
            rel = rel_root / name
            src_files.add(rel)
            s_path = src / rel
            d_path = dst / rel
            data = s_path.read_bytes()
            if not d_path.is_file() or d_path.read_bytes() != data:
                d_path.write_bytes(data)
    for root, dirs, files in os.walk(dst, topdown=False):
        rel_root = Path(root).relative_to(dst)
        for name in files:
            rel = rel_root / name
            if rel not in src_files:
                (dst / rel).unlink()
        for name in dirs:
            d = Path(root) / name
            if not any(d.iterdir()):
                d.rmdir()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dn2cpp", required=True, type=Path)
    ap.add_argument("--patch", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--base", default=DEFAULT_BASE)
    args = ap.parse_args()

    bdwgc_patch = extract_bdwgc_patch(args.patch)

    with tempfile.TemporaryDirectory(prefix="radical-stage-bdwgc-") as tmp:
        tmp_path = Path(tmp)
        # A worktree has a .git file. A standalone copy may be inside Radical's own checkout.
        from_git = (args.dn2cpp / ".git").exists()
        if from_git:
            chk = subprocess.run(
                ["git", "-C", str(args.dn2cpp), "rev-parse", "--verify", f"{args.base}^{{commit}}"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            if chk.returncode != 0:
                sys.stderr.write(f"stage_bdwgc: cannot resolve pinned commit {args.base} in {args.dn2cpp}. "
                                 "Fetch the pinned dn2cpp history and retry.\n")
                return 1
            arch = subprocess.run(
                ["git", "-C", str(args.dn2cpp), "archive", "--format=tar", args.base, PREFIX.rstrip("/")],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                check=True,
            )
            with tarfile.open(fileobj=io.BytesIO(arch.stdout), mode="r:") as tf:
                tf.extractall(tmp_path)
        else:
            src_bdwgc = args.dn2cpp / "third_party" / "bdwgc-upstream"
            if not (src_bdwgc / "extra" / "gc.c").is_file():
                sys.stderr.write(f"stage_bdwgc: missing {src_bdwgc / 'extra' / 'gc.c'}\n")
                return 1
            shutil.copytree(src_bdwgc, tmp_path / "third_party" / "bdwgc-upstream")

        if bdwgc_patch:
            patch_file = tmp_path / "bdwgc.patch"
            patch_file.write_bytes(bdwgc_patch)
            need_apply = True
            # In a temporary folder under a checkout, git apply otherwise skips paths outside its prefix.
            apply_env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(tmp_path.parent))
            if not from_git:
                rev = subprocess.run(
                    ["git", "apply", "--check", "--reverse", str(patch_file)],
                    cwd=tmp_path,
                    env=apply_env,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                if rev.returncode == 0:
                    need_apply = False
            if need_apply:
                res = subprocess.run(
                    ["git", "apply", "--whitespace=nowarn", str(patch_file)],
                    cwd=tmp_path,
                    env=apply_env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                )
                if res.returncode != 0:
                    sys.stderr.write(res.stderr.decode("utf-8", errors="replace"))
                    return res.returncode

        sync_tree(tmp_path / "third_party" / "bdwgc-upstream", args.out / "third_party" / "bdwgc-upstream")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
