"""Runs a Radical VPK on a PS Vita console and fetches what it wrote: the console's counterpart of
tools/recovered/vita_emu.sh (a game) and tools/vita-engine/emu.sh (the engine probes).

    python -I tools/vita-console/run.py --host <ip> game --vpk <file> --out <dir> [--frames N] [--seconds S]
        [--env RADICAL_NAME=value]... [--input <script>] [--system-language LANG | --no-system-language]
        [--clear-saves] [--real-saves] [--clear-real-saves] [--save-backup-dir <dir>] [--keep-cache]
        [--deploy auto|full|none] [--no-install] [--window FIRST-LAST] [--stall-ms 50]
        [--expect-build-id ID] [--expect-data-sha HEX] [--expect-shader-sha HEX] [--screen off|on]
    python -I tools/vita-console/run.py --host <ip>[,<ip2>...] ab --vpk <file> --out <dir>
        --env-a RADICAL_NAME=value [--env-a ...] --env-b RADICAL_NAME=value [--env-b ...]
        [--env RADICAL_NAME=value ...] [--label-a A] [--label-b B] [--frames N] [--seconds S]
        [--input <script>] [--system-language LANG | --no-system-language]
        [--clear-saves] [--real-saves] [--save-backup-dir <dir>] [--keep-cache]
        [--deploy auto|full|none] [--no-install]
        [--order auto|abba|baab|ab|ba] [--pairs 2] [--window FIRST-LAST] [--stall-ms 50]
        [--expect-build-id ID] [--expect-data-sha HEX] [--expect-shader-sha HEX]
        [--allow-stage-diff] [--allow-data-diff] [--wait SECONDS] [--holder "<you>: <purpose>"] [--screen off|on]
    python -I tools/vita-console/run.py --host <ip> probes --vpk <file> --out <dir> [--seconds S] [--keep-cache]
        [--texture-pack <console manifest path> --texture-pack-sha256 <hex>] [--no-install] [--screen off|on]
    python -I tools/vita-console/run.py --host <ip> restore-saves <backup-dir> [--product <name>] [--clear-existing]

The host is given, with no default, and must be a console the local config lists (docs/local-config.md), and every
console connection runs inside that console's own lock (Radical's `tools/vita-console/lock.py run vita-device ...`,
started with device.wrapper_env(host); tools/vita-console/device.py checks the receipt before every connection).
Publishing staged data takes the same lock, so nothing a run reads changes under it. Before anything else a run
settles what earlier runs and stagings left (device.settle_runs, device.reconcile). It writes a run marker for the
title before it launches it, and removes it only once the title is seen quit, also when the run fails or its
connection breaks; a marker left blocks publishing until it is settled.

Deploy (--deploy auto, the default for game and ab):
- Compares every non-eboot entry of the VPK (sce_sys/*, radical-game.txt, shader-cache.bin, cg/*, ...) against what
  is installed in ux0:app/<TITLE>/ (names, sizes, and SHA-256 hashes over FTP, ignoring only the exact known Vita
  promoter files unless present in the VPK).
- If all non-eboot entries match: uploads eboot.bin to a temporary name, reads back its full SHA-256, and swaps it
  into place with a recoverable rename keeping the old eboot.bin as a backup until confirmed (or skips upload
  completely when eboot.bin already matches by size and SHA-256). On any error, restores the backup and falls back
  to a full promoter install.
- If anything else differs, is missing, or is extra: falls back to a full vitacompanion promoter install.
- --deploy full forces a full promoter install; --no-install / --deploy none skips deploy.

ab:
- Deploys or verifies the VPK once per console, checks build ID, staged data pack SHA, and shader cache hash before
  the first run (stopping on any mismatch, including cross-console mismatches), then interleaves A/B runs in separate
  processes switching state only via run.txt (--env) with no reinstall.
- With two (or more) hosts (--host ip1,ip2 or repeated --host), runs each console in parallel under its own lock
  (A/B on the first, B/A on the second), falls back to the free console alone if one is busy, compares each console
  only against itself, and combines the within-device deltas.
- Records per-run frames.tsv metrics (p50/p90 work_ms, fps, stalls; stutter: dropped frames a minute, 1% low, the
  longest frame, from tools/frames.py) and phase timings (lock wait, deploy, boot to
  frame 0, scene warp, measurement window).

The screen (--screen off, the default; docs/vita-console.md, "The screen"): a game run's run.txt gets
RADICAL_VITA_SCREEN=off before the --env lines (so an --env RADICAL_VITA_SCREEN=on still wins), and the game host shows
black while it renders and paces as with the screen on; screenshots (RADICAL_RENDER_SHOT) read the back buffer and are
unchanged. After every run, and after the console agent answers, the display is turned off (the next button press turns it
on). --screen on leaves the screen as it was: the game draws, and the display stays on.

probes: the engine probe VPK (hosts/vita/vita.cmake, RDCL00010). ux0:data/radical-engine/ is emptied (but its
shader-cache with --keep-cache); with --texture-pack, ux0:radical-data/texture-pack.request names that manifest and
its SHA-256 for the probe's texture-pack check, and is removed after the run. Passes on "RESULT PASS" in log.txt.
"""

import argparse
import csv
import ftplib
import hashlib
import json
import os
import posixpath
import re
import secrets
import shutil
import signal
import struct
import subprocess
import sys
import time
import zipfile
from dataclasses import dataclass, field
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import device  # noqa: E402

sys.path.insert(0, str(HERE.parent))
import frames as frames_tsv  # noqa: E402  (tools/frames.py: the stutter figures)

PROBE_TITLE = "RDCL00010"
PROBE_OUT = "ux0:data/radical-engine"
PROBE_REQUEST = "ux0:radical-data/texture-pack.request"
REAL_SAVES_ROOT = "ux0:data/radical"
SANDBOX_SAVES_ROOT = "ux0:data/radical-test"
BACKUP_MANIFEST = "backup-manifest.json"
MANIFEST_MAX_BYTES = 64 << 20        # runtime/render/texture_pack.cpp & hosts/vita/main.cpp: 64 MiB limit
PROBE_MANIFEST_MAX_BYTES = MANIFEST_MAX_BYTES
PROBE_REQUEST_MAX_BYTES = 399        # hosts/vita/main.cpp: char buf[400], fread(..., sizeof buf - 1, ...)
EBOOT_MAX_BYTES = 256 << 20          # safety cap for streaming eboot.bin hash over FTP
SHADER_CACHE_MAX_BYTES = 64 << 20    # safety cap for streaming shader-cache.bin hash over FTP
DEFAULT_WINDOW_MARKER = r"\bframes=(\d+)-(\d+)\b"
DEFAULT_STALL_MS = 50.0
# Exact set of files Vita's promoter (ScePromoterUtil) generates inside ux0:app/<TITLE>/ during VPK install.
# Never exempt whole directories so unexpected files under sce_sys/package/ or sce_pfs/ still trigger full install.
PROMOTER_FILES = frozenset((
    "sce_sys/package/head.bin",
    "sce_sys/package/work.bin",
    "sce_sys/package/stat.bin",
    "sce_sys/package/tail.bin",
    "sce_sys/package/temp.bin",
    "sce_sys/package/body.bin",
    "sce_sys/package/cert.bin",
    "sce_sys/keystone",
    "sce_sys/clearsign",
    "sce_pfs/files.db",
    "sce_pfs/unicv.db",
))
STAGE_META_FILES = frozenset((
    ".radical-stage",
    ".radical-stage.json",
    ".radical-stager",
    ".radical-retired",
))
STAGE_HASH_SMALL_BYTES = 4096        # always content-hash tiny staged files against .radical-stage.json
CLEANUP_WAIT_SECONDS = 45.0          # wait for worker quit/run.txt cleanup + lock release before escalating to kill
NON_READY_WAIT_SECONDS = 3.0         # grace period for a worker that may have just acquired its lock
LOCK_NOT_TAKEN = 75
DEFAULT_SYSTEM_LANGUAGE = "English"
SCREEN_OFF_ENV = "RADICAL_VITA_SCREEN=off"  # run.txt env line for --screen off (hosts/vita: the game shows black)
# UnityEngine.SystemLanguage names (runtime/core/language.h).
UNITY_SYSTEM_LANGUAGES = (
    "Afrikaans", "Arabic", "Basque", "Belarusian", "Bulgarian", "Catalan", "Chinese", "Czech",
    "Danish", "Dutch", "English", "Estonian", "Faroese", "Finnish", "French", "German",
    "Greek", "Hebrew", "Hungarian", "Icelandic", "Indonesian", "Italian", "Japanese",
    "Korean", "Latvian", "Lithuanian", "Norwegian", "Polish", "Portuguese", "Romanian",
    "Russian", "SerboCroatian", "Slovak", "Slovenian", "Spanish", "Swedish", "Thai",
    "Turkish", "Ukrainian", "Vietnamese", "ChineseSimplified", "ChineseTraditional", "Hindi",
    "Unknown",
)
_SYSTEM_LANGUAGE_BY_LOWER = {name.lower(): name for name in UNITY_SYSTEM_LANGUAGES}


def resolve_system_language(env_list, system_language=DEFAULT_SYSTEM_LANGUAGE, no_system_language=False):
    """Returns the canonical Unity SystemLanguage name to inject into run.txt as RADICAL_SYSTEM_LANGUAGE, or None
    when disabled (--no-system-language / 'none' / 'system' / 'off' / '') or when the caller already passed an
    explicit RADICAL_SYSTEM_LANGUAGE=... in --env/--env-a/--env-b."""
    if no_system_language:
        chosen = None
    else:
        raw = (system_language or "").strip()
        low = raw.lower()
        if low in ("", "none", "system", "off"):
            chosen = None
        else:
            chosen = _SYSTEM_LANGUAGE_BY_LOWER.get(low)
            if chosen is None:
                raise ValueError(
                    f"invalid --system-language {system_language!r}: expected a Unity SystemLanguage name "
                    "(e.g. English, Japanese, Russian) or 'none'/'system'"
                )
    if any(e.startswith("RADICAL_SYSTEM_LANGUAGE=") for e in (env_list or ())):
        return None
    return chosen


@dataclass
class VpkMeta:
    path: str
    title_id: str
    cfg: dict
    cfg_envs: list = field(default_factory=list)      # all `env NAME=VAL` lines from radical-game.txt in order
    entries: dict = field(default_factory=dict)       # rel_lower -> (rel, size, sha256)
    non_eboot: dict = field(default_factory=dict)     # rel_lower -> (rel, size, sha256)
    eboot_name: str = ""
    eboot_size: int = 0
    eboot_sha256: str = ""
    has_eboot: bool = False
    shader_cache_size: int = 0
    shader_cache_sha256: str = ""
    has_shader_cache: bool = False
    radical_game_sha256: str = ""
    build_id: str = ""
    build_info: dict = field(default_factory=dict)


def _sha256_stream(fh):
    h = hashlib.sha256()
    total = 0
    while chunk := fh.read(1 << 20):
        total += len(chunk)
        h.update(chunk)
    return total, h.hexdigest()


def _safe_zip_rel(name):
    rel = name.replace("\\", "/").lstrip("/")
    if not rel or rel.endswith("/"):
        return None
    parts = rel.split("/")
    if not all(device.plain_name(p) for p in parts):
        raise device.Failed(f"VPK entry has an unsafe path: {name!r}")
    return "/".join(parts)


def _load_adjacent_build_info(vpk_path, zf):
    if "build-info.json" in zf.namelist():
        try:
            data = json.loads(zf.read("build-info.json").decode("utf-8"))
            if isinstance(data, dict):
                return data
        except (ValueError, UnicodeDecodeError):
            pass
    p = Path(vpk_path).resolve()
    for cand in (p.parent / "build-info.json", p.parent.parent / "package" / "build-info.json"):
        if cand.is_file():
            try:
                data = json.loads(cand.read_text(encoding="utf-8"))
                if isinstance(data, dict):
                    return data
            except (OSError, ValueError):
                pass
    return {}


def vpk_info(vpk):
    with zipfile.ZipFile(vpk) as z:
        sfo = z.read("sce_sys/param.sfo")
        tid = ""
        if sfo[:4] == b"\0PSF":
            keys, data, count = struct.unpack_from("<III", sfo, 8)
            for i in range(count):
                koff, fmt, length, _, doff = struct.unpack_from("<HHIII", sfo, 20 + 16 * i)
                key = sfo[keys + koff:sfo.index(b"\0", keys + koff)]
                if key == b"TITLE_ID" and fmt == 0x0204:
                    tid = sfo[data + doff:data + doff + length].rstrip(b"\0").decode("ascii", "replace")
        cfg = {}
        if "radical-game.txt" in z.namelist():
            for line in z.read("radical-game.txt").decode("utf-8", "replace").splitlines():
                if line and not line.startswith("#") and " " in line:
                    k, v = line.split(None, 1)
                    cfg[k] = v.strip()
        if not re.fullmatch(r"[A-Z]{4}[0-9]{5}", tid):
            sys.exit(f"{vpk}: param.sfo has no TITLE_ID of four capital letters and five digits")
        return tid, cfg


def inspect_vpk(vpk):
    """Reads TITLE_ID, radical-game.txt, and SHA-256 of every file inside the VPK."""
    title_id, cfg = vpk_info(vpk)
    cfg_envs = []
    entries = {}
    with zipfile.ZipFile(vpk) as z:
        if "radical-game.txt" in z.namelist():
            for line in z.read("radical-game.txt").decode("utf-8", "replace").splitlines():
                line = line.strip()
                if line and not line.startswith("#") and " " in line:
                    k, v = line.split(None, 1)
                    if k == "env":
                        cfg_envs.append(v.strip())
        for info in z.infolist():
            if info.is_dir():
                continue
            rel = _safe_zip_rel(info.filename)
            if rel is None:
                continue
            low = rel.lower()
            if low in entries:
                raise device.Failed(f"{vpk}: duplicate case-insensitive VPK entry {rel!r} and {entries[low][0]!r}")
            with z.open(info, "r") as fh:
                sz, digest = _sha256_stream(fh)
            entries[low] = (rel, sz, digest)
        build_info = _load_adjacent_build_info(vpk, z)

    non_eboot = {k: v for k, v in entries.items() if k != "eboot.bin"}
    eboot = entries.get("eboot.bin")
    sc = entries.get("shader-cache.bin")
    rg = entries.get("radical-game.txt")
    if eboot:
        build_id = f"{title_id}:{eboot[2][:16]}"
    else:
        h = hashlib.sha256()
        for k in sorted(entries):
            h.update(f"{k}\0{entries[k][2]}\n".encode("utf-8"))
        build_id = f"{title_id}:{h.hexdigest()[:16]}"

    return VpkMeta(
        path=str(vpk),
        title_id=title_id,
        cfg=cfg,
        cfg_envs=cfg_envs,
        entries=entries,
        non_eboot=non_eboot,
        eboot_name=eboot[0] if eboot else "",
        eboot_size=eboot[1] if eboot else 0,
        eboot_sha256=eboot[2] if eboot else "",
        has_eboot=eboot is not None,
        shader_cache_size=sc[1] if sc else 0,
        shader_cache_sha256=sc[2] if sc else "",
        has_shader_cache=sc is not None,
        radical_game_sha256=rg[2] if rg else "",
        build_id=build_id,
        build_info=build_info,
    )


def app_running(c, title):
    """True/False from perf's "app:" line, None if it can't tell."""
    try:
        out = c.cmd("perf", timeout=3)
    except OSError:
        return None, ""
    m = re.search(r"^app:\s*(.*)$", out, re.M)
    if not m:
        return None, out
    return (m.group(1).strip() not in ("none", "")), out


def plain_entries(folder, entries):
    """A listing's entries, once every name is checked (device.plain_name): nothing is removed or written for a
    listing with a name that could reach outside the folder."""
    bad = [n for n, _, _ in entries if not device.plain_name(n)]
    if bad:
        raise device.Failed(f"{folder}: the listing has names that aren't plain: {bad[:5]!r}")
    return entries


def empty_folder(c, folder, keep=()):
    entries = c.listing(folder)
    if entries is None:
        c.mkdirs(folder)
        return
    for name, is_dir, _ in plain_entries(folder, entries):
        if name in keep:
            continue
        p = f"{folder}/{name}"
        c.remove_tree(p) if is_dir else c.remove(p)


def fetch_folder(c, folder, dest, skip=()):
    dest.mkdir(parents=True, exist_ok=True)
    for name, is_dir, _ in plain_entries(folder, c.listing(folder) or []):
        if name in skip:
            continue
        if is_dir:
            fetch_folder(c, f"{folder}/{name}", dest / name)
        else:
            (dest / name).write_bytes(c.get(f"{folder}/{name}"))


def saves_folder(log_text):
    """The game's own save folder, as the host logged it ("persistentDataPath <base>/<product> (there); "
    "temporaryCachePath <base>/<product>/temp (there); dataPath ..."), or None. Accepts real saves directly under
    ux0:data/radical/<product>, sandboxed saves under ux0:data/radical-test/.../<product>, and call-harness sandboxes
    under ux0:data/radical-game/<title>/sandbox/<product>."""
    m = re.search(
        r"persistentDataPath (?P<path>ux0:data/"
        r"(?:radical"
        r"|radical-test(?:/[A-Za-z0-9_.-]+)*"
        r"|radical-game/(?P<title>[^\r\n/\\]+)/sandbox)"
        r"/(?P<product>[^\r\n/\\]+)) \((?:there|MISSING)\); "
        r"temporaryCachePath (?P=path)/temp \((?:there|MISSING)\); dataPath ",
        log_text,
    )
    if not m or not device.plain_name(m.group("product")):
        return None
    if m.group("title") is not None and not device.plain_name(m.group("title")):
        return None
    path = m.group("path")
    parts = path.split(":", 1)[1].split("/")
    if not all(device.plain_name(p) for p in parts):
        return None
    return path


