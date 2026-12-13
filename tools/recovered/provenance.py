"""The digest and provenance-record primitives of tools/recovered/build.py: SHA-256 of a file, a folder tree or a list
of files, the outputs a record lists and the checks that a stage's outputs and a recover record are the ones recorded.
They read files only; which record belongs to which stage, and writing and chaining records, stay in build.py.

Each stage from recover on writes one record beside its output, and checks the chain of records before it reads its
input. A record is JSON: format, stage, the Radical API, the pack's name and content digest (pack.content_digest),
`after` (the SHA-256 of the record before it), the replacements, the toolchain files that made it (SHA-256 of their
contents), the stage's options and the SHA-256 of each output, relative to the stage's folder.

build.py re-exports every name here, so `build.<name>` keeps working for ports and tests.
"""

import hashlib
import os
from pathlib import Path, PureWindowsPath


class Refused(Exception):
    pass


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def same_path(x, y):
    return os.path.normcase(str(x)) == os.path.normcase(str(y))  # Windows paths ignore case


def is_under(path, root):
    """Whether the resolved path is inside the resolved root (not the root itself)."""
    return any(same_path(d, root) for d in Path(path).parents)


PROVENANCE = "provenance.json"
PROVENANCE_FORMAT = 1


def tree_digest(folder, pattern="*", *, exclude_dirs=()):
    """Hash matching files by relative name and content, skipping the named root directories. Missing: None."""
    folder = Path(folder)
    if not folder.is_dir():
        return None
    h = hashlib.sha256()
    excluded = tuple(folder / name for name in exclude_dirs)
    for f in sorted(folder.rglob(pattern)):
        if excluded and any(f.is_relative_to(d) for d in excluded):
            continue
        if f.is_file():
            h.update(f"{f.relative_to(folder).as_posix()}\0{sha256(f)}\n".encode("utf-8"))
    return h.hexdigest()


def files_digest(files):
    h = hashlib.sha256()
    for f in files:
        if not Path(f).is_file():
            raise Refused(f"no {f}")
        h.update(f"{Path(f).name}\0{sha256(f)}\n".encode("utf-8"))
    return h.hexdigest()


def file_or_none(f):
    return sha256(f) if Path(f).is_file() else None


def outputs(folder, rels):
    folder = Path(folder)
    return {r: sha256(folder / r) for r in sorted(rels)}


def check_outputs(rec, folder, stage, exact=None):
    """Each output the record lists must be the file it recorded; with exact (a folder and pattern), the folder must
    hold no other such file."""
    for rel, want in rec["outputs"].items():
        f = Path(folder) / rel
        try:
            r = f.resolve(strict=True)
        except OSError:
            raise Refused(f"{stage}: {f} is gone; run from {stage} on")
        if not is_under(r, Path(folder).resolve()) or not r.is_file():
            raise Refused(f"{stage}: {f} resolves to {r}, outside {folder}")
        if sha256(r) != want:
            raise Refused(f"{stage}: {f} is not the file the {stage} stage wrote; run from {stage} on")
    if exact:
        d, pattern = exact
        listed = {os.path.normcase(str(Path(folder) / r)) for r in rec["outputs"]}
        extra = [f for f in Path(d).glob(pattern) if os.path.normcase(str(f)) not in listed]
        if extra:
            raise Refused(f"{stage}: {', '.join(str(f) for f in extra)} wasn't written by the {stage} stage")


def check_recover_record(rec, pack, stage="recover"):
    """A recover record fits this pack: the same pack name, and a build the pack lists."""
    if rec.get("pack", {}).get("name") != pack.name:
        raise Refused(f"{stage}: made for the pack {rec.get('pack', {}).get('name')!r}, not {pack.name!r}")
    g = rec.get("game") or {}
    if pack.is_mono:
        files = g.get("files")
        if not isinstance(files, dict) or tuple(sorted(files.items())) not in pack.builds:
            raise Refused(f"{stage}: made from {files!r}, not a build the pack lists")
        managed_prefix = pack.managed_dir.as_posix().lower() + "/"
        pinned_dlls = {}
        for rel, want in files.items():
            low = rel.lower()
            if low.startswith(managed_prefix) and low.endswith(".dll") and "/" not in rel[len(managed_prefix):]:
                pinned_dlls[rel[len(managed_prefix):].lower()] = want
        rec_outs = rec.get("outputs") or {}
        for out_rel, out_sha in rec_outs.items():
            parts = PureWindowsPath(out_rel).parts
            if len(parts) != 2 or parts[0] != "assemblies" or not parts[1].lower().endswith(".dll"):
                raise Refused(f"{stage}: unexpected Mono recover output {out_rel!r}")
            want = pinned_dlls.get(parts[1].lower())
            if want is None:
                raise Refused(f"{stage}: staged Mono assembly {parts[1]} is not pinned in the selected build")
            if out_sha != want:
                raise Refused(f"{stage}: staged Mono assembly {parts[1]} hash does not match the selected build")
        return
    if (g.get("binary"), g.get("metadata")) not in pack.builds:
        raise Refused(f"{stage}: made from {g.get('binary')} / {g.get('metadata')}, not a build the pack lists")