@dataclass(frozen=True)
class SaveMode:
    sandbox_root: str | None   # None when using real saves under ux0:data/radical/
    use_real: bool
    clear_sandbox: bool
    clear_real: bool


def default_save_backup_root(out_dir, explicit=None):
    """Where pre-run backups of ux0:data/radical/ are stored: explicit dir if given, else <work>/save-backups when
    out_dir sits inside a `work` directory, else <out_dir>/save-backups."""
    if explicit:
        return Path(explicit)
    cur = Path(out_dir).resolve()
    for cand in (cur, *cur.parents[:6]):
        if cand.name.lower() == "work":
            return cand / "save-backups"
    return cur / "save-backups"


def resolve_save_mode(title_id, env_list, clear_saves=False, real_saves=False, clear_real_saves=False):
    """Resolves save sandboxing and clearing rules for a console run.
    - By default, runs use a sandboxed save root (ux0:data/radical-test/<title_id>, or
      ux0:data/radical-game/<title_id>/sandbox when RADICAL_TEST_CALLS is set) so real saves under
      ux0:data/radical/ are never touched.
    - --clear-saves clears only the sandbox folder (never writes clear_saves 1 for ux0:data/radical/).
    - --real-saves opts into ux0:data/radical/ (still backed up before launch) without clearing it.
    - --clear-real-saves explicitly opts into clearing ux0:data/radical/<product> (backed up before launch)."""
    if not device.plain_name(title_id or ""):
        raise device.Failed(f"unsafe title_id for sandbox save root: {title_id!r}")
    if clear_saves and clear_real_saves:
        raise device.Failed("--clear-saves and --clear-real-saves cannot be combined")
    if clear_saves and real_saves:
        raise device.Failed(
            "--clear-saves only clears the sandbox; to clear real saves under ux0:data/radical/, "
            "pass --clear-real-saves explicitly"
        )
    merged = _env_list_to_dict(env_list)
    has_test_calls = bool((merged.get("RADICAL_TEST_CALLS") or "").strip())
    if has_test_calls and (real_saves or clear_real_saves):
        raise device.Failed(
            "RADICAL_TEST_CALLS requires sandboxed saves and cannot be combined with --real-saves or --clear-real-saves"
        )
    if real_saves or clear_real_saves:
        return SaveMode(sandbox_root=None, use_real=True, clear_sandbox=False, clear_real=bool(clear_real_saves))
    sandbox_root = (
        f"ux0:data/radical-game/{title_id}/sandbox"
        if has_test_calls else f"{SANDBOX_SAVES_ROOT}/{title_id}"
    )
    return SaveMode(sandbox_root=sandbox_root, use_real=False, clear_sandbox=bool(clear_saves), clear_real=False)


def backup_real_saves(c, backup_root, title_id="", reason=""):
    """Pulls every file under ux0:data/radical/ on `c` into a timestamped backup folder under `backup_root` with a
    SHA-256 manifest. Aborts the run (raises device.Failed) if listing or downloading any file fails."""
    try:
        tree = list_tree(c, REAL_SAVES_ROOT)
    except Exception as e:
        raise device.Failed(
            f"{c.host}: could not inspect real saves at {REAL_SAVES_ROOT} before run ({e}); aborting"
        ) from None

    if tree is None or not tree:
        print(
            f"saves backup: {REAL_SAVES_ROOT} is {'absent' if tree is None else 'empty'} on {c.host}; nothing to back up",
            flush=True,
        )
        return {
            "backup_dir": None,
            "file_count": 0,
            "total_bytes": 0,
            "remote_root": REAL_SAVES_ROOT,
            "present": tree is not None,
        }

    backup_root = Path(backup_root)
    backup_root.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    tok = secrets.token_hex(3)
    final_dir = backup_root / f"{stamp}-{_host_slug(c.host)}-{tok}"
    tmp_dir = backup_root / f".tmp-{final_dir.name}"
    tmp_dir.mkdir(parents=True, exist_ok=False)

    records = []
    total_bytes = 0
    try:
        for low in sorted(tree):
            rel, expected_sz = tree[low]
            parts = rel.split("/")
            if not parts or not all(device.plain_name(p) for p in parts):
                raise device.Failed(f"unsafe path in {REAL_SAVES_ROOT}: {rel!r}")
            remote_path = f"{REAL_SAVES_ROOT}/{rel}"
            data = c.get(remote_path)
            if expected_sz > 0 and len(data) != expected_sz:
                raise device.Failed(
                    f"truncated download for {remote_path}: got {len(data)} bytes, expected {expected_sz}"
                )
            local_path = tmp_dir.joinpath(*parts)
            local_path.parent.mkdir(parents=True, exist_ok=True)
            local_path.write_bytes(data)
            sha = hashlib.sha256(data).hexdigest()
            records.append({"rel": rel, "size": len(data), "sha256": sha})
            total_bytes += len(data)

        manifest = {
            "version": 1,
            "host": c.host,
            "title_id": title_id,
            "reason": reason,
            "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "remote_root": REAL_SAVES_ROOT,
            "file_count": len(records),
            "total_bytes": total_bytes,
            "files": records,
        }
        (tmp_dir / BACKUP_MANIFEST).write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        os.rename(tmp_dir, final_dir)
    except Exception as e:
        shutil.rmtree(tmp_dir, ignore_errors=True)
        if isinstance(e, device.Failed):
            raise device.Failed(f"{c.host}: real saves backup failed ({e}); aborting") from None
        raise device.Failed(f"{c.host}: failed to back up real saves from {REAL_SAVES_ROOT} ({e}); aborting") from None

    print(
        f"saves backup: pulled {len(records)} file(s) ({total_bytes} bytes) from {REAL_SAVES_ROOT} to {final_dir}",
        flush=True,
    )
    return {
        "backup_dir": str(final_dir),
        "file_count": len(records),
        "total_bytes": total_bytes,
        "remote_root": REAL_SAVES_ROOT,
        "present": True,
    }


def _collect_restore_files(backup_dir, product=None):
    """Validates `backup_dir` and returns [(rel_under_radical, local_path, expected_sha256)] to restore into
    ux0:data/radical/<rel>. Verifies manifest SHA-256s when backup-manifest.json is present."""
    backup_dir = Path(backup_dir)
    if not backup_dir.is_dir():
        raise device.Failed(f"backup folder does not exist: {backup_dir}")
    if product is not None and not device.plain_name(product):
        raise device.Failed(f"invalid --product name: {product!r}")

    manifest_path = backup_dir / BACKUP_MANIFEST
    items = []
    if manifest_path.is_file():
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as e:
            raise device.Failed(f"{manifest_path} is unreadable: {e}") from None
        files_list = manifest.get("files") if isinstance(manifest, dict) else None
        if not isinstance(files_list, list):
            raise device.Failed(f"{manifest_path} is malformed (missing 'files' list)")
        for entry in files_list:
            if (not isinstance(entry, dict) or not isinstance(entry.get("rel"), str)
                    or not isinstance(entry.get("sha256"), str)):
                raise device.Failed(f"{manifest_path} contains a malformed file entry: {entry!r}")
            rel = entry["rel"].replace("\\", "/").lstrip("/")
            parts = rel.split("/")
            if len(parts) < 2 or not all(device.plain_name(p) for p in parts):
                raise device.Failed(f"{manifest_path} contains an unsafe save path: {rel!r}")
            if product is not None and parts[0] != product:
                continue
            local_path = backup_dir.joinpath(*parts)
            if local_path.is_symlink() or not local_path.is_file():
                raise device.Failed(f"backup file missing on disk: {local_path}")
            got_sha = hashlib.sha256(local_path.read_bytes()).hexdigest()
            if got_sha != entry["sha256"].lower():
                raise device.Failed(
                    f"backup file corrupted ({rel}): SHA-256 {got_sha[:12]} != manifest {entry['sha256'][:12]}"
                )
            items.append((rel, local_path, got_sha))
        if not items:
            if product is not None:
                raise device.Failed(f"backup {backup_dir} has no files for product {product!r}")
            raise device.Failed(f"backup {backup_dir} contains no files to restore")
        return items

    # Manifestless folder (e.g. a manual backup).
    if product is not None:
        sub = backup_dir / product
        root = sub if sub.is_dir() else backup_dir
        prefix = product
        for p in sorted(root.rglob("*")):
            if p.is_symlink() or not p.is_file():
                continue
            rel_parts = p.relative_to(root).parts
            if not rel_parts or not all(device.plain_name(part) for part in rel_parts):
                raise device.Failed(f"unsafe path in backup folder: {p}")
            rel = "/".join((prefix, *rel_parts))
            items.append((rel, p, hashlib.sha256(p.read_bytes()).hexdigest()))
    else:
        for child in sorted(backup_dir.iterdir()):
            if child.name == BACKUP_MANIFEST:
                continue
            if not child.is_dir():
                raise device.Failed(
                    f"{backup_dir} has top-level file {child.name!r} and no {BACKUP_MANIFEST}; "
                    "pass --product <name> to restore into ux0:data/radical/<name>/"
                )
            if not device.plain_name(child.name):
                raise device.Failed(f"unsafe product folder name in backup: {child.name!r}")
            for p in sorted(child.rglob("*")):
                if p.is_symlink() or not p.is_file():
                    continue
                rel_parts = p.relative_to(backup_dir).parts
                if len(rel_parts) < 2 or not all(device.plain_name(part) for part in rel_parts):
                    raise device.Failed(f"unsafe path in backup folder: {p}")
                rel = "/".join(rel_parts)
                items.append((rel, p, hashlib.sha256(p.read_bytes()).hexdigest()))
    if not items:
        raise device.Failed(f"backup {backup_dir} contains no files to restore")
    return items


def restore_saves(c, backup_dir, product=None, clear_existing=False, pre_backup_root=None):
    """Restores real saves from `backup_dir` into ux0:data/radical/<product>/... on `c`.
    Verifies local backup files before touching the console, stops running apps, takes a safety backup of any
    current ux0:data/radical/ contents first, uploads files, and verifies read-back SHA-256 for every file."""
    backup_dir = Path(backup_dir)
    items = _collect_restore_files(backup_dir, product=product)
    products = sorted({rel.split("/", 1)[0] for rel, _, _ in items})

    _ensure_apps_stopped(c)
    pre_root = Path(pre_backup_root) if pre_backup_root else (backup_dir.resolve().parent / "pre-restore-backups")
    pre_backup = backup_real_saves(c, pre_root, title_id="restore", reason="pre-restore")

    if clear_existing:
        for prod in products:
            empty_folder(c, f"{REAL_SAVES_ROOT}/{prod}")

    total_bytes = 0
    for rel, local_path, want_sha in items:
        remote_path = f"{REAL_SAVES_ROOT}/{rel}"
        remote_parent = posixpath.dirname(remote_path)
        c.mkdirs(remote_parent)
        data = local_path.read_bytes()
        if hasattr(c, "put"):
            c.put(str(local_path), remote_path)
        else:
            c.put_bytes(data, remote_path)
        got = c.get(remote_path)
        got_sha = hashlib.sha256(got).hexdigest()
        if got_sha != want_sha:
            raise device.Failed(
                f"{c.host}: restored file verification failed for {remote_path} "
                f"(SHA-256 {got_sha[:12]} != backup {want_sha[:12]})"
            )
        total_bytes += len(data)

    print(
        f"saves restore: restored {len(items)} file(s) ({total_bytes} bytes) for {', '.join(products)} "
        f"to {REAL_SAVES_ROOT} on {c.host}",
        flush=True,
    )
    return {
        "products": products,
        "file_count": len(items),
        "total_bytes": total_bytes,
        "pre_backup_dir": pre_backup["backup_dir"],
    }


def _is_aborted(abort_path):
    return bool(abort_path and Path(abort_path).is_file())


def _sleep_cancelable(seconds, abort_path=None):
    if not abort_path:
        time.sleep(seconds)
        return False
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if _is_aborted(abort_path):
            return True
        time.sleep(min(0.25, max(0.0, end - time.monotonic())))
    return _is_aborted(abort_path)


def launch_and_wait(c, title, log_path, marker_re, seconds, perf_log, abort_path=None):
    """Launches title and waits for its log's marker (or abort_path). The caller has written the run marker
    (device.mark_run) and ends the run with device.end_run, however this ends."""
    if _is_aborted(abort_path):
        return None, 0.0, "aborted"
    c.cmd("quit all", timeout=5)
    if _sleep_cancelable(2, abort_path):
        return None, 0.0, "aborted"
    c.awake()  # the display back on (an earlier run's rest() turned it off): the system pauses an app while it is off
    t_launch = time.time()
    reply = c.cmd(f"launch {title}", timeout=5)
    print(f"launch {title}: {reply}", flush=True)
    seen_running, gone_polls, last_perf, data, lost = False, 0, 0.0, None, 0
    while time.time() - t_launch < seconds:
        if _is_aborted(abort_path):
            return data, time.time() - t_launch, "aborted"
        c.awake()
        now = time.time()
        if now - last_perf >= 10:
            last_perf = now
            running, out = app_running(c, title)
            perf_log.write(f"== {now - t_launch:.0f} s\n{out}\n")
            perf_log.flush()
            if running:
                seen_running, gone_polls = True, 0
            elif running is False and seen_running:
                gone_polls += 1
        try:
            data = c.get_or_none(log_path)
            lost = 0
        except device.LOST as e:
            # The console's FTP server drops a connection now and then: a new one carries on.
            lost += 1
            c.close()
            if lost >= 10:
                raise device.Failed(f"FTP to {c.host} failed 10 times in a row while the run went ({e!r})")
            if _sleep_cancelable(3, abort_path):
                return data, time.time() - t_launch, "aborted"
            continue
        if data is not None and re.search(marker_re, data):
            return data, time.time() - t_launch, "ended"
        if gone_polls >= 3:
            return data, time.time() - t_launch, "app gone without a RESULT line (crashed?)"
        if _sleep_cancelable(3, abort_path):
            return data, time.time() - t_launch, "aborted"
    return data, time.time() - t_launch, f"no RESULT line in {seconds} s"


def remove_if_present(c, path):
    """Removes a file from the console if present, reconnecting once on a dropped FTP socket."""
    for attempt in range(2):
        try:
            c.remove(path)
            return
        except ftplib.error_perm:
            return
        except device.LOST:
            if attempt == 0:
                c.close()
                continue
            return
        except Exception:
            return


def valid_data_path(path):
    """A path inside ux0:radical-data/, made of plain names (no .., no trailing or doubled slashes)."""
    return (bool(re.fullmatch(r"ux0:radical-data/[A-Za-z0-9_./-]+", path))
            and all(device.plain_name(p) for p in path.split(":", 1)[1].split("/")))


# ---- fast FTP tree listing, eboot-only deploy, and pre-run integrity checks ----

class _IncompleteListing(Exception):
    pass


class _EbootSwapFailed(Exception):
    pass


def list_tree(c, folder):
    """Recursively lists `folder` over FTP, returning {rel_lower: (rel, size)} or None if `folder` itself does not
    exist. Raises _IncompleteListing if any subdirectory reported by its parent fails to list or if case-colliding
    entries appear."""
    top = c.listing(folder)
    if top is None:
        return None
    out = {}

    def walk(cur_dir, prefix, entries):
        for name, is_dir, sz in plain_entries(cur_dir, entries):
            rel = f"{prefix}/{name}" if prefix else name
            if is_dir:
                sub = c.listing(f"{cur_dir}/{name}")
                if sub is None:
                    raise _IncompleteListing(f"incomplete FTP listing: could not list {cur_dir}/{name}")
                walk(f"{cur_dir}/{name}", rel, sub)
            else:
                low = rel.lower()
                if low in out:
                    raise _IncompleteListing(f"duplicate case-insensitive entry under {folder}: {out[low][0]!r} and {rel!r}")
                out[low] = (rel, int(sz))

    walk(folder, "", top)
    return out


def _is_promoter_extra(rel_lower, vpk_entries):
    if rel_lower in vpk_entries:
        return False
    return rel_lower in PROMOTER_FILES


def _hash_order_key(rel_lower):
    """Check high-signal files first so a mismatch triggers fallback to full install immediately."""
    priority = {
        "sce_sys/param.sfo": 0,
        "radical-game.txt": 1,
        "shader-cache.bin": 2,
        "cg/cg-programs.txt": 3,
    }
    if rel_lower in priority:
        return (priority[rel_lower], rel_lower)
    if rel_lower.startswith("sce_sys/"):
        return (4, rel_lower)
    return (5, rel_lower)


def _iter_remote_sha256(c, base_dir, rel_paths):
    """Yields (rel, sha256_or_None) for each path under base_dir. On a real Console, reuses a single binary FTP
    session without per-file NOOP/TYPE I round-trips while checking the lock receipt before every file."""
    if not hasattr(c, "ftp"):
        for rel in rel_paths:
            data = c.get_or_none(f"{base_dir}/{rel}")
            yield rel, (hashlib.sha256(data).hexdigest() if data is not None else None)
        return

    ftp = None
    for rel in rel_paths:
        path = f"{base_dir}/{rel}"
        digest = None
        for attempt in range(2):
            try:
                if ftp is None:
                    ftp = c.ftp()
                    ftp.voidcmd("TYPE I")
                else:
                    c.check_lock()
                h = hashlib.sha256()
                with ftp.transfercmd(f"RETR {path}") as conn:
                    while True:
                        chunk = conn.recv(65536)
                        if not chunk:
                            break
                        h.update(chunk)
                ftp.voidresp()
                digest = h.hexdigest()
                break
            except ftplib.error_perm:
                digest = None
                break
            except device.LOST:
                if hasattr(c, "_drop_ftp"):
                    c._drop_ftp()
                else:
                    c.close()
                ftp = None
                if attempt == 1:
                    raise
        yield rel, digest


def _put_vpk_entry(c, vpk, entry_name, remote_path):
    """Streams one entry from `vpk` to `remote_path` over FTP."""
    with zipfile.ZipFile(vpk) as z:
        if hasattr(c, "ftp"):
            with z.open(entry_name, "r") as fh:
                c.ftp().storbinary(f"STOR {remote_path}", fh, blocksize=1 << 18)
        else:
            c.put_bytes(z.read(entry_name), remote_path)


def _rename_checked(c, src, dst):
    """Renames `src` -> `dst`, reconciling over a fresh connection if the FTP reply is lost."""
    try:
        c.rename(src, dst)
        return True
    except device.LOST:
        c.close()
        return c.size(dst) is not None and c.size(src) is None


_FTP_ERRORS = (*ftplib.all_errors, *device.LOST, OSError)


def _atomic_replace_eboot(c, vpk, meta, app_dir, live_rel="eboot.bin"):
    """Replaces `app_dir/eboot.bin` safely:
    1. Uploads to a temporary file and reads back its full SHA-256 to verify size and bytes.
    2. Renames the existing live eboot to a backup name, then renames the verified temp file into place.
    3. Only removes the backup once the new live eboot is confirmed in place.
    4. On any error, cleans up the temp file and restores the backup eboot if moved, raising _EbootSwapFailed
       so the caller leaves a working app and falls back to a full promoter install."""
    live = f"{app_dir}/{live_rel}"
    live_dst = f"{app_dir}/eboot.bin"
    tok = secrets.token_hex(4)
    tmp = f"{app_dir}/eboot.bin.tmp-{tok}"
    bak = f"{app_dir}/eboot.bin.bak-{tok}"
    max_bytes = max(EBOOT_MAX_BYTES, meta.eboot_size + (1 << 20))

    # 1. Upload to temporary name and verify full readback SHA-256 before touching live eboot.bin.
    try:
        _put_vpk_entry(c, vpk, meta.eboot_name, tmp)
        res = stream_sha256_or_none(c, tmp, max_bytes)
    except (*_FTP_ERRORS, _ManifestTooLarge) as e:
        c.close()
        remove_if_present(c, tmp)
        raise _EbootSwapFailed(f"eboot temp STOR/readback failed ({e})") from None

    if res is None:
        remove_if_present(c, tmp)
        raise _EbootSwapFailed("uploaded temp eboot disappeared before readback")
    got_sz, got_sha = res
    if got_sz != meta.eboot_size or got_sha != meta.eboot_sha256:
        remove_if_present(c, tmp)
        raise _EbootSwapFailed(
            f"uploaded temp eboot verification failed (size {got_sz} vs {meta.eboot_size}, "
            f"sha {got_sha[:12]} vs {meta.eboot_sha256[:12]})"
        )

    # 2. Move old live eboot aside as backup (if present).
    had_live = c.size(live) is not None
    moved_live = False
    if had_live:
        try:
            moved_live = _rename_checked(c, live, bak)
        except _FTP_ERRORS as e:
            remove_if_present(c, tmp)
            raise _EbootSwapFailed(f"could not back up live eboot ({e})") from None
        if not moved_live:
            remove_if_present(c, tmp)
            raise _EbootSwapFailed("live eboot rename to backup did not land")

    # 3. Move verified temp eboot into live slot; restore backup on any failure.
    swapped = False
    swap_err = None
    try:
        swapped = _rename_checked(c, tmp, live_dst)
    except _FTP_ERRORS as e:
        swap_err = str(e)

    if swapped:
        try:
            res2 = stream_sha256_or_none(c, live_dst, max_bytes)
            confirmed = bool(res2 is not None and res2[0] == meta.eboot_size and res2[1] == meta.eboot_sha256)
        except (*_FTP_ERRORS, _ManifestTooLarge) as e:
            c.close()
            confirmed = False
            swap_err = f"post-swap verify failed ({e})"
    else:
        confirmed = False

    if not confirmed:
        # Restore backup if we moved the original live eboot and live_dst is missing/wrong.
        c.close()
        remove_if_present(c, tmp)
        if moved_live and c.size(bak) is not None:
            if c.size(live_dst) is not None:
                remove_if_present(c, live_dst)
            try:
                _rename_checked(c, bak, live)
            except _FTP_ERRORS:
                pass
        raise _EbootSwapFailed(f"eboot swap failed ({swap_err or 'rename did not land'}); restored previous eboot")

    # 4. New live eboot is confirmed -> remove backup.
    if moved_live:
        remove_if_present(c, bak)


def _ensure_apps_stopped(c):
    c.cmd("quit all", timeout=5)
    status = device.app_status(c)
    if status not in ("none", None):
        if not device.quit_all(c):
            raise device.Failed(f"{c.host}: could not quit running app ({status}) before deploying")


def _compare_non_eboot(c, app_dir, meta):
    """Returns (None, tree) when every non-eboot entry of `meta` matches `app_dir` on the console by name, size, and
    SHA-256 (case-insensitively, ignoring only exact known promoter files); otherwise returns a concise reason string."""
    try:
        tree = list_tree(c, app_dir)
    except _IncompleteListing as e:
        return str(e)
    if tree is None:
        return f"{app_dir} is not installed"

    remote_non_eboot = {
        low: val for low, val in tree.items()
        if low != "eboot.bin" and not _is_promoter_extra(low, meta.entries)
    }
    want_keys = set(meta.non_eboot)
    have_keys = set(remote_non_eboot)
    missing = sorted(want_keys - have_keys)
    if missing:
        return f"missing {len(missing)} installed file(s): {', '.join(missing[:3])}"
    extra = sorted(have_keys - want_keys)
    if extra:
        return f"extra {len(extra)} installed file(s): {', '.join(extra[:3])}"

    for low in sorted(want_keys, key=_hash_order_key):
        rel, want_sz, _ = meta.non_eboot[low]
        _, have_sz = remote_non_eboot[low]
        if have_sz != want_sz:
            return f"size mismatch on {rel} (console {have_sz} != VPK {want_sz})"

    ordered_keys = sorted(want_keys, key=_hash_order_key)
    rel_list = [remote_non_eboot[low][0] for low in ordered_keys]
    key_by_rel = {remote_non_eboot[low][0]: low for low in ordered_keys}
    for rel, got_sha in _iter_remote_sha256(c, app_dir, rel_list):
        low = key_by_rel[rel]
        want_rel, _, want_sha = meta.non_eboot[low]
        if got_sha is None:
            return f"unreadable installed file {want_rel}"
        if got_sha != want_sha:
            return f"hash mismatch on {want_rel} (console {got_sha[:12]} != VPK {want_sha[:12]})"
    return None, tree


def deploy_vpk(c, vpk, meta, mode="auto"):
    """Deploys `vpk` onto `c` using `mode`:
      - 'none': skip install completely
      - 'full': always run vitacompanion promoter install
      - 'auto': compare all non-eboot entries by name/size/SHA-256; if they match, safely swap eboot.bin via
                temp upload + SHA-256 readback + recoverable rename (or skip upload if eboot.bin already matches),
                otherwise fall back to full promoter install.
    Returns a dict: {'method': 'none'|'up-to-date'|'eboot-only'|'full', 'reason': str, 'elapsed_s': float}."""
    if mode == "none":
        return {"method": "none", "reason": "no-install", "elapsed_s": 0.0}

    t0 = time.monotonic()
    _ensure_apps_stopped(c)
    app_dir = f"ux0:app/{meta.title_id}"

    if mode == "full":
        reply = c.install(str(vpk))
        elapsed = time.monotonic() - t0
        print(f"deploy (full): {reply} ({elapsed:.1f} s)", flush=True)
        return {"method": "full", "reason": "forced", "elapsed_s": elapsed}

    if mode != "auto":
        raise device.Failed(f"unknown deploy mode: {mode!r}")

    if not meta.has_eboot:
        fallback = "VPK has no eboot.bin"
        tree = None
    else:
        cmp = _compare_non_eboot(c, app_dir, meta)
        if isinstance(cmp, str):
            fallback = cmp
            tree = None
        else:
            fallback, tree = cmp

    if fallback is None:
        eboot_info = tree.get("eboot.bin") if tree else None
        live_rel = eboot_info[0] if eboot_info is not None else "eboot.bin"
        eboot_remote = f"{app_dir}/{live_rel}"
        if eboot_info is not None and eboot_info[1] == meta.eboot_size:
            res = stream_sha256_or_none(c, eboot_remote, max(meta.eboot_size, 1) + (1 << 20))
            if res is not None and res[1] == meta.eboot_sha256:
                elapsed = time.monotonic() - t0
                print(f"deploy (up-to-date): {meta.title_id} matches VPK ({elapsed:.1f} s)", flush=True)
                return {"method": "up-to-date", "reason": "all VPK entries match console", "elapsed_s": elapsed}
        try:
            _atomic_replace_eboot(c, vpk, meta, app_dir, live_rel=live_rel)
        except _EbootSwapFailed as e:
            c.close()
            fallback = str(e)
        else:
            elapsed = time.monotonic() - t0
            mib = meta.eboot_size / (1 << 20)
            print(f"deploy (eboot-only): verified & swapped {mib:.1f} MiB eboot.bin at {app_dir}/eboot.bin ({elapsed:.1f} s)",
                  flush=True)
            return {
                "method": "eboot-only",
                "reason": "non-eboot entries matched; verified temp upload & swapped eboot.bin over FTP",
                "elapsed_s": elapsed,
            }

    print(f"deploy: eboot-only skipped ({fallback}); running full install", flush=True)
    reply = c.install(str(vpk))
    elapsed = time.monotonic() - t0
    print(f"deploy (full): {reply} ({elapsed:.1f} s)", flush=True)
    return {"method": "full", "reason": fallback, "elapsed_s": elapsed}


def _matches_hex_prefix(actual, expected):
    if not actual or not expected:
        return False
    return actual.lower().startswith(expected.strip().lower())


def _matches_build_id(meta, expected):
    want = expected.strip().lower()
    if not want:
        return True
    candidates = [meta.build_id, meta.eboot_sha256]
    for key in ("game_build", "pack_digest", "pack"):
        val = meta.build_info.get(key)
        if isinstance(val, str) and val:
            candidates.append(val)
    return any(c.lower() == want or c.lower().startswith(want) for c in candidates if c)


def _env_list_to_dict(env_list):
    out = {}
    for item in env_list:
        if "=" in item:
            k, v = item.split("=", 1)
            out[k] = v
    return out


def _resolve_state_inputs(meta, env_list):
    """Resolves the effective data, schemas, texture pack, texture subst, Cg programs, and shader cache inputs
    that hosts/vita/game_main.cpp will actually open given app0:radical-game.txt + env_list."""
    merged = _env_list_to_dict(list(meta.cfg_envs) + list(env_list))
    bench_mode = bool(merged.get("RADICAL_BENCH_ENTRY"))
    data_dir = merged.get("RADICAL_DATA") or meta.cfg.get("data", "")
    schemas = merged.get("RADICAL_SCHEMAS") or meta.cfg.get("schemas", "")
    texture_pack = merged["RADICAL_TEXTURE_PACK"] if "RADICAL_TEXTURE_PACK" in merged else meta.cfg.get("texture_pack", "")
    texture_pack_sha256 = (
        merged["RADICAL_TEXTURE_PACK_SHA256"] if "RADICAL_TEXTURE_PACK_SHA256" in merged
        else meta.cfg.get("texture_pack_sha256", "")
    )
    texture_subst = (
        merged["RADICAL_TEXTURE_SUBST"] if "RADICAL_TEXTURE_SUBST" in merged
        else meta.cfg.get("texture_subst", "")
    )
    cg_programs = merged["RADICAL_CG_PROGRAMS"] if "RADICAL_CG_PROGRAMS" in merged else meta.cfg.get("cg_programs", "")
    shader_cache = (
        merged["RADICAL_SHADER_CACHE"] if "RADICAL_SHADER_CACHE" in merged
        else meta.cfg.get("shader_cache", "")
    )
    return {
        "bench_mode": bench_mode,
        "data_dir": data_dir,
        "schemas": schemas,
        "texture_pack": texture_pack,
        "texture_pack_sha256": texture_pack_sha256,
        "texture_subst": texture_subst,
        "cg_programs": cg_programs,
        "shader_cache": shader_cache,
    }


def _norm_console_val(v):
    return (v or "").strip().lower()


def _diff_state_inputs(inputs_a, inputs_b):
    """Returns a list of human-readable differences between state A and state B effective data inputs."""
    fields = (
        ("bench_mode", "bench mode (RADICAL_BENCH_ENTRY)"),
        ("data_dir", "data folder (RADICAL_DATA)"),
        ("schemas", "schemas (RADICAL_SCHEMAS)"),
        ("texture_pack", "texture pack (RADICAL_TEXTURE_PACK)"),
        ("texture_pack_sha256", "texture pack SHA-256 (RADICAL_TEXTURE_PACK_SHA256)"),
        ("texture_subst", "texture substitution pack (RADICAL_TEXTURE_SUBST)"),
        ("cg_programs", "Cg programs (RADICAL_CG_PROGRAMS)"),
        ("shader_cache", "shader cache (RADICAL_SHADER_CACHE)"),
    )
    diffs = []
    for k, label in fields:
        va, vb = inputs_a[k], inputs_b[k]
        if isinstance(va, bool):
            same = (va == vb)
        else:
            same = (_norm_console_val(va) == _norm_console_val(vb))
        if not same:
            diffs.append(f"{label}: A={va!r} != B={vb!r}")
    return diffs


def _verify_staged_data(c, data_dir, texture_subst="", texture_pack="", texture_pack_sha256=""):
    """Verifies a staged game data folder on `c`:
    - Checks globalgamemanagers exists.
    - If .radical-stage or .radical-stager is present, requires .radical-stage.json, verifies digest agreement,
      lists the live folder tree (failing on incomplete listing), verifies exact file set and sizes match
      .radical-stage.json, and re-hashes key/small files (globalgamemanagers, radical-textures.required,
      radical-textures/manifest.bin, and files <= STAGE_HASH_SMALL_BYTES) so post-staging edits fail.
    - Verifies effective texture_subst (against radical-textures.required when present) and effective texture_pack
      (against texture_pack_sha256 when set)."""
    if not valid_data_path(data_dir):
        raise device.Failed(f"{c.host}: data folder {data_dir!r} is not inside ux0:radical-data")
    if c.size(f"{data_dir}/globalgamemanagers") is None:
        raise device.Failed(f"{c.host}: no game data at {data_dir} (stage it with the game port's tool)")

    stage_rec = device.text_or_none(c, f"{data_dir}/.radical-stage")
    stage_digest = stage_rec.strip().splitlines()[0].strip() if stage_rec else ""
    owner_rec = device.read_owner(c, data_dir)
    if owner_rec and stage_digest and owner_rec["digest"] != stage_digest:
        raise device.Failed(
            f"{c.host}: {data_dir} metadata mismatch: .radical-stage ({stage_digest[:16]}) != "
            f".radical-stager ({owner_rec['digest'][:16]})"
        )
    if not stage_digest and owner_rec:
        stage_digest = owner_rec["digest"]

    manifest_raw = c.get_or_none(f"{data_dir}/.radical-stage.json")
    manifest_files = {}  # rel_lower -> (name, size, sha256)
    if stage_digest or manifest_raw is not None:
        if manifest_raw is None:
            raise device.Failed(
                f"{c.host}: {data_dir} has .radical-stage ({stage_digest[:16]}) but no .radical-stage.json; "
                "cannot verify staged files against recorded digest"
            )
        try:
            m = json.loads(manifest_raw.decode("utf-8"))
        except (ValueError, UnicodeDecodeError) as e:
            raise device.Failed(f"{c.host}: {data_dir}/.radical-stage.json is unreadable: {e}") from None
        files_list = m.get("files") if isinstance(m, dict) else None
        m_digest = m.get("digest") if isinstance(m, dict) else None
        if (not isinstance(files_list, list) or not isinstance(m_digest, str) or not m_digest
                or not all(isinstance(f, dict) and isinstance(f.get("name"), str)
                           and type(f.get("size")) is int and isinstance(f.get("sha256"), str)
                           for f in files_list)):
            raise device.Failed(f"{c.host}: {data_dir}/.radical-stage.json is malformed")
        if stage_digest and m_digest != stage_digest:
            raise device.Failed(
                f"{c.host}: {data_dir} digest mismatch: .radical-stage ({stage_digest[:16]}) != "
                f".radical-stage.json ({m_digest[:16]})"
            )
        stage_digest = m_digest
        for f in files_list:
            rel = f["name"].replace("\\", "/").lstrip("/")
            manifest_files[rel.lower()] = (rel, f["size"], f["sha256"].lower())

        try:
            tree = list_tree(c, data_dir)
        except _IncompleteListing as e:
            raise device.Failed(f"{c.host}: {data_dir}: {e}") from None
        if tree is None:
            raise device.Failed(f"{c.host}: {data_dir} could not be listed")

        live_files = {low: val for low, val in tree.items() if low not in STAGE_META_FILES}
        want_keys = set(manifest_files)
        have_keys = set(live_files)
        missing = sorted(want_keys - have_keys)
        if missing:
            raise device.Failed(
                f"{c.host}: staged data at {data_dir} modified since staging (missing {len(missing)} file(s): "
                f"{', '.join(missing[:3])})"
            )
        extra = sorted(have_keys - want_keys)
        if extra:
            raise device.Failed(
                f"{c.host}: staged data at {data_dir} modified since staging (extra {len(extra)} file(s): "
                f"{', '.join(extra[:3])})"
            )
        for low in sorted(want_keys):
            want_rel, want_sz, _ = manifest_files[low]
            _, have_sz = live_files[low]
            if have_sz != want_sz:
                raise device.Failed(
                    f"{c.host}: staged file {data_dir}/{want_rel} changed size ({have_sz} != recorded {want_sz})"
                )

        # Re-hash critical + tiny files against .radical-stage.json so same-size edits fail too.
        hash_keys = []
        for low in sorted(want_keys):
            _, want_sz, _ = manifest_files[low]
            if (low in ("globalgamemanagers", "radical-textures.required", "radical-textures/manifest.bin")
                    or want_sz <= STAGE_HASH_SMALL_BYTES):
                hash_keys.append(low)
        rel_list = [live_files[low][0] for low in hash_keys]
        key_by_rel = {live_files[low][0]: low for low in hash_keys}
        for rel, got_sha in _iter_remote_sha256(c, data_dir, rel_list):
            low = key_by_rel[rel]
            want_rel, _, want_sha = manifest_files[low]
            if got_sha is None:
                raise device.Failed(f"{c.host}: staged file {data_dir}/{want_rel} could not be read")
            if got_sha != want_sha:
                raise device.Failed(
                    f"{c.host}: staged file {data_dir}/{want_rel} changed after staging "
                    f"(SHA-256 {got_sha[:12]} != recorded {want_sha[:12]})"
                )

    # Effective texture substitution pack
    req_subst = device.text_or_none(c, f"{data_dir}/radical-textures.required")
    req_subst = req_subst.strip().splitlines()[0].strip().lower() if req_subst else ""
    texture_subst_sha = ""
    eff_subst = (texture_subst or "").strip()
    if eff_subst.lower() == "none":
        if req_subst:
            raise device.Failed(
                f"{c.host}: {data_dir}/radical-textures.required expects {req_subst[:16]}, "
                "but RADICAL_TEXTURE_SUBST is 'none'"
            )
    else:
        subst_manifest = eff_subst if eff_subst else f"{data_dir}/radical-textures/manifest.bin"
        if eff_subst and not valid_data_path(subst_manifest):
            raise device.Failed(f"{c.host}: texture_subst {subst_manifest!r} is not inside ux0:radical-data")
        if eff_subst or req_subst or c.size(subst_manifest) is not None:
            try:
                res = stream_sha256_or_none(c, subst_manifest, MANIFEST_MAX_BYTES)
            except _ManifestTooLarge as e:
                raise device.Failed(f"{c.host}: {subst_manifest} exceeds 64 MiB limit ({e.args[0]} bytes)")
            if res is None:
                raise device.Failed(
                    f"{c.host}: texture substitution manifest {subst_manifest} is missing"
                    + (f" (radical-textures.required expects {req_subst[:16]})" if req_subst else "")
                )
            texture_subst_sha = res[1]
            if req_subst and texture_subst_sha != req_subst:
                raise device.Failed(
                    f"{c.host}: staged texture substitution pack mismatch: {subst_manifest} is "
                    f"{texture_subst_sha[:16]}, but radical-textures.required expects {req_subst[:16]}"
                )

    # Effective texture pack (LoadImage pack)
    texture_pack_sha = ""
    eff_pack = (texture_pack or "").strip()
    if eff_pack and eff_pack.lower() != "none":
        if not valid_data_path(eff_pack):
            raise device.Failed(f"{c.host}: texture_pack {eff_pack!r} is not inside ux0:radical-data")
        try:
            res = stream_sha256_or_none(c, eff_pack, MANIFEST_MAX_BYTES)
        except _ManifestTooLarge as e:
            raise device.Failed(f"{c.host}: texture pack {eff_pack} exceeds 64 MiB limit ({e.args[0]} bytes)")
        if res is None:
            raise device.Failed(f"{c.host}: texture pack {eff_pack} is not staged on {c.host}")
        texture_pack_sha = res[1]
        if texture_pack_sha256 and texture_pack_sha != texture_pack_sha256.strip().lower():
            raise device.Failed(
                f"{c.host}: texture pack {eff_pack} SHA-256 {texture_pack_sha[:16]} != "
                f"RADICAL_TEXTURE_PACK_SHA256 {texture_pack_sha256[:16]}"
            )

    return stage_digest, texture_subst_sha, texture_pack_sha


def verify_integrity(c, meta, data_dir, pack_path, bench_mode=False, verify_eboot_hash=False,
                     verify_app_tree=False, texture_subst="", texture_pack_sha256="", shader_cache="",
                     schemas="", cg_programs="",
                     expect_build_id=None, expect_data_sha=None, expect_shader_sha=None):
    """Verifies build ID (installed app tree + eboot.bin + radical-game.txt), shader-cache hash, and staged data
    pack SHA (against live staged files) on the console before the first run. Raises device.Failed on any mismatch."""
    t0 = time.monotonic()
    app_dir = f"ux0:app/{meta.title_id}"

    if expect_build_id and not _matches_build_id(meta, expect_build_id):
        raise device.Failed(
            f"build ID mismatch: expected {expect_build_id!r}, VPK is {meta.build_id} "
            f"(eboot {meta.eboot_sha256[:16]})"
        )

    # 1. Installed app tree (--no-install / verify-only mode), eboot.bin, and radical-game.txt
    if not meta.has_eboot:
        raise device.Failed(f"{meta.path}: VPK has no eboot.bin")

    tree = None
    if verify_app_tree:
        cmp = _compare_non_eboot(c, app_dir, meta)
        if isinstance(cmp, str):
            raise device.Failed(
                f"{c.host}: installed app {app_dir} does not match VPK ({cmp}); re-deploy without --no-install"
            )
        _, tree = cmp

    eboot_rel = tree["eboot.bin"][0] if (tree and "eboot.bin" in tree) else "eboot.bin"
    remote_eboot = f"{app_dir}/{eboot_rel}"
    eboot_sz = tree["eboot.bin"][1] if (tree and "eboot.bin" in tree) else c.size(remote_eboot)
    if eboot_sz is None:
        raise device.Failed(f"{c.host}: {remote_eboot} is not installed (run without --no-install)")
    if eboot_sz != meta.eboot_size:
        raise device.Failed(
            f"{c.host}: installed eboot.bin size {eboot_sz} != VPK eboot.bin size {meta.eboot_size}"
        )
    if verify_eboot_hash:
        res = stream_sha256_or_none(c, remote_eboot, max(EBOOT_MAX_BYTES, meta.eboot_size + (1 << 20)))
        if res is None or res[1] != meta.eboot_sha256:
            got = res[1][:16] if res else "missing"
            raise device.Failed(
                f"{c.host}: installed eboot.bin SHA-256 {got} != VPK {meta.eboot_sha256[:16]} "
                f"(stale install; re-deploy without --no-install)"
            )

    if meta.radical_game_sha256 and not verify_app_tree:
        rg_bytes = c.get_or_none(f"{app_dir}/radical-game.txt")
        if rg_bytes is None:
            raise device.Failed(f"{c.host}: {app_dir}/radical-game.txt is missing on console")
        rg_sha = hashlib.sha256(rg_bytes).hexdigest()
        if rg_sha != meta.radical_game_sha256:
            raise device.Failed(
                f"{c.host}: installed radical-game.txt SHA-256 {rg_sha[:16]} != VPK {meta.radical_game_sha256[:16]}"
            )

    # 2. Precompiled shader cache (respecting effective RADICAL_SHADER_CACHE)
    eff_sc = (shader_cache or "").strip()
    installed_sc_sha = ""
    if eff_sc.lower() == "none":
        installed_sc_sha = ""
    elif eff_sc and eff_sc.lower().startswith("app0:"):
        sc_rel_raw = eff_sc[5:].lstrip("/")
        sc_low = sc_rel_raw.lower()
        sc_rel = tree[sc_low][0] if (tree and sc_low in tree) else sc_rel_raw
        if sc_low == "shader-cache.bin" and verify_app_tree and meta.has_shader_cache:
            installed_sc_sha = meta.shader_cache_sha256
        else:
            res = stream_sha256_or_none(c, f"{app_dir}/{sc_rel}", SHADER_CACHE_MAX_BYTES)
            if res is None:
                raise device.Failed(f"{c.host}: RADICAL_SHADER_CACHE {eff_sc} is missing on console")
            installed_sc_sha = res[1]
    elif eff_sc:
        if not valid_data_path(eff_sc):
            raise device.Failed(f"{c.host}: RADICAL_SHADER_CACHE {eff_sc!r} is not inside ux0:radical-data")
        res = stream_sha256_or_none(c, eff_sc, SHADER_CACHE_MAX_BYTES)
        if res is None:
            raise device.Failed(f"{c.host}: RADICAL_SHADER_CACHE {eff_sc} is missing on console")
        installed_sc_sha = res[1]
    else:
        sc_rel = (tree["shader-cache.bin"][0] if (tree and "shader-cache.bin" in tree) else "shader-cache.bin")
        remote_sc = f"{app_dir}/{sc_rel}"
        if meta.has_shader_cache:
            if verify_app_tree:
                installed_sc_sha = meta.shader_cache_sha256  # already hashed & verified by _compare_non_eboot
            else:
                res = stream_sha256_or_none(c, remote_sc, max(SHADER_CACHE_MAX_BYTES, meta.shader_cache_size + (1 << 20)))
                if res is None:
                    raise device.Failed(
                        f"{c.host}: VPK ships shader-cache.bin ({meta.shader_cache_sha256[:16]}) but {remote_sc} is missing"
                    )
                if res[1] != meta.shader_cache_sha256:
                    raise device.Failed(
                        f"{c.host}: shader-cache.bin SHA-256 mismatch: console {res[1][:16]} != VPK {meta.shader_cache_sha256[:16]}"
                    )
                installed_sc_sha = res[1]
        else:
            stale_sz = c.size(remote_sc)
            if stale_sz is not None:
                raise device.Failed(
                    f"{c.host}: stale {remote_sc} ({stale_sz} bytes) on console, but VPK has no shader-cache.bin"
                )

    if expect_shader_sha:
        if not installed_sc_sha or not _matches_hex_prefix(installed_sc_sha, expect_shader_sha):
            raise device.Failed(
                f"{c.host}: shader cache SHA-256 mismatch: expected {expect_shader_sha!r}, "
                f"got {installed_sc_sha or 'none'}"
            )

    # 3. Staged game data, optional schemas/cg_programs overrides, & texture packs
    stage_digest = ""
    texture_subst_sha = ""
    texture_pack_sha = ""
    if not bench_mode:
        eff_schemas = (schemas or "").strip()
        if eff_schemas and eff_schemas.lower() != "none" and not eff_schemas.lower().startswith("app0:"):
            if not valid_data_path(eff_schemas):
                raise device.Failed(f"{c.host}: RADICAL_SCHEMAS {eff_schemas!r} is not inside ux0:radical-data")
            if c.size(eff_schemas) is None and c.listing(eff_schemas) is None:
                raise device.Failed(f"{c.host}: RADICAL_SCHEMAS {eff_schemas} is missing on console")
        eff_cg = (cg_programs or "").strip()
        if eff_cg and eff_cg.lower() != "none" and not eff_cg.lower().startswith("app0:"):
            if not valid_data_path(eff_cg):
                raise device.Failed(f"{c.host}: RADICAL_CG_PROGRAMS {eff_cg!r} is not inside ux0:radical-data")
            if c.listing(eff_cg) is None and c.size(eff_cg) is None:
                raise device.Failed(f"{c.host}: RADICAL_CG_PROGRAMS {eff_cg} is missing on console")
        stage_digest, texture_subst_sha, texture_pack_sha = _verify_staged_data(
            c, data_dir, texture_subst=texture_subst, texture_pack=pack_path,
            texture_pack_sha256=texture_pack_sha256,
        )
        if expect_data_sha:
            actuals = [h for h in (stage_digest, texture_subst_sha, texture_pack_sha) if h]
            if not any(_matches_hex_prefix(h, expect_data_sha) for h in actuals):
                summary = ", ".join(
                    f"{k}={v[:16]}" for k, v in (
                        ("stage", stage_digest),
                        ("texture_subst", texture_subst_sha),
                        ("texture_pack", texture_pack_sha),
                    ) if v
                ) or "none"
                raise device.Failed(
                    f"{c.host}: data pack SHA mismatch: expected {expect_data_sha!r}, console has {summary}"
                )

    elapsed = time.monotonic() - t0
    return {
        "host": c.host,
        "build_id": meta.build_id,
        "eboot_sha256": meta.eboot_sha256,
        "shader_cache_sha256": installed_sc_sha,
        "stage_digest": stage_digest,
        "texture_subst_sha256": texture_subst_sha,
        "texture_pack_sha256": texture_pack_sha,
        "data_dir": data_dir,
        "verify_s": elapsed,
    }


def check_cross_console_integrity(reports, allow_stage_diff=False):
    """Verifies that all consoles in a parallel A/B run have identical build, shader cache, and staged data hashes."""
    if len(reports) < 2:
        return
    ref = reports[0]
    keys = [
        ("eboot_sha256", "eboot.bin SHA-256"),
        ("shader_cache_sha256", "shader-cache.bin SHA-256"),
        ("texture_subst_sha256", "texture substitution pack SHA-256"),
        ("texture_pack_sha256", "texture pack SHA-256"),
    ]
    if not allow_stage_diff:
        keys.append(("stage_digest", "staged data digest (.radical-stage)"))
    diffs = []
    for cur in reports[1:]:
        for k, label in keys:
            a, b = ref.get(k) or "", cur.get(k) or ""
            if a != b:
                diffs.append(f"{label}: {ref['host']}={(a[:16] or 'none')} != {cur['host']}={(b[:16] or 'none')}")
        if allow_stage_diff:
            a, b = ref.get("stage_digest") or "", cur.get("stage_digest") or ""
            if a != b:
                print(
                    f"warning: staged data digest (.radical-stage) differs ({ref['host']}={(a[:16] or 'none')} != "
                    f"{cur['host']}={(b[:16] or 'none')}); continuing due to --allow-stage-diff (each console is "
                    "compared only against itself)",
                    flush=True,
                )
    if diffs:
        raise device.Failed("consoles do not match before A/B start:\n  " + "\n  ".join(diffs))
    if any(r.get("state_b") for r in reports):
        sub_reports = []
        for r in reports:
            sb = r.get("state_b")
            if not isinstance(sb, dict):
                raise device.Failed(f"consoles do not match before A/B start: {r.get('host')} missing state B report")
            sub_reports.append(sb)
        check_cross_console_integrity(sub_reports, allow_stage_diff=allow_stage_diff)


# ---- per-run frames.tsv and phase timing analysis ----

def _quantile(values, q):
    if not values:
        return 0.0
    v = sorted(values)
    return v[int(q * (len(v) - 1) + 0.5)]


def parse_window_spec(spec):
    m = re.fullmatch(r"\s*(\d+)\s*-\s*(\d+)\s*", spec or "")
    if not m:
        raise ValueError(f"invalid --window {spec!r}: expected FIRST-LAST (e.g. 510-1000)")
    lo, hi = int(m.group(1)), int(m.group(2))
    if lo > hi:
        raise ValueError(f"invalid --window {spec!r}: start {lo} > end {hi}")
    return lo, hi


def read_frames_tsv(path):
    """Reads frames.tsv as a list of float dicts (skipping a truncated last row on crash, matching tools/frames.py)."""
    rows = []
    skipped = 0
    with open(path, newline="", encoding="utf-8") as f:
        reader = csv.reader(f, delimiter="\t")
        header = next(reader, None)
        if not header or header == [""]:
            return rows, skipped
        for values in reader:
            if not values:
                continue
            if len(values) != len(header):
                skipped += 1
                continue
            try:
                rows.append({k: float(v) for k, v in zip(header, values)})
            except ValueError:
                skipped += 1
    return rows, skipped


def _format_frame_ranges(frames, max_ranges=6):
    """Formats sorted integer frame indices as compact ranges (e.g. '31-39', '12, 15-18')."""
    if not frames:
        return ""
    ranges = []
    start = prev = frames[0]
    for f in frames[1:]:
        if f == prev + 1:
            prev = f
        else:
            ranges.append(f"{start}" if start == prev else f"{start}-{prev}")
            start = prev = f
    ranges.append(f"{start}" if start == prev else f"{start}-{prev}")
    if len(ranges) > max_ranges:
        return ", ".join(ranges[:max_ranges]) + f", ... (+{len(ranges) - max_ranges} more)"
    return ", ".join(ranges)


def parse_run_metrics(dest, window=None, window_marker=DEFAULT_WINDOW_MARKER, stall_ms=DEFAULT_STALL_MS,
                      lock_wait_s=0.0, deploy_s=0.0, verify_s=0.0, wall_s=0.0, fetch_s=0.0):
    """Extracts per-run frames.tsv stats (p50/p90/p99/max work_ms, fps, stalls), validates full coverage of the
    requested [lo, hi] measurement window, and computes phase timings."""
    dest = Path(dest)
    log_path = dest / "radical.log"
    log_text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else ""
    tsv_path = dest / "frames.tsv"
    has_tsv = tsv_path.is_file()
    rows, skipped = read_frames_tsv(tsv_path) if has_tsv else ([], 0)

    lo = hi = None
    window_source = "none"
    if window is not None:
        lo, hi = window if isinstance(window, tuple) else parse_window_spec(window)
        window_source = "arg"
    elif window_marker:
        matches = list(re.finditer(window_marker, log_text))
        if matches:
            lo, hi = int(matches[-1].group(1)), int(matches[-1].group(2))
            window_source = "log"
    if lo is None and rows:
        last_f = int(rows[-1]["frame"])
        lo = 10 if last_f >= 10 else int(rows[0]["frame"])
        hi = last_f
        window_source = "default"

    # Boot to frame 0 end (on-device process start -> frame 0 end)
    m_boot = re.search(r"start-up: frame 0 ended ([0-9]+) ms after the process started", log_text)
    boot_to_frame0_s = int(m_boot.group(1)) / 1000.0 if m_boot else None
    if boot_to_frame0_s is None and rows and int(rows[0]["frame"]) == 0:
        boot_to_frame0_s = (rows[0]["work_ms"] + rows[0].get("host_ms", 0.0)) / 1000.0

    m_done = re.search(r"done in ([0-9.]+) s, exit code", log_text)
    app_done_s = float(m_done.group(1)) if m_done else None

    sel = [r for r in rows if lo is not None and lo <= r["frame"] <= hi]
    work = [r["work_ms"] for r in sel]
    scene_warp_s = (
        sum(r["work_ms"] + r.get("host_ms", 0.0) for r in rows if lo is not None and 1 <= r["frame"] < lo) / 1000.0
        if rows and lo is not None else 0.0
    )
    measurement_window_s = (
        sum(r["work_ms"] + r.get("host_ms", 0.0) for r in sel) / 1000.0
        if sel else 0.0
    )
    fps = (len(sel) / measurement_window_s) if measurement_window_s > 0 else 0.0
    stalls = sum(1 for w in work if w > stall_ms)
    stalls_100 = sum(1 for w in work if w > 100.0)
    watchdog = (dest / "stall.txt").is_file()

    # Validate full contiguous coverage of [lo, hi] so missing or truncated windows never silently produce deltas.
    requested_window = f"{lo}-{hi}" if lo is not None else ""
    window_expected = (hi - lo + 1) if lo is not None else 0
    if not has_tsv:
        window_complete = False
        missing_frame_count = window_expected
        missing_frames = requested_window
        window_error = "frames.tsv is missing"
    elif not rows or lo is None:
        window_complete = False
        missing_frame_count = window_expected
        missing_frames = requested_window
        window_error = "frames.tsv has no valid frame rows"
    else:
        present = {int(r["frame"]) for r in sel}
        missing = [f for f in range(lo, hi + 1) if f not in present]
        missing_frame_count = len(missing)
        missing_frames = _format_frame_ranges(missing)
        if missing:
            window_complete = False
            window_error = (
                f"incomplete measurement window {lo}-{hi}: got {len(present)}/{window_expected} frames "
                f"(missing {missing_frames})"
            )
        elif measurement_window_s <= 0.0:
            window_complete = False
            window_error = f"measurement window {lo}-{hi} has zero total duration"
        else:
            window_complete = True
            window_error = None

    return {
        "frames_range": f"{int(sel[0]['frame'])}-{int(sel[-1]['frame'])}" if sel else requested_window,
        "window_requested": requested_window,
        "window_expected": window_expected,
        "window_complete": window_complete,
        "missing_frame_count": missing_frame_count,
        "missing_frames": missing_frames,
        "window_error": window_error,
        "window_source": window_source,
        "frame_count": len(sel),
        "skipped_rows": skipped,
        "work_p50": _quantile(work, 0.50),
        "work_p90": _quantile(work, 0.90),
        "work_p99": _quantile(work, 0.99),
        "work_mean": (sum(work) / len(work)) if work else 0.0,
        "work_max": max(work) if work else 0.0,
        "fps": fps,
        "stutter": frames_tsv.stutter(sel, frames_tsv.run_shots(tsv_path)),
        "stall_ms": stall_ms,
        "stalls": stalls,
        "stalls_100ms": stalls_100,
        "watchdog_stalls": watchdog,
        "phases": {
            "lock_wait_s": round(lock_wait_s, 3),
            "deploy_s": round(deploy_s, 3),
            "verify_s": round(verify_s, 3),
            "boot_to_frame0_s": round(boot_to_frame0_s, 3) if boot_to_frame0_s is not None else None,
            "scene_warp_s": round(scene_warp_s, 3),
            "measurement_window_s": round(measurement_window_s, 3),
            "app_done_s": round(app_done_s, 3) if app_done_s is not None else None,
            "wall_s": round(wall_s, 3),
            "fetch_s": round(fetch_s, 3),
        },
    }


def format_phases_line(phases):
    boot = f"{phases['boot_to_frame0_s']:.1f}s" if phases.get("boot_to_frame0_s") is not None else "n/a"
    return (
        f"lock {phases.get('lock_wait_s', 0.0):.1f}s | deploy {phases.get('deploy_s', 0.0):.1f}s"
        f" | verify {phases.get('verify_s', 0.0):.1f}s | boot {boot}"
        f" | warp {phases.get('scene_warp_s', 0.0):.1f}s | window {phases.get('measurement_window_s', 0.0):.1f}s"
        f" | wall {phases.get('wall_s', 0.0):.1f}s"
    )


def _merge_env(shared, extra):
    """Merges shared and state-specific RADICAL_*=val lists so state-specific keys override shared keys."""
    out = []
    pos = {}
    for item in list(shared) + list(extra):
        k = item.split("=", 1)[0]
        if k in pos:
            out[pos[k]] = item
        else:
            pos[k] = len(out)
            out.append(item)
    return out


def _execute_game_once(c, meta, a, dest, pack_digest, deploy_info=None, verify_info=None, lock_wait_s=0.0,
                       require_window=False, abort_path=None, backup_info=None):
    """Runs one game launch on an already-validated and already-deployed console, fetches artifacts, and returns
    (rc, verdict_why, metrics)."""
    if _is_aborted(abort_path):
        return 1, "aborted", None

    title = meta.title_id
    out = f"ux0:data/radical-game/{title}"
    save_mode = resolve_save_mode(
        title,
        list(meta.cfg_envs) + list(a.env),
        clear_saves=bool(getattr(a, "clear_saves", False)),
        real_saves=bool(getattr(a, "real_saves", False)),
        clear_real_saves=bool(getattr(a, "clear_real_saves", False)),
    )
    if backup_info is None:
        backup_info = backup_real_saves(
            c,
            default_save_backup_root(a.out, getattr(a, "save_backup_dir", None)),
            title_id=title,
            reason="game",
        )
    backup_dir = backup_info.get("backup_dir") if isinstance(backup_info, dict) else None

    run_id = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + "-" + secrets.token_hex(4)
    dest = Path(dest)
    dest.mkdir(parents=True, exist_ok=False)

    keep = ["shader-cache", "source-cache.bin"] if a.keep_cache else []
    if save_mode.sandbox_root == f"{out}/sandbox" and not save_mode.clear_sandbox:
        keep.append("sandbox")
    empty_folder(c, out, keep=tuple(keep))

    lines = [f"# tools/vita-console/run.py, run {run_id}"]
    if a.frames is not None:
        lines.append(f"frames {a.frames}")
    if save_mode.sandbox_root:
        if save_mode.clear_sandbox:
            empty_folder(c, save_mode.sandbox_root)
            print(f"saves sandbox cleared: {save_mode.sandbox_root}", flush=True)
        lines.append(f"save_root {save_mode.sandbox_root}")
    elif save_mode.clear_real:
        print(
            f"WARNING: --clear-real-saves will empty this game's real save folder under {REAL_SAVES_ROOT}/ "
            f"(backup: {backup_dir or 'none - no real saves found on console'})",
            flush=True,
        )
        lines.append("clear_saves 1")  # the host empties ux0:data/radical/<product>, the folder it resolves
    pinned_lang = resolve_system_language(
        a.env,
        getattr(a, "system_language", DEFAULT_SYSTEM_LANGUAGE),
        bool(getattr(a, "no_system_language", False)),
    )
    if pinned_lang:
        lines.append(f"env RADICAL_SYSTEM_LANGUAGE={pinned_lang}")
    if getattr(a, "screen", "off") == "off":
        lines.append(f"env {SCREEN_OFF_ENV}")  # before --env, so an --env RADICAL_VITA_SCREEN=on wins
    lines += [f"env {e}" for e in a.env]
    own_pack_sha = any(e.startswith("RADICAL_TEXTURE_PACK_SHA256=") for e in a.env)
    if pack_digest is not None and not own_pack_sha:
        lines.append(f"env RADICAL_TEXTURE_PACK_SHA256={pack_digest}")
        print(f"texture pack: manifest SHA-256 {pack_digest[:16]}... pinned for the run", flush=True)

    marked = False
    ended = False
    secs = 0.0
    how = "aborted"
    try:
        if a.input:
            c.put(a.input, f"{out}/input.txt")
            lines.append(f"env RADICAL_INPUT_SCRIPT={out}/input.txt")
        lines.append(f"env RADICAL_RUN_ID={run_id}")
        c.put_bytes(("\n".join(lines) + "\n").encode(), f"{out}/run.txt")
        (dest / "run.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
        device.mark_run(c, title, run_id)
        marked = True
        with open(dest / "perf.txt", "w", encoding="utf-8") as perf:
            if abort_path is not None:
                data, secs, how = launch_and_wait(c, title, f"{out}/radical.log", rb"RESULT exit -?[0-9]+", a.seconds,
                                                  perf, abort_path=abort_path)
            else:
                data, secs, how = launch_and_wait(c, title, f"{out}/radical.log", rb"RESULT exit -?[0-9]+", a.seconds,
                                                  perf)
        print(f"{how} after {secs:.0f} s", flush=True)
        if how != "aborted":
            _sleep_cancelable(3, abort_path)  # let log_close() finish and the process exit
    finally:
        if marked:
            ended = device.end_run(c, title)  # quits it, confirms, then drops the marker; or leaves it
        # Remove run.txt and input.txt so a later manual launch from LiveArea isn't hijacked by test flags/scripts.
        remove_if_present(c, f"{out}/run.txt")
        if a.input:
            remove_if_present(c, f"{out}/input.txt")
        c.rest()  # the display off until the next run or button press (--screen off)

    if how == "aborted":
        (dest / "console-run.txt").write_text(
            f"host {c.host}\ntitle {title}\nrun {run_id}\nwall {secs:.1f} s\naborted\n"
            f"quit {'confirmed' if ended else 'NOT confirmed: the run marker stays'}\n",
            encoding="utf-8",
        )
        return 1, "aborted", None

    t_fetch = time.monotonic()
    fetch_folder(c, out, dest, skip=("shader-cache", "input.txt", "sandbox"))
    log = dest / "radical.log"
    saves = saves_folder(log.read_text(encoding="utf-8", errors="replace")) if log.is_file() else None
    if saves and c.listing(saves) is not None:
        fetch_folder(c, saves, dest / "saves")
    fetch_s = time.monotonic() - t_fetch

    deploy_s = deploy_info["elapsed_s"] if deploy_info else 0.0
    verify_s = verify_info["verify_s"] if verify_info else 0.0
    metrics = parse_run_metrics(
        dest,
        window=getattr(a, "window", None),
        window_marker=getattr(a, "window_marker", DEFAULT_WINDOW_MARKER),
        stall_ms=getattr(a, "stall_ms", DEFAULT_STALL_MS),
        lock_wait_s=lock_wait_s,
        deploy_s=deploy_s,
        verify_s=verify_s,
        wall_s=secs,
        fetch_s=fetch_s,
    )
    eff_lang = pinned_lang or _env_list_to_dict(a.env).get("RADICAL_SYSTEM_LANGUAGE") or None
    (dest / "timings.json").write_text(json.dumps({
        "host": c.host,
        "title": title,
        "run_id": run_id,
        "system_language": eff_lang,
        "save_root": save_mode.sandbox_root or REAL_SAVES_ROOT,
        "save_sandboxed": not save_mode.use_real,
        "save_backup": backup_info,
        "deploy": deploy_info,
        "integrity": verify_info,
        "metrics": metrics,
    }, indent=2) + "\n", encoding="utf-8")
    (dest / "console-run.txt").write_text(
        f"host {c.host}\ntitle {title}\nrun {run_id}\nwall {secs:.1f} s\n{how}\n"
        f"phases {format_phases_line(metrics['phases'])}\n"
        + (f"stutter {frames_tsv.stutter_text(metrics['stutter'])}\n" if metrics.get("stutter") else "")
        + f"save_root {save_mode.sandbox_root or REAL_SAVES_ROOT}\n"
        f"save_backup {backup_dir or 'none'}\n"
        f"saves {saves or 'none named in the log'}\n"
        f"quit {'confirmed' if ended else 'NOT confirmed: the run marker stays'}\n",
        encoding="utf-8",
    )
    print(f"results: {dest}", flush=True)
    print(f"phases: {format_phases_line(metrics['phases'])}", flush=True)
    if metrics.get("stutter"):
        print(f"stutter (frames {metrics['frames_range']}): {frames_tsv.stutter_text(metrics['stutter'])}", flush=True)
    why = verdict(
        dest, run_id, a.frames,
        clear_saves=save_mode.clear_real,
        expected_save_root=save_mode.sandbox_root,
        clear_real_saves=save_mode.clear_real,
        backup_dir=backup_dir,
    )
    if not why and require_window and not metrics["window_complete"]:
        why = metrics["window_error"] or "incomplete measurement window"
    print(f"FAIL: {why}" if why else f"PASS: run {run_id}, RESULT exit 0" +
          (f", {a.frames} frames" if a.frames is not None else ""), flush=True)
    return (1 if why else 0), why, metrics


def _validate_game_prereqs(c, meta, env_list, input_path=None):
    """Validates local inputs, effective data/texture/shader paths (from radical-game.txt + env overrides),
    staged data existence, and optional texture_pack manifest BEFORE deploy/empty."""
    inputs = _resolve_state_inputs(meta, env_list)
    bench_mode = inputs["bench_mode"]
    data_dir = inputs["data_dir"]
    if not bench_mode and not valid_data_path(data_dir):
        sys.exit(f"effective data folder {data_dir!r} is not a folder inside ux0:radical-data")
    if input_path and not Path(input_path).is_file():
        sys.exit(f"no input script: {input_path}")

    pack = (inputs["texture_pack"] or "").strip()
    pack_sha_override = (inputs["texture_pack_sha256"] or "").strip().lower()
    use_pack = bool(not bench_mode and pack and pack.lower() != "none")
    if use_pack and not valid_data_path(pack):
        sys.exit(f"effective texture pack {pack!r} is not a file inside ux0:radical-data")
    if not bench_mode and c.size(f"{data_dir}/globalgamemanagers") is None:
        sys.exit(f"no game data at {data_dir} on {c.host}: stage it with the game port's tool")

    pack_digest = None
    if use_pack:
        try:
            res = stream_sha256_or_none(c, pack, MANIFEST_MAX_BYTES)
        except _ManifestTooLarge as e:
            sys.exit(f"texture pack {pack} on {c.host} exceeds the 64 MiB manifest limit ({e.args[0]} bytes)")
        if res is None:
            sys.exit(f"texture pack {pack} isn't on {c.host}: stage it with the port's tool")
        _, got_sha = res
        if pack_sha_override:
            if got_sha != pack_sha_override:
                sys.exit(
                    f"texture pack {pack} on {c.host} has SHA-256 {got_sha}, not RADICAL_TEXTURE_PACK_SHA256={pack_sha_override}"
                )
        else:
            pack_digest = got_sha
    return inputs, pack_digest


def run_game(c, a):
    meta = inspect_vpk(a.vpk)
    resolve_save_mode(
        meta.title_id,
        list(meta.cfg_envs) + list(a.env),
        clear_saves=bool(getattr(a, "clear_saves", False)),
        real_saves=bool(getattr(a, "real_saves", False)),
        clear_real_saves=bool(getattr(a, "clear_real_saves", False)),
    )
    inputs, pack_digest = _validate_game_prereqs(c, meta, a.env, a.input)
    backup_info = backup_real_saves(
        c,
        default_save_backup_root(a.out, getattr(a, "save_backup_dir", None)),
        title_id=meta.title_id,
        reason="game",
    )
    deploy_mode = "none" if a.no_install else getattr(a, "deploy", "auto")
    if deploy_mode == "none":
        c.cmd("quit all", timeout=5)
        deploy_info = {"method": "none", "reason": "no-install", "elapsed_s": 0.0}
    else:
        deploy_info = deploy_vpk(c, a.vpk, meta, mode=deploy_mode)

    expect_build_id = getattr(a, "expect_build_id", None)
    expect_data_sha = getattr(a, "expect_data_sha", None)
    expect_shader_sha = getattr(a, "expect_shader_sha", None)
    want_verify = bool(getattr(a, "verify", False) or expect_build_id or expect_data_sha or expect_shader_sha)
    verify_info = None
    if want_verify:
        is_verify_only = (deploy_info["method"] == "none")
        verify_info = verify_integrity(
            c, meta, inputs["data_dir"], inputs["texture_pack"],
            bench_mode=inputs["bench_mode"],
            verify_eboot_hash=is_verify_only,
            verify_app_tree=is_verify_only,
            texture_subst=inputs["texture_subst"],
            texture_pack_sha256=inputs["texture_pack_sha256"],
            shader_cache=inputs["shader_cache"],
            schemas=inputs["schemas"],
            cg_programs=inputs["cg_programs"],
            expect_build_id=expect_build_id,
            expect_data_sha=expect_data_sha,
            expect_shader_sha=expect_shader_sha,
        )

    dest = Path(a.out) / time.strftime("%Y%m%d-%H%M%S-console")
    lock_wait_s = float(getattr(a, "lock_wait_s", 0.0) or 0.0)
    rc, _, _ = _execute_game_once(
        c, meta, a, dest, pack_digest,
        deploy_info=deploy_info, verify_info=verify_info, lock_wait_s=lock_wait_s,
        require_window=(getattr(a, "window", None) is not None),
        backup_info=backup_info,
    )
    return rc


def verdict(dest, run_id, frames, clear_saves=False, expected_save_root=None, clear_real_saves=False,
            backup_dir=None):
    log = dest / "radical.log"
    if not log.is_file():
        return "the game wrote no radical.log"
    text = log.read_text(encoding="utf-8", errors="replace")
    if not re.search(rf"env RADICAL_RUN_ID={re.escape(run_id)}\s*$", text, re.M):
        return f"radical.log is not this run's (it doesn't name run {run_id})"
    results = re.findall(r"RESULT exit (-?[0-9]+)", text)
    if not results:
        return "the game logged no RESULT line (it crashed or hung, or needs more --seconds)"
    if results[-1] != "0":
        return f"the game ended with RESULT exit {results[-1]}"
    want_real_clear = bool(clear_real_saves or (clear_saves and not expected_save_root))
    if want_real_clear and not re.search(r"saves cleared: ux0:data/radical/", text):
        return "--clear-real-saves: the host didn't log that it cleared the saves (a VPK from before clear_saves?)"
    if expected_save_root:
        restore_hint = (
            f"; real saves backup: {backup_dir} (restore with: "
            f"python -I tools/vita-console/run.py --host <ip> restore-saves {backup_dir})"
            if backup_dir else ""
        )
        if re.search(r"saves cleared: ux0:data/radical/", text):
            return (
                "sandbox violation: the host logged that it cleared real saves under ux0:data/radical/ "
                f"during a sandboxed run{restore_hint}"
            )
        if re.search(r"\bpersistentDataPath\b", text):
            logged = saves_folder(text)
            if not logged or not logged.startswith(expected_save_root + "/"):
                return (
                    f"sandbox mismatch: expected saves under {expected_save_root}/, but the host logged "
                    f"{logged or 'an unrecognized persistentDataPath'} (a VPK from before save_root?){restore_hint}"
                )
    if frames is not None:
        report = dest / "icall-report.txt"
        m = re.search(r"^Frames completed: ([0-9]+)", report.read_text(encoding="utf-8", errors="replace"), re.M) \
            if report.is_file() else None
        done = int(m.group(1)) if m else None
        if done != frames:
            return f"the icall report says {done if done is not None else 'no'} frames completed, not {frames}"
    return None


class _ManifestTooLarge(Exception):
    pass


def stream_sha256_or_none(c, path, max_bytes):
    """Streams `path` from the console into SHA-256 without buffering the file whole, returning (size, hex) or None
    when the file does not exist. Raises _ManifestTooLarge if FTP SIZE or streamed bytes exceed `max_bytes`."""
    sz = c.size(path)
    if sz is not None and sz > max_bytes:
        raise _ManifestTooLarge(sz)
    h = hashlib.sha256()
    total = 0

    def on_chunk(chunk):
        nonlocal total
        total += len(chunk)
        if total > max_bytes:
            raise _ManifestTooLarge(total)
        h.update(chunk)

    if hasattr(c, "ftp"):
        try:
            c.ftp().retrbinary(f"RETR {path}", on_chunk)
        except ftplib.error_perm:
            return None
        except _ManifestTooLarge:
            if hasattr(c, "_drop_ftp"):
                c._drop_ftp()
            else:
                c.close()
            raise
        return total, h.hexdigest()

    data = c.get_or_none(path)
    if data is None:
        return None
    if len(data) > max_bytes:
        raise _ManifestTooLarge(len(data))
    on_chunk(data)
    return total, h.hexdigest()


# ---- A/B scheduling, per-device comparison, and parallel orchestration ----

def _invert_schedule(seq):
    return ["B" if s == "A" else "A" for s in seq]


def _balanced_abba(pairs, start_b=False):
    seq = []
    for i in range(pairs):
        pair = ["B", "A"] if ((i % 2 == 1) ^ start_b) else ["A", "B"]
        seq.extend(pair)
    return seq


def build_ab_schedules(hosts, order="auto", pairs=2):
    """Builds per-host state schedules.
    - order='auto':
        * 1 host: balanced ABBA of length 2*pairs (default pairs=2 -> ['A','B','B','A'])
        * 2+ hosts: split `pairs` across hosts (at least 1 pair per host so each compares against itself),
          alternating start state (e.g. 2 hosts, pairs=2 -> host 0: ['A','B'], host 1: ['B','A']).
    - explicit order (e.g. 'abba', 'ab', 'A,B,B,A'):
        * host 0 runs as given, odd-indexed hosts run inverted (A <-> B) to balance order drift."""
    if not hosts:
        raise ValueError("build_ab_schedules requires at least one host")
    if pairs < 1:
        raise ValueError("--pairs must be >= 1")
    norm = (order or "auto").strip().lower()
    if norm == "auto":
        n = len(hosts)
        if n == 1:
            return {hosts[0]: _balanced_abba(pairs, start_b=False)}
        out = {}
        base, rem = divmod(max(pairs, n), n)
        for idx, h in enumerate(hosts):
            hp = base + (1 if idx < rem else 0)
            out[h] = _balanced_abba(hp, start_b=(idx % 2 == 1))
        return out

    tokens = [t.strip().upper() for t in re.split(r"[\s,]+", norm) if t.strip()]
    if len(tokens) == 1 and re.fullmatch(r"[AB]+", tokens[0]):
        seq = list(tokens[0])
    elif tokens and all(t in ("A", "B") for t in tokens):
        seq = tokens
    else:
        raise ValueError(f"invalid --order {order!r}: use auto, abba, baab, ab, ba, or comma-separated A/B")
    if "A" not in seq or "B" not in seq:
        raise ValueError(f"--order {order!r} must include both A and B")
    return {h: (list(seq) if idx % 2 == 0 else _invert_schedule(seq)) for idx, h in enumerate(hosts)}


def _mean(vals):
    return sum(vals) / len(vals) if vals else 0.0


def _pct_delta(a, b):
    return ((b - a) / a * 100.0) if a else 0.0


def _run_valid_for_ab(r):
    if r.get("rc") != 0:
        return False
    m = r.get("metrics")
    if not isinstance(m, dict):
        return False
    if not m.get("window_complete", True):
        return False
    if m.get("frame_count", 0) <= 0:
        return False
    return True


def _agg_stutter(sts):
    """The A/B state's stutter figures over its runs: the mean dropped frames a minute and 1% low, the longest frame
    interval and picture on screen. Empty when a run has none (a record from before frames_tsv.stutter)."""
    if not sts or any(not st for st in sts):
        return {}
    shown = [st["shown_max_ms"] for st in sts if st.get("shown_max_ms") is not None]
    return {
        "dropped_per_min": _mean([st["dropped_per_min"] for st in sts]),
        "dropped_source": sts[0]["dropped_source"],
        "low1_fps": _mean([st["low1_fps"] for st in sts]),
        "frame_max": max(st["frame_max"] for st in sts),
        "shown_max_ms": max(shown) if shown else None,
    }


def _sub_or_none(b, a):
    return None if a is None or b is None else b - a


def _stutter_cells(s):
    if s.get("dropped_per_min") is None:
        return ""
    shown = f", on screen max {s['shown_max_ms']:.1f}ms" if s.get("shown_max_ms") is not None else ""
    return (f" dropped={s['dropped_per_min']:.1f}/min ({s['dropped_source']}) 1%low={s['low1_fps']:.1f}fps"
            f" frame max {s['frame_max']:.1f}ms{shown}")


def summarize_ab(device_results, label_a="A", label_b="B", wall_total_s=0.0):
    """Compares each device ONLY against itself, excluding failed or incomplete-window runs, then combines
    within-device deltas across devices."""
    per_device = []
    for dev in device_results:
        host = dev["host"]
        runs = dev.get("runs", [])
        ok_runs = [r for r in runs if _run_valid_for_ab(r)]
        a_runs = [r for r in ok_runs if r["state"] == "A"]
        b_runs = [r for r in ok_runs if r["state"] == "B"]

        def agg(items):
            if not items:
                return None
            ms = [r["metrics"] for r in items]
            return {
                "n": len(items),
                "work_p50": _mean([m["work_p50"] for m in ms]),
                "work_p90": _mean([m["work_p90"] for m in ms]),
                "work_p99": _mean([m["work_p99"] for m in ms]),
                "work_max": max(m["work_max"] for m in ms),
                "fps": _mean([m["fps"] for m in ms]),
                "stalls_mean": _mean([m["stalls"] for m in ms]),
                "stalls_total": sum(m["stalls"] for m in ms),
                "p50_runs": [m["work_p50"] for m in ms],
                "fps_runs": [m["fps"] for m in ms],
                **_agg_stutter([m.get("stutter") for m in ms]),
            }

        sa, sb = agg(a_runs), agg(b_runs)
        delta = None
        pairs_weight = min(len(a_runs), len(b_runs))
        if sa and sb:
            delta = {
                "pairs": pairs_weight,
                "work_p50_ms": sb["work_p50"] - sa["work_p50"],
                "work_p50_pct": _pct_delta(sa["work_p50"], sb["work_p50"]),
                "work_p90_ms": sb["work_p90"] - sa["work_p90"],
                "work_p90_pct": _pct_delta(sa["work_p90"], sb["work_p90"]),
                "fps": sb["fps"] - sa["fps"],
                "fps_pct": _pct_delta(sa["fps"], sb["fps"]),
                "stalls": sb["stalls_mean"] - sa["stalls_mean"],
                "dropped_per_min": _sub_or_none(sb.get("dropped_per_min"), sa.get("dropped_per_min")),
                "low1_fps": _sub_or_none(sb.get("low1_fps"), sa.get("low1_fps")),
            }
        device_time_s = dev.get("device_time_s")
        if device_time_s is None:
            dep_s = (dev.get("deploy") or {}).get("elapsed_s", 0.0)
            ver_s = (dev.get("integrity") or {}).get("verify_s", 0.0)
            device_time_s = dep_s + ver_s + sum(
                ((r.get("metrics") or {}).get("phases", {}).get("wall_s", 0.0)
                 + (r.get("metrics") or {}).get("phases", {}).get("fetch_s", 0.0))
                for r in runs
            )
        per_device.append({
            "host": host,
            "deploy": dev.get("deploy"),
            "integrity": dev.get("integrity"),
            "lock_wait_s": dev.get("lock_wait_s", 0.0),
            "device_time_s": round(device_time_s, 3),
            "aborted": bool(dev.get("aborted")),
            "runs": runs,
            "A": sa,
            "B": sb,
            "delta": delta,
        })

    deltas = [d["delta"] for d in per_device if d["delta"] and d["delta"]["pairs"] > 0]
    combined = None
    if deltas:
        total_w = sum(d["pairs"] for d in deltas)
        combined = {
            "devices": len(deltas),
            "pairs": total_w,
            "work_p50_ms": sum(d["work_p50_ms"] * d["pairs"] for d in deltas) / total_w,
            "work_p50_pct": sum(d["work_p50_pct"] * d["pairs"] for d in deltas) / total_w,
            "work_p90_ms": sum(d["work_p90_ms"] * d["pairs"] for d in deltas) / total_w,
            "work_p90_pct": sum(d["work_p90_pct"] * d["pairs"] for d in deltas) / total_w,
            "fps": sum(d["fps"] * d["pairs"] for d in deltas) / total_w,
            "fps_pct": sum(d["fps_pct"] * d["pairs"] for d in deltas) / total_w,
            "stalls": sum(d["stalls"] * d["pairs"] for d in deltas) / total_w,
        }

    total_device_s = sum(d["device_time_s"] for d in per_device)
    all_ok = bool(per_device) and all(
        (not d.get("aborted")) and d["runs"] and all(_run_valid_for_ab(r) for r in d["runs"])
        and d["delta"] is not None
        for d in per_device
    )
    return {
        "label_a": label_a,
        "label_b": label_b,
        "all_passed": all_ok,
        "wall_total_s": round(wall_total_s, 3),
        "device_total_s": round(total_device_s, 3),
        "per_device": per_device,
        "combined_delta": combined,
    }


def format_ab_summary(summary):
    la, lb = summary["label_a"], summary["label_b"]
    lines = ["=== Vita Console A/B Summary ==="]
    for dev in summary["per_device"]:
        host = dev["host"]
        dep = dev.get("deploy") or {}
        integ = dev.get("integrity") or {}
        lines.append(
            f"\nDevice {host}: deploy={dep.get('method', '?')} ({dep.get('elapsed_s', 0.0):.1f}s: {dep.get('reason', '')})"
            f", lock_wait={dev.get('lock_wait_s', 0.0):.1f}s, device_time={dev.get('device_time_s', 0.0):.1f}s"
        )
        if integ:
            lines.append(
                f"  verified: build={integ.get('build_id') or '-'} eboot={(integ.get('eboot_sha256') or '-')[:16]}"
                f" shader={(integ.get('shader_cache_sha256') or 'none')[:16]}"
                f" stage={(integ.get('stage_digest') or 'none')[:16]}"
                f" subst={(integ.get('texture_subst_sha256') or 'none')[:16]}"
            )
        lines.append("  runs:")
        for r in dev["runs"]:
            m = r.get("metrics")
            st_lbl = la if r["state"] == "A" else lb
            valid = _run_valid_for_ab(r)
            why = r.get("why") or (m.get("window_error") if isinstance(m, dict) else None)
            status = "PASS" if valid else f"FAIL({why or r['rc']})"
            if not isinstance(m, dict):
                lines.append(f"    #{r['index']} [{r['state']}:{st_lbl}] {status}")
                continue
            p = m["phases"]
            boot = f"{p['boot_to_frame0_s']:.1f}s" if p.get("boot_to_frame0_s") is not None else "n/a"
            miss = f" MISSING={m['missing_frames']}" if m.get("missing_frame_count") else ""
            lines.append(
                f"    #{r['index']} [{r['state']}:{st_lbl}] {status} frames={m['frames_range']} (n={m['frame_count']}{miss})"
                f" p50={m['work_p50']:.2f}ms p90={m['work_p90']:.2f}ms fps={m['fps']:.2f}"
                f" stalls(>{m['stall_ms']:.0f}ms)={m['stalls']} (max {m['work_max']:.1f}ms)"
            )
            if m.get("stutter"):
                lines.append(f"        stutter: {frames_tsv.stutter_text(m['stutter'])}")
            lines.append(
                f"        phases: lock={p['lock_wait_s']:.1f}s deploy={p['deploy_s']:.1f}s"
                f" verify={p['verify_s']:.1f}s boot={boot} warp={p['scene_warp_s']:.1f}s"
                f" window={p['measurement_window_s']:.1f}s wall={p['wall_s']:.1f}s fetch={p['fetch_s']:.1f}s"
            )
        sa, sb, d = dev["A"], dev["B"], dev["delta"]
        if sa:
            lines.append(
                f"  State A ({la}, n={sa['n']}): p50={sa['work_p50']:.2f}ms p90={sa['work_p90']:.2f}ms"
                f" fps={sa['fps']:.2f} stalls={sa['stalls_mean']:.1f}/run ({sa['stalls_total']} total, max {sa['work_max']:.1f}ms)"
                + _stutter_cells(sa)
            )
        if sb:
            lines.append(
                f"  State B ({lb}, n={sb['n']}): p50={sb['work_p50']:.2f}ms p90={sb['work_p90']:.2f}ms"
                f" fps={sb['fps']:.2f} stalls={sb['stalls_mean']:.1f}/run ({sb['stalls_total']} total, max {sb['work_max']:.1f}ms)"
                + _stutter_cells(sb)
            )
        if d:
            lines.append(
                f"  Within-device delta ({lb} - {la} on {host}):"
                f" p50 {d['work_p50_ms']:+.2f}ms ({d['work_p50_pct']:+.2f}%),"
                f" p90 {d['work_p90_ms']:+.2f}ms ({d['work_p90_pct']:+.2f}%),"
                f" fps {d['fps']:+.2f} ({d['fps_pct']:+.2f}%),"
                f" stalls {d['stalls']:+.1f}/run"
                + (f", dropped {d['dropped_per_min']:+.1f}/min, 1% low {d['low1_fps']:+.1f} fps"
                   if d.get("dropped_per_min") is not None else "")
            )

    comb = summary.get("combined_delta")
    if comb and len(summary["per_device"]) > 1:
        lines.append(
            f"\nCombined within-device delta ({lb} - {la}, {comb['devices']} consoles, {comb['pairs']} balanced pairs):"
            f" p50 {comb['work_p50_ms']:+.2f}ms ({comb['work_p50_pct']:+.2f}%),"
            f" p90 {comb['work_p90_ms']:+.2f}ms ({comb['work_p90_pct']:+.2f}%),"
            f" fps {comb['fps']:+.2f} ({comb['fps_pct']:+.2f}%),"
            f" stalls {comb['stalls']:+.1f}/run"
        )
    lines.append(
        f"\nTotal wall: {summary['wall_total_s']:.1f} s | Total device time: {summary['device_total_s']:.1f} s"
        f" | Status: {'PASS' if summary['all_passed'] else 'FAIL'}"
    )
    return "\n".join(lines)


def _run_ab_on_console(c, meta, a, schedule, host_out, lock_wait_s=0.0, verified_cb=None, abort_path=None):
    """Runs deploy once + integrity check + scheduled A/B runs on one locked Console `c`."""
    t_dev0 = time.monotonic()
    env_a_full = _merge_env(a.env, a.env_a)
    env_b_full = _merge_env(a.env, a.env_b)
    real_saves = bool(getattr(a, "real_saves", False))
    for st_env in (env_a_full, env_b_full):
        resolve_save_mode(
            meta.title_id, list(meta.cfg_envs) + list(st_env),
            clear_saves=bool(a.clear_saves), real_saves=real_saves, clear_real_saves=False,
        )
    inputs_a = _resolve_state_inputs(meta, env_a_full)
    inputs_b = _resolve_state_inputs(meta, env_b_full)
    data_diffs = _diff_state_inputs(inputs_a, inputs_b)
    if data_diffs and not getattr(a, "allow_data_diff", False):
        raise device.Failed(
            "state A and state B resolve to different data/shader inputs (pass --allow-data-diff to compare "
            "different data packs intentionally):\n  " + "\n  ".join(data_diffs)
        )

    if _is_aborted(abort_path):
        return {
            "host": c.host, "deploy": None, "integrity": None,
            "lock_wait_s": round(lock_wait_s, 3), "device_time_s": round(time.monotonic() - t_dev0, 3),
            "aborted": True, "runs": [],
        }

    inputs_a, pack_digest_a = _validate_game_prereqs(c, meta, env_a_full, a.input)
    if data_diffs:
        inputs_b, pack_digest_b = _validate_game_prereqs(c, meta, env_b_full, a.input)
    else:
        pack_digest_b = pack_digest_a

    backup_info = backup_real_saves(
        c,
        default_save_backup_root(host_out, getattr(a, "save_backup_dir", None)),
        title_id=meta.title_id,
        reason="ab",
    )

    deploy_mode = "none" if a.no_install else a.deploy
    if deploy_mode == "none":
        _ensure_apps_stopped(c)
        deploy_info = {"method": "none", "reason": "no-install", "elapsed_s": 0.0}
    else:
        deploy_info = deploy_vpk(c, a.vpk, meta, mode=deploy_mode)

    if _is_aborted(abort_path):
        return {
            "host": c.host, "deploy": deploy_info, "integrity": None,
            "lock_wait_s": round(lock_wait_s, 3), "device_time_s": round(time.monotonic() - t_dev0, 3),
            "aborted": True, "runs": [],
        }

    is_verify_only = (deploy_info["method"] == "none")
    verify_info = verify_integrity(
        c, meta, inputs_a["data_dir"], inputs_a["texture_pack"],
        bench_mode=inputs_a["bench_mode"],
        verify_eboot_hash=is_verify_only,
        verify_app_tree=is_verify_only,
        texture_subst=inputs_a["texture_subst"],
        texture_pack_sha256=inputs_a["texture_pack_sha256"],
        shader_cache=inputs_a["shader_cache"],
        schemas=inputs_a["schemas"],
        cg_programs=inputs_a["cg_programs"],
        expect_build_id=a.expect_build_id,
        expect_data_sha=a.expect_data_sha,
        expect_shader_sha=a.expect_shader_sha,
    )
    if data_diffs:
        verify_info_b = verify_integrity(
            c, meta, inputs_b["data_dir"], inputs_b["texture_pack"],
            bench_mode=inputs_b["bench_mode"],
            verify_eboot_hash=False,
            verify_app_tree=False,
            texture_subst=inputs_b["texture_subst"],
            texture_pack_sha256=inputs_b["texture_pack_sha256"],
            shader_cache=inputs_b["shader_cache"],
            schemas=inputs_b["schemas"],
            cg_programs=inputs_b["cg_programs"],
            expect_build_id=a.expect_build_id,
        )
        verify_info["state_b"] = verify_info_b
        verify_info["verify_s"] = verify_info["verify_s"] + verify_info_b["verify_s"]

    print(
        f"[{c.host}] verified: build={verify_info['build_id']} "
        f"shader={(verify_info['shader_cache_sha256'] or 'none')[:16]} "
        f"stage={(verify_info['stage_digest'] or 'none')[:16]} "
        f"subst={(verify_info['texture_subst_sha256'] or 'none')[:16]} ({verify_info['verify_s']:.1f} s)",
        flush=True,
    )

    if verified_cb is not None:
        if not verified_cb(deploy_info, verify_info):
            return {
                "host": c.host,
                "deploy": deploy_info,
                "integrity": verify_info,
                "lock_wait_s": round(lock_wait_s, 3),
                "device_time_s": round(time.monotonic() - t_dev0, 3),
                "aborted": True,
                "runs": [],
            }

    host_out = Path(host_out)
    host_out.mkdir(parents=True, exist_ok=True)
    runs = []
    aborted = False
    for idx, state in enumerate(schedule, 1):
        if _is_aborted(abort_path):
            aborted = True
            break
        state_env = env_a_full if state == "A" else env_b_full
        pack_digest = pack_digest_a if state == "A" else pack_digest_b
        run_args = argparse.Namespace(
            vpk=a.vpk, out=str(host_out), frames=a.frames, seconds=a.seconds,
            env=state_env, input=a.input,
            system_language=getattr(a, "system_language", DEFAULT_SYSTEM_LANGUAGE),
            no_system_language=bool(getattr(a, "no_system_language", False)),
            clear_saves=a.clear_saves, real_saves=real_saves,
            clear_real_saves=False, save_backup_dir=getattr(a, "save_backup_dir", None),
            keep_cache=a.keep_cache,
            no_install=True, deploy="none", window=a.window, window_marker=a.window_marker,
            stall_ms=a.stall_ms, screen=getattr(a, "screen", "off"),
        )
        stamp = time.strftime("%Y%m%d-%H%M%S")
        dest = host_out / f"{idx:02d}-{state}-{stamp}"
        print(f"[{c.host}] run {idx}/{len(schedule)} state={state} ({a.label_a if state == 'A' else a.label_b})", flush=True)
        rc, why, metrics = _execute_game_once(
            c, meta, run_args, dest, pack_digest,
            deploy_info=(deploy_info if idx == 1 else {"method": "none", "reason": "reused", "elapsed_s": 0.0}),
            verify_info=(verify_info if idx == 1 else {"verify_s": 0.0}),
            lock_wait_s=(lock_wait_s if idx == 1 else 0.0),
            require_window=True,
            abort_path=abort_path,
            backup_info=backup_info,
        )
        runs.append({
            "index": idx,
            "state": state,
            "dir": str(dest),
            "rc": rc,
            "why": why,
            "metrics": metrics,
        })
        if why == "aborted" or _is_aborted(abort_path):
            aborted = True
            break

    return {
        "host": c.host,
        "deploy": deploy_info,
        "integrity": verify_info,
        "save_backup": backup_info,
        "lock_wait_s": round(lock_wait_s, 3),
        "device_time_s": round(time.monotonic() - t_dev0, 3),
        "aborted": aborted,
        "runs": runs,
    }


def _write_json_atomic(path, obj):
    path = Path(path)
    tmp = path.with_name(path.name + f".tmp-{secrets.token_hex(4)}")
    tmp.write_text(json.dumps(obj, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def _read_json_or_none(path):
    """Reads a JSON file written via _write_json_atomic, returning None on transient Windows sharing errors."""
    try:
        return json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def _wait_for_file(path, timeout=3600.0, poll=0.1, abort_path=None):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if abort_path and Path(abort_path).is_file():
            return None
        data = _read_json_or_none(path)
        if data is not None:
            return data
        time.sleep(poll)
    return None


def _run_ab_worker(a):
    """Internal subprocess invoked inside `lock.py run vita-device` for one console in `run.py ab`."""
    ctrl = Path(a.control_dir)
    abort_path = ctrl / "abort.json"
    acquired_at = time.time()
    lock_wait_s = max(0.0, acquired_at - float(a.spawn_epoch))
    _write_json_atomic(ctrl / "ready.json", {
        "host": a.host,
        "pid": os.getpid(),
        "acquired_at": acquired_at,
        "lock_wait_s": round(lock_wait_s, 3),
    })

    if _is_aborted(abort_path):
        return 0
    plan = _wait_for_file(ctrl / "plan.json", timeout=600.0, abort_path=abort_path)
    if plan is None:
        return 0

    meta = inspect_vpk(plan["vpk"])
    ab_ns = argparse.Namespace(**plan["args"])
    c = None
    try:
        c = device.Console(a.host, screen=getattr(ab_ns, "screen", "off"))
        device.settle_runs(c)
        device.reconcile(c)

        def on_verified(deploy_info, verify_info):
            _write_json_atomic(ctrl / "verified.json", {
                "ok": True,
                "host": a.host,
                "deploy": deploy_info,
                "integrity": verify_info,
            })
            if plan.get("barrier"):
                go = _wait_for_file(ctrl / "go.json", timeout=1800.0, abort_path=abort_path)
                return bool(go and go.get("go"))
            return not _is_aborted(abort_path)

        res = _run_ab_on_console(
            c, meta, ab_ns, plan["schedule"], plan["host_out"],
            lock_wait_s=lock_wait_s, verified_cb=on_verified, abort_path=abort_path,
        )
        _write_json_atomic(ctrl / "result.json", {"ok": True, "result": res})
        return 0 if (not res.get("aborted") and all(_run_valid_for_ab(r) for r in res["runs"])) else 1
    except KeyboardInterrupt:
        _write_json_atomic(ctrl / "result.json", {"ok": False, "host": a.host, "error": "interrupted"})
        return 130
    except (device.Failed, SystemExit, Exception) as e:
        msg = str(e)
        if not (ctrl / "verified.json").is_file():
            _write_json_atomic(ctrl / "verified.json", {"ok": False, "host": a.host, "error": msg})
        _write_json_atomic(ctrl / "result.json", {"ok": False, "host": a.host, "error": msg})
        print(f"[{a.host}] ERROR: {msg}", file=sys.stderr, flush=True)
        return 1
    finally:
        if c is not None:
            c.close()


def _host_slug(host):
    return re.sub(r"[^A-Za-z0-9_.-]+", "_", host)


def _worker_holds_lock(host, proc):
    """True when `proc` (lock.py) currently holds `host`'s lock file, even before _ab-worker writes ready.json."""
    try:
        text = device.lock_file(host).read_text(encoding="utf-8", errors="replace")
    except (device.Failed, OSError):
        return False
    return bool(re.search(rf"^pid {proc.pid} \d+$", text, re.M))


class _WorkerPool:
    """Tracks every spawned lock.py wrapper from spawn time so interrupts never strand workers or skip cleanup."""

    def __init__(self):
        self._entries = {}  # host -> (proc, ctrl_dir)

    def add(self, host, proc, ctrl_dir):
        self._entries[host] = (proc, Path(ctrl_dir))

    def shutdown(self, hosts=None, grace_s=CLEANUP_WAIT_SECONDS, non_ready_s=NON_READY_WAIT_SECONDS):
        targets = list(self._entries) if hosts is None else [h for h in hosts if h in self._entries]
        if not targets:
            return
        pending = {}
        for h in targets:
            p, cdir = self._entries[h]
            if p.poll() is None:
                pending[h] = (p, cdir)
                try:
                    _write_json_atomic(cdir / "abort.json", {"abort": True})
                except OSError:
                    pass

        t0 = time.monotonic()
        ready = {
            h for h, (p, cdir) in pending.items()
            if (cdir / "ready.json").is_file() or _worker_holds_lock(h, p)
        }

        while pending:
            now = time.monotonic()
            for h in list(pending):
                p, cdir = pending[h]
                if p.poll() is not None:
                    del pending[h]
                    ready.discard(h)
                    continue
                if h not in ready and ((cdir / "ready.json").is_file() or _worker_holds_lock(h, p)):
                    ready.add(h)

            if now - t0 >= non_ready_s:
                for h in list(pending):
                    if h not in ready:
                        p, cdir = pending[h]
                        if (cdir / "ready.json").is_file() or _worker_holds_lock(h, p):
                            ready.add(h)
                            continue
                        if p.poll() is None:
                            try:
                                p.terminate()
                            except OSError:
                                pass
                        try:
                            p.wait(timeout=5)
                        except subprocess.TimeoutExpired:
                            try:
                                p.kill()
                                p.wait(timeout=5)
                            except OSError:
                                pass
                        del pending[h]

            if not pending or (now - t0) >= grace_s:
                break
            try:
                time.sleep(0.1)
            except KeyboardInterrupt:
                # Keep waiting for worker cleanup (title quit, run.txt removal, lock release) up to grace_s.
                pass

        for h, (p, _) in list(pending.items()):
            if p.poll() is None:
                try:
                    p.terminate()
                except OSError:
                    pass
            try:
                p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                try:
                    p.kill()
                    p.wait(timeout=5)
                except OSError:
                    pass

        for h in targets:
            self._entries.pop(h, None)


def _spawn_ab_worker(host, ctrl_dir, holder, wait_s):
    ctrl_dir = Path(ctrl_dir)
    ctrl_dir.mkdir(parents=True, exist_ok=True)
    env = device.wrapper_env(host)
    spawn_epoch = time.time()
    cmd = [
        sys.executable, "-I", str(device.LOCK_TOOL),
        "run", device.LOCK, holder, "--wait", str(wait_s), "--",
        sys.executable, "-I", str(Path(__file__).resolve()),
        "--host", host, "_ab-worker",
        "--control-dir", str(ctrl_dir),
        "--spawn-epoch", f"{spawn_epoch:.6f}",
    ]
    popen_kw = {"env": env}
    if os.name == "nt":
        # Isolate from coordinator Ctrl-C so abort.json drives orderly title quit, run.txt removal, and lock release.
        popen_kw["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
    else:
        popen_kw["start_new_session"] = True
    return subprocess.Popen(cmd, **popen_kw)


def _acquire_ab_workers(hosts, ctrl_root, holder, wait_s, pool=None):
    """Spawns lock-wrapped workers for `hosts`. First tries non-blocking acquisition so busy consoles are skipped
    when another console is free. If all requested consoles are busy and wait_s > 0, waits for the first free one."""
    candidates = []
    for h in hosts:
        try:
            device.wrapper_env(h)
        except device.Failed as e:
            print(f"skipping {h}: {e}", flush=True)
            continue
        candidates.append(h)
    if not candidates:
        raise device.Failed("no usable console available from the requested --host list")

    owned_pool = pool is None
    if pool is None:
        pool = _WorkerPool()

    def launch_wave(wave_hosts, wave_wait, probe_grace):
        procs = {}
        for h in wave_hosts:
            cdir = ctrl_root / _host_slug(h)
            if cdir.exists():
                for f in cdir.glob("*.json"):
                    f.unlink(missing_ok=True)
            p = _spawn_ab_worker(h, cdir, holder, wave_wait)
            pool.add(h, p, cdir)
            procs[h] = (p, cdir)
        acquired = {}
        busy = {}
        deadline = time.monotonic() + probe_grace
        first_acq = None
        while len(acquired) + len(busy) < len(procs):
            now = time.monotonic()
            for h, (p, cdir) in procs.items():
                if h in acquired or h in busy:
                    continue
                ready_data = _read_json_or_none(cdir / "ready.json")
                if ready_data is not None:
                    acquired[h] = (p, cdir, ready_data)
                    if first_acq is None:
                        first_acq = now
                elif p.poll() is not None:
                    busy[h] = p.returncode
            if wave_wait > 0 and first_acq is not None and (now - first_acq) >= 2.0:
                break
            if now >= deadline:
                break
            time.sleep(0.1)

        # Cleanly cancel any worker that did not acquire in time (promoting if ready.json lands during grace).
        non_acquired = [h for h in wave_hosts if h not in acquired]
        pool.shutdown(hosts=non_acquired)
        return acquired, busy

    try:
        acquired, busy = launch_wave(candidates, wave_wait=0, probe_grace=10.0)
        if acquired:
            for h, rc in busy.items():
                why = "busy (lock held)" if rc == LOCK_NOT_TAKEN else f"exited {rc}"
                print(f"{h} is {why}; continuing with {', '.join(acquired)}", flush=True)
            return acquired

        if wait_s <= 0:
            raise device.Failed(f"all requested consoles are busy ({', '.join(candidates)}) and --wait is 0")

        print(f"all requested consoles are busy ({', '.join(candidates)}); waiting up to {wait_s:.0f} s for a free one",
              flush=True)
        acquired, _ = launch_wave(candidates, wave_wait=wait_s, probe_grace=wait_s + 10.0)
        if not acquired:
            raise device.Failed(f"no console became free within {wait_s:.0f} s")
        return acquired
    except BaseException:
        if owned_pool:
            pool.shutdown()
        raise


def run_ab(hosts, a):
    """Orchestrates a single-install interleaved A/B on one or more PS Vita consoles."""
    # Validate all hosts, local inputs, and state A/B input parity before acquiring any lock.
    for h in hosts:
        device.lock_file(h)
    meta = inspect_vpk(a.vpk)
    if not meta.has_eboot:
        sys.exit(f"{a.vpk}: VPK has no eboot.bin")
    if a.input and not Path(a.input).is_file():
        sys.exit(f"no input script: {a.input}")
    if a.window is not None:
        parse_window_spec(a.window)
    build_ab_schedules(hosts, order=a.order, pairs=a.pairs)

    env_a_full = _merge_env(a.env, a.env_a)
    env_b_full = _merge_env(a.env, a.env_b)
    real_saves = bool(getattr(a, "real_saves", False))
    for st_env in (env_a_full, env_b_full):
        resolve_save_mode(
            meta.title_id, list(meta.cfg_envs) + list(st_env),
            clear_saves=bool(a.clear_saves), real_saves=real_saves, clear_real_saves=False,
        )
    inputs_a = _resolve_state_inputs(meta, env_a_full)
    inputs_b = _resolve_state_inputs(meta, env_b_full)
    data_diffs = _diff_state_inputs(inputs_a, inputs_b)
    if data_diffs and not getattr(a, "allow_data_diff", False):
        raise device.Failed(
            "state A and state B resolve to different data/shader inputs (pass --allow-data-diff to compare "
            "different data packs intentionally):\n  " + "\n  ".join(data_diffs)
        )

    backup_root = str(default_save_backup_root(a.out, getattr(a, "save_backup_dir", None)))
    out_root = Path(a.out) / time.strftime("%Y%m%d-%H%M%S-ab")
    out_root.mkdir(parents=True, exist_ok=False)
    t_wall0 = time.monotonic()

    # Single host already running inside lock.py run vita-device: run directly in-process.
    if len(hosts) == 1:
        already_locked = False
        try:
            device.require_lock(hosts[0])
            already_locked = True
        except device.Failed:
            already_locked = False
        if already_locked:
            sched = build_ab_schedules(hosts, order=a.order, pairs=a.pairs)[hosts[0]]
            a_local = argparse.Namespace(**vars(a))
            a_local.save_backup_dir = backup_root
            c = device.Console(hosts[0], screen=a.screen)
            try:
                device.settle_runs(c)
                device.reconcile(c)
                dev_res = _run_ab_on_console(
                    c, meta, a_local, sched, out_root / _host_slug(hosts[0]),
                    lock_wait_s=float(getattr(a, "lock_wait_s", 0.0) or 0.0),
                )
            finally:
                c.close()
            summary = summarize_ab([dev_res], label_a=a.label_a, label_b=a.label_b,
                                   wall_total_s=time.monotonic() - t_wall0)
            text = format_ab_summary(summary)
            (out_root / "ab-summary.txt").write_text(text + "\n", encoding="utf-8")
            (out_root / "ab-summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
            print("\n" + text, flush=True)
            print(f"summary: {out_root / 'ab-summary.txt'}", flush=True)
            return 0 if summary["all_passed"] else 1

    # Acquire locks via lock.py (one subprocess per console, parallel when 2+ consoles are free).
    # One _WorkerPool + finally governs BOTH lock acquisition and execution so cancellation never strands locks.
    ctrl_root = out_root / "_control"
    ctrl_root.mkdir(parents=True, exist_ok=True)
    holder = a.holder or f"radical-ab: {meta.title_id} A/B"
    pool = _WorkerPool()
    prev_handlers = {}

    def _on_cancel_signal(signum, _frame):
        raise KeyboardInterrupt(f"signal {signum}")

    for sig_name in ("SIGTERM", "SIGBREAK"):
        sig = getattr(signal, sig_name, None)
        if sig is not None:
            try:
                prev_handlers[sig] = signal.getsignal(sig)
                signal.signal(sig, _on_cancel_signal)
            except (OSError, ValueError):
                pass
    try:
        acquired = _acquire_ab_workers(hosts, ctrl_root, holder, a.wait, pool=pool)
        active_hosts = [h for h in hosts if h in acquired]
        schedules = build_ab_schedules(active_hosts, order=a.order, pairs=a.pairs)
        use_barrier = len(active_hosts) > 1

        plan_args = {
            "vpk": str(Path(a.vpk).resolve()),
            "frames": a.frames,
            "seconds": a.seconds,
            "env": list(a.env),
            "env_a": list(a.env_a),
            "env_b": list(a.env_b),
            "label_a": a.label_a,
            "label_b": a.label_b,
            "input": str(Path(a.input).resolve()) if a.input else None,
            "system_language": getattr(a, "system_language", DEFAULT_SYSTEM_LANGUAGE),
            "no_system_language": bool(getattr(a, "no_system_language", False)),
            "clear_saves": a.clear_saves,
            "real_saves": real_saves,
            "save_backup_dir": backup_root,
            "keep_cache": a.keep_cache,
            "no_install": a.no_install,
            "deploy": a.deploy,
            "window": a.window,
            "window_marker": a.window_marker,
            "stall_ms": a.stall_ms,
            "expect_build_id": a.expect_build_id,
            "expect_data_sha": a.expect_data_sha,
            "expect_shader_sha": a.expect_shader_sha,
            "allow_data_diff": bool(getattr(a, "allow_data_diff", False)),
            "screen": a.screen,
        }

        for h in active_hosts:
            _, cdir, _ = acquired[h]
            _write_json_atomic(cdir / "plan.json", {
                "vpk": plan_args["vpk"],
                "args": plan_args,
                "schedule": schedules[h],
                "host_out": str((out_root / _host_slug(h)).resolve()),
                "barrier": use_barrier,
            })

        if use_barrier:
            verified_reports = []
            errors = []
            for h in active_hosts:
                p, cdir, _ = acquired[h]
                vpath = cdir / "verified.json"
                vdata = None
                while vdata is None:
                    vdata = _read_json_or_none(vpath)
                    if vdata is not None or p.poll() is not None:
                        break
                    time.sleep(0.1)
                if vdata is None:
                    vdata = _read_json_or_none(vpath)
                if vdata is None:
                    errors.append(f"{h}: worker exited ({p.returncode}) before completing deploy/verification")
                    continue
                if not vdata.get("ok"):
                    errors.append(f"{h}: {vdata.get('error', 'verification failed')}")
                else:
                    verified_reports.append(vdata["integrity"])
            if not errors:
                try:
                    check_cross_console_integrity(verified_reports, allow_stage_diff=getattr(a, "allow_stage_diff", False))
                except device.Failed as e:
                    errors.append(str(e))
            if errors:
                pool.shutdown()
                raise device.Failed("A/B aborted before first run:\n  " + "\n  ".join(errors))
            for h in active_hosts:
                _, cdir, _ = acquired[h]
                _write_json_atomic(cdir / "go.json", {"go": True})

        while any(acquired[h][0].poll() is None for h in active_hosts):
            time.sleep(0.2)
    finally:
        pool.shutdown()
        for sig, prev in prev_handlers.items():
            try:
                signal.signal(sig, prev)
            except (OSError, ValueError):
                pass

    device_results = []
    worker_errors = []
    for h in active_hosts:
        p, cdir, _ = acquired[h]
        rpath = cdir / "result.json"
        if not rpath.is_file():
            worker_errors.append(f"{h}: worker exited {p.returncode} without writing result.json")
            continue
        rdata = json.loads(rpath.read_text(encoding="utf-8"))
        if not rdata.get("ok"):
            worker_errors.append(f"{h}: {rdata.get('error', 'worker failed')}")
            continue
        device_results.append(rdata["result"])

    if worker_errors and not device_results:
        raise device.Failed("\n".join(worker_errors))

    summary = summarize_ab(device_results, label_a=a.label_a, label_b=a.label_b,
                           wall_total_s=time.monotonic() - t_wall0)
    if worker_errors:
        summary["all_passed"] = False
        summary["worker_errors"] = worker_errors
    text = format_ab_summary(summary)
    if worker_errors:
        text += "\nWorker errors:\n  " + "\n  ".join(worker_errors)
    (out_root / "ab-summary.txt").write_text(text + "\n", encoding="utf-8")
    (out_root / "ab-summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print("\n" + text, flush=True)
    print(f"summary: {out_root / 'ab-summary.txt'}", flush=True)
    return 0 if summary["all_passed"] else 1


def run_probes(c, a):
    title, _ = vpk_info(a.vpk)
    if title != PROBE_TITLE:
        sys.exit(f"{a.vpk} is {title}, not the engine probes ({PROBE_TITLE})")
    if bool(a.texture_pack) != bool(a.texture_pack_sha256):
        sys.exit("--texture-pack and --texture-pack-sha256 go together")
    if a.texture_pack:
        if not valid_data_path(a.texture_pack) or ".." in a.texture_pack:
            sys.exit(f"--texture-pack {a.texture_pack!r} is not a valid file path inside ux0:radical-data (no '..' anywhere)")
        if not re.fullmatch(r"[0-9a-f]{64}", a.texture_pack_sha256):
            sys.exit("--texture-pack-sha256 takes 64 hex digits")
        if len(f"{a.texture_pack_sha256} {a.texture_pack}") > PROBE_REQUEST_MAX_BYTES:
            sys.exit(f"--texture-pack request exceeds the Vita probe's {PROBE_REQUEST_MAX_BYTES}-byte limit")
        try:
            res = stream_sha256_or_none(c, a.texture_pack, PROBE_MANIFEST_MAX_BYTES)
        except _ManifestTooLarge as e:
            sys.exit(f"--texture-pack {a.texture_pack} on {c.host} exceeds the Vita probe's 64 MiB limit ({e.args[0]} bytes)")
        if res is None:
            sys.exit(f"--texture-pack {a.texture_pack} isn't on {c.host}: stage it with the port's tool")
        _, got = res
        if got != a.texture_pack_sha256:
            sys.exit(f"--texture-pack {a.texture_pack} on {c.host} has SHA-256 {got}, not {a.texture_pack_sha256}")
    dest = Path(a.out) / time.strftime("%Y%m%d-%H%M%S-console")
    dest.mkdir(parents=True, exist_ok=False)
    c.cmd("quit all", timeout=5)
    if not a.no_install:
        print(c.install(a.vpk), flush=True)
    empty_folder(c, PROBE_OUT, keep=("shader-cache",) if a.keep_cache else ())
    if a.texture_pack:
        c.put_bytes(f"{a.texture_pack_sha256} {a.texture_pack}\n".encode(), PROBE_REQUEST)
    device.mark_run(c, PROBE_TITLE, dest.name)
    try:
        with open(dest / "perf.txt", "w", encoding="utf-8") as perf:
            data, secs, how = launch_and_wait(c, PROBE_TITLE, f"{PROBE_OUT}/log.txt", rb"RESULT (PASS|FAIL)",
                                              a.seconds, perf)
    finally:
        device.end_run(c, PROBE_TITLE)
        if a.texture_pack:
            try:
                c.remove(PROBE_REQUEST)
            except Exception:
                pass
        c.rest()
    print(f"{how} after {secs:.0f} s", flush=True)
    fetch_folder(c, PROBE_OUT, dest, skip=("shader-cache",))
    print(f"results: {dest}")
    text = (dest / "log.txt").read_text(encoding="utf-8", errors="replace") if (dest / "log.txt").is_file() else ""
    ok = "RESULT PASS" in text
    print("PASS" if ok else "FAIL: " + (re.findall(r"RESULT \w+", text) or [how])[-1])
    return 0 if ok else 1


def _parse_hosts(raw_hosts):
    out = []
    for item in raw_hosts:
        for h in item.split(","):
            h = h.strip()
            if h and h not in out:
                out.append(h)
    return out


def _validate_env_list(envs, flag="--env"):
    for e in envs:
        if not re.fullmatch(r"RADICAL_[A-Z0-9_]+=[A-Za-z0-9_.,:/=+@-]*", e) or e.startswith((
            "RADICAL_RUN_ID=",
            "RADICAL_INPUT_SCRIPT=",
            "RADICAL_SAVE_ROOT=",
        )):
            sys.exit(
                f"{flag} takes RADICAL_NAME=value, and not RADICAL_RUN_ID, RADICAL_INPUT_SCRIPT or RADICAL_SAVE_ROOT: {e}"
            )


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], allow_abbrev=False)
    ap.add_argument("--host", action="append", required=True,
                    help="console address (no default); repeat or comma-separate for parallel `ab`")
    sub = ap.add_subparsers(dest="what", required=True)

    g = sub.add_parser("game")
    g.add_argument("--frames", type=int)
    g.add_argument("--env", action="append", default=[])
    g.add_argument("--input")
    g.add_argument("--system-language", default=DEFAULT_SYSTEM_LANGUAGE,
                   help="pin Application.systemLanguage via RADICAL_SYSTEM_LANGUAGE (default: English; "
                        "pass 'none' or 'system' to use the console's own language)")
    g.add_argument("--no-system-language", action="store_true",
                   help="do not set RADICAL_SYSTEM_LANGUAGE; use the console's own system language")
    g.add_argument("--clear-saves", action="store_true",
                   help="clear the sandboxed save folder before launch (never touches ux0:data/radical)")
    g.add_argument("--real-saves", action="store_true",
                   help="use real player saves under ux0:data/radical/ instead of the sandbox (backed up first)")
    g.add_argument("--clear-real-saves", action="store_true",
                   help="DANGER: back up ux0:data/radical/ then clear this game's real save folder before launch")
    g.add_argument("--save-backup-dir",
                   help="directory for pre-run backups of ux0:data/radical/ (default: <work>/save-backups)")
    g.add_argument("--deploy", choices=("auto", "full", "none"), default="auto")
    g.add_argument("--window", help="measurement window FIRST-LAST for frames.tsv summary")
    g.add_argument("--window-marker", default=DEFAULT_WINDOW_MARKER)
    g.add_argument("--stall-ms", type=float, default=DEFAULT_STALL_MS)
    g.add_argument("--verify", action="store_true", help="verify eboot, shader cache and staged data before running")
    g.add_argument("--expect-build-id")
    g.add_argument("--expect-data-sha")
    g.add_argument("--expect-shader-sha")
    g.add_argument("--lock-wait-s", type=float, default=0.0, help=argparse.SUPPRESS)

    ab = sub.add_parser("ab")
    ab.add_argument("--frames", type=int)
    ab.add_argument("--env", action="append", default=[], help="shared env applied to both A and B")
    ab.add_argument("--env-a", action="append", default=[], help="env override for state A")
    ab.add_argument("--env-b", action="append", default=[], help="env override for state B")
    ab.add_argument("--label-a", default="A")
    ab.add_argument("--label-b", default="B")
    ab.add_argument("--input")
    ab.add_argument("--system-language", default=DEFAULT_SYSTEM_LANGUAGE,
                    help="pin Application.systemLanguage via RADICAL_SYSTEM_LANGUAGE (default: English; "
                         "pass 'none' or 'system' to use the console's own language)")
    ab.add_argument("--no-system-language", action="store_true",
                    help="do not set RADICAL_SYSTEM_LANGUAGE; use the console's own system language")
    ab.add_argument("--clear-saves", action="store_true",
                    help="clear the sandboxed save folder before each run (never touches ux0:data/radical)")
    ab.add_argument("--real-saves", action="store_true",
                    help="use real player saves under ux0:data/radical/ instead of the sandbox (backed up first)")
    ab.add_argument("--save-backup-dir",
                    help="directory for pre-run backups of ux0:data/radical/ (default: <work>/save-backups)")
    ab.add_argument("--deploy", choices=("auto", "full", "none"), default="auto")
    ab.add_argument("--order", default="auto", help="auto (ABBA on 1 console; AB + BA on 2) or explicit e.g. abba, ab")
    ab.add_argument("--pairs", type=int, default=2, help="number of balanced A/B pairs total (default 2 -> 4 runs)")
    ab.add_argument("--window", help="measurement window FIRST-LAST (default: from log frames=LO-HI or 10-end)")
    ab.add_argument("--window-marker", default=DEFAULT_WINDOW_MARKER)
    ab.add_argument("--stall-ms", type=float, default=DEFAULT_STALL_MS)
    ab.add_argument("--expect-build-id")
    ab.add_argument("--expect-data-sha")
    ab.add_argument("--expect-shader-sha")
    ab.add_argument("--allow-stage-diff", action="store_true",
                    help="allow differing .radical-stage digests across consoles when eboot, shader cache, and texture packs match")
    ab.add_argument("--allow-data-diff", action="store_true",
                    help="allow state A and state B to resolve to different data, texture pack, or shader cache inputs")
    ab.add_argument("--wait", type=float, default=1800.0, help="seconds to wait if all consoles are busy (default 1800)")
    ab.add_argument("--holder", help='lock holder label: "<you>: <purpose>"')
    ab.add_argument("--lock-wait-s", type=float, default=0.0, help=argparse.SUPPRESS)

    w = sub.add_parser("_ab-worker", help=argparse.SUPPRESS)
    w.add_argument("--control-dir", required=True)
    w.add_argument("--spawn-epoch", required=True)

    p = sub.add_parser("probes")
    p.add_argument("--texture-pack")
    p.add_argument("--texture-pack-sha256")

    rs = sub.add_parser("restore-saves")
    rs.add_argument("backup_dir", help="backup folder created by run.py (or a manual save backup folder)")
    rs.add_argument("--product", help="restore only this <product> folder (or target name for a manifestless folder)")
    rs.add_argument("--clear-existing", action="store_true",
                    help="empty the target ux0:data/radical/<product> folder before uploading backup files")

    for s in (g, ab, p):
        s.add_argument("--screen", choices=("off", "on"), default="off",
                       help="off (default): the game shows black while it runs (RADICAL_VITA_SCREEN=off) and the "
                            "display goes off after the run; on: the screen as it was")
        s.add_argument("--vpk", required=True)
        s.add_argument("--out", required=True)
        s.add_argument("--seconds", type=int, default=600)
        s.add_argument("--keep-cache", action="store_true")
        s.add_argument("--no-install", action="store_true")

    a = ap.parse_args(argv)
    hosts = _parse_hosts(a.host)
    if not hosts:
        sys.exit("no console host given")
    if a.what in ("game", "probes", "restore-saves", "_ab-worker") and len(hosts) != 1:
        sys.exit(f"{a.what} takes exactly one --host, got {len(hosts)}: {', '.join(hosts)}")

    _validate_env_list(getattr(a, "env", []), "--env")
    _validate_env_list(getattr(a, "env_a", []), "--env-a")
    _validate_env_list(getattr(a, "env_b", []), "--env-b")
    if a.what in ("game", "ab"):
        try:
            resolve_system_language([], a.system_language, a.no_system_language)
        except ValueError as e:
            sys.exit(str(e))

    if a.what == "_ab-worker":
        a.host = hosts[0]
        return _run_ab_worker(a)

    try:
        if a.what == "ab":
            return run_ab(hosts, a)
        a.host = hosts[0]
        c = device.Console(a.host, screen=getattr(a, "screen", "off"))
        device.settle_runs(c)  # what earlier runs and stagings left, before anything else
        device.reconcile(c)
        if a.what == "game":
            rc = run_game(c, a)
        elif a.what == "probes":
            rc = run_probes(c, a)
        else:
            restore_saves(c, a.backup_dir, product=a.product, clear_existing=a.clear_existing)
            rc = 0
        c.close()
    except (device.Failed, ValueError) as e:
        sys.exit(str(e))
    return rc


if __name__ == "__main__":
    sys.exit(main())
