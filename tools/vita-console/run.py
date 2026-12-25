"""Runs a Radical VPK on a PS Vita console and fetches what it wrote: the console's counterpart of
tools/recovered/vita_emu.sh (a game) and tools/vita-engine/emu.sh (the engine probes).

    python -I tools/vita-console/run.py --host <ip> game --vpk <file> --out <dir> [--frames N] [--seconds S]
        [--env RADICAL_NAME=value]... [--input <script>] [--calls <file>] [--system-language LANG | --no-system-language]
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
- A full install of a VPK of 128 MiB or more unpacked first checks that ux0: has room for it (console agent df).

Self-contained VPKs (radical-game.txt with `data app0:/...`, the browser builders' layout) need nothing staged: game and
ab check the VPK's own data, schemas and texture packs, then the installed app tree (file set, sizes, key files'
SHA-256; every file with --no-install) where they would check ux0:radical-data.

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

# Pure frames.tsv / phase / A-B math lives in run_metrics.py; run.py re-exports it so callers and tests keep
# importing these names from here.
from run_metrics import (  # noqa: E402,F401
    DEFAULT_STALL_MS,
    DEFAULT_WINDOW_MARKER,
    _quantile,
    parse_window_spec,
    read_frames_tsv,
    _format_frame_ranges,
    parse_run_metrics,
    format_phases_line,
    _invert_schedule,
    _balanced_abba,
    build_ab_schedules,
    _mean,
    _pct_delta,
    _run_valid_for_ab,
    _agg_stutter,
    _sub_or_none,
    _stutter_cells,
    summarize_ab,
    format_ab_summary,
)

# Deploy and its FTP helpers (tree listing, streamed SHA-256, eboot swap) live in console_deploy.py; re-exported
# here like run_metrics.
from console_deploy import (  # noqa: E402,F401
    EBOOT_MAX_BYTES,
    PROMOTER_FILES,
    plain_entries,
    remove_if_present,
    _ManifestTooLarge,
    stream_sha256_or_none,
    _IncompleteListing,
    _EbootSwapFailed,
    list_tree,
    _is_promoter_extra,
    _hash_order_key,
    _iter_remote_sha256,
    _put_vpk_entry,
    _rename_checked,
    _FTP_ERRORS,
    _atomic_replace_eboot,
    _ensure_apps_stopped,
    _compare_non_eboot,
    INSTALL_ROOM_CHECK_BYTES,
    install_room_needed,
    ensure_room_for_install,
    verify_livearea_appmeta,
    deploy_vpk,
)

PROBE_TITLE = "RDCL00010"
PROBE_OUT = "ux0:data/radical-engine"
PROBE_REQUEST = "ux0:radical-data/texture-pack.request"
REAL_SAVES_ROOT = "ux0:data/radical"
SANDBOX_SAVES_ROOT = "ux0:data/radical-test"
BACKUP_MANIFEST = "backup-manifest.json"
MANIFEST_MAX_BYTES = 64 << 20        # runtime/render/texture_pack.cpp & hosts/vita/main.cpp: 64 MiB limit
PROBE_MANIFEST_MAX_BYTES = MANIFEST_MAX_BYTES
PROBE_REQUEST_MAX_BYTES = 399        # hosts/vita/main.cpp: char buf[400], fread(..., sizeof buf - 1, ...)
SHADER_CACHE_MAX_BYTES = 64 << 20    # safety cap for streaming shader-cache.bin hash over FTP
STAGE_META_FILES = frozenset((
    ".radical-stage",
    ".radical-stage.json",
    ".radical-stager",
    ".radical-retired",
))
STAGE_HASH_SMALL_BYTES = 4096        # always content-hash tiny staged files against .radical-stage.json
CLEANUP_WAIT_SECONDS = 45.0          # wait for worker quit/run.txt cleanup + lock release before escalating to kill
NON_READY_WAIT_SECONDS = 3.0         # grace period for a worker that may have just acquired its lock
WORKER_READY_GRACE_SECONDS = 30.0    # wait for 2-hop lock.py -> _ab-worker startup to write ready.json
WORKER_JOIN_WINDOW_SECONDS = 2.0     # after first acquire in a --wait wave, let other free consoles join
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


def valid_data_path(path):
    """A path inside ux0:radical-data/, made of plain names (no .., no trailing or doubled slashes)."""
    return (bool(re.fullmatch(r"ux0:radical-data/[A-Za-z0-9_./-]+", path))
            and all(device.plain_name(p) for p in path.split(":", 1)[1].split("/")))


# ---- self-contained VPKs: radical-game.txt points data (and schemas, packs) into app0: ----

def is_app0(path):
    return (path or "").strip().lower().startswith("app0:")


def app0_rel(path):
    """The path inside the installed app (ux0:app/<TITLE>/) of an app0: path ("app0:/data" and "app0:data" are both
    "data"), or None for any other path. Raises device.Failed unless it is made of plain names."""
    p = (path or "").strip()
    if not is_app0(p):
        return None
    rel = p[5:].strip("/")
    if not rel or not all(device.plain_name(x) for x in rel.split("/")):
        raise device.Failed(f"{path!r} is not a file or folder inside app0:")
    return rel


def vpk_has(meta, rel):
    """True if the VPK holds the file `rel` or files under the folder `rel` (case-insensitively)."""
    low = rel.lower()
    return low in meta.entries or any(k.startswith(low + "/") for k in meta.entries)


def vpk_read(meta, rel):
    """The bytes of the VPK entry `rel` (case-insensitive), or None."""
    ent = meta.entries.get(rel.lower())
    if ent is None:
        return None
    with zipfile.ZipFile(meta.path) as z:
        return z.read(ent[0])


def vpk_data_digest(meta, data_rel):
    """A digest of the game data a self-contained VPK carries: SHA-256 over every file under `data_rel` (its path
    below the folder and its SHA-256, sorted). It stands where a staged folder's .radical-stage digest does (the A/B
    cross-console check, --expect-data-sha)."""
    prefix = data_rel.lower() + "/"
    h = hashlib.sha256()
    for low in sorted(k for k in meta.entries if k.startswith(prefix)):
        h.update(f"{low[len(prefix):]}\0{meta.entries[low][2]}\n".encode("utf-8"))
    return h.hexdigest()


def _verify_app0_data(c, meta, data_rel, tree=None, texture_subst="", texture_pack="", texture_pack_sha256=""):
    """The self-contained counterpart of _verify_staged_data: the game data is in the VPK (app0:<data_rel>), so the
    VPK is the record. Checks the VPK carries the data (globalgamemanagers) and a consistent texture substitution
    pack (radical-textures.required against the manifest's SHA-256), then the installed app tree on the console:
    the exact file set of the VPK (ignoring only the promoter's files), every size, and the SHA-256 of the key and
    small files (radical-game.txt, globalgamemanagers, the texture manifests, files <= STAGE_HASH_SMALL_BYTES).
    `tree` is the app tree when the caller already compared every file by SHA-256 (_compare_non_eboot); then only
    the VPK-side checks run. Returns (data digest, texture subst SHA-256, texture pack SHA-256)."""
    app_dir = f"ux0:app/{meta.title_id}"
    prefix = data_rel.lower() + "/"
    data_marker = None
    for cand in ("globalgamemanagers", "data.unity3d"):
        if prefix + cand in meta.entries:
            data_marker = prefix + cand
            break
    if data_marker is None:
        raise device.Failed(f"{meta.path}: no game data in the VPK at app0:/{data_rel} (no globalgamemanagers or data.unity3d)")
    hash_keys = {"radical-game.txt", data_marker}

    # Effective texture substitution pack
    req_raw = vpk_read(meta, prefix + "radical-textures.required")
    req_subst = req_raw.decode("utf-8", "replace").strip().splitlines()[0].strip().lower() if req_raw else ""
    if req_raw is not None:
        hash_keys.add(prefix + "radical-textures.required")
    texture_subst_sha = ""
    eff_subst = (texture_subst or "").strip()
    if eff_subst.lower() == "none":
        if req_subst:
            raise device.Failed(
                f"{meta.path}: app0:/{data_rel}/radical-textures.required expects {req_subst[:16]}, "
                "but RADICAL_TEXTURE_SUBST is 'none'"
            )
    elif eff_subst and not is_app0(eff_subst):
        if not valid_data_path(eff_subst):
            raise device.Failed(f"{c.host}: texture_subst {eff_subst!r} is not inside ux0:radical-data or app0:")
        try:
            res = stream_sha256_or_none(c, eff_subst, MANIFEST_MAX_BYTES)
        except _ManifestTooLarge as e:
            raise device.Failed(f"{c.host}: {eff_subst} exceeds 64 MiB limit ({e.args[0]} bytes)")
        if res is None:
            raise device.Failed(f"{c.host}: texture substitution manifest {eff_subst} is missing")
        texture_subst_sha = res[1]
    else:
        sub_rel = app0_rel(eff_subst) if eff_subst else f"{data_rel}/radical-textures/manifest.bin"
        ent = meta.entries.get(sub_rel.lower())
        if ent is None:
            if eff_subst or req_subst:
                raise device.Failed(
                    f"{meta.path}: texture substitution manifest app0:/{sub_rel} is not in the VPK"
                    + (f" (radical-textures.required expects {req_subst[:16]})" if req_subst else "")
                )
        else:
            texture_subst_sha = ent[2]
            hash_keys.add(sub_rel.lower())
    if req_subst and texture_subst_sha != req_subst:
        raise device.Failed(
            f"texture substitution pack mismatch: the manifest is {texture_subst_sha[:16] or 'missing'}, but "
            f"app0:/{data_rel}/radical-textures.required expects {req_subst[:16]}"
        )

    # Effective texture pack (LoadImage pack)
    texture_pack_sha = ""
    eff_pack = (texture_pack or "").strip()
    if eff_pack and eff_pack.lower() != "none":
        if is_app0(eff_pack):
            pack_rel = app0_rel(eff_pack)
            ent = meta.entries.get(pack_rel.lower())
            if ent is None:
                raise device.Failed(f"{meta.path}: texture pack {eff_pack} is not in the VPK")
            texture_pack_sha = ent[2]
            hash_keys.add(pack_rel.lower())
        else:
            if not valid_data_path(eff_pack):
                raise device.Failed(f"{c.host}: texture_pack {eff_pack!r} is not inside ux0:radical-data or app0:")
            try:
                res = stream_sha256_or_none(c, eff_pack, MANIFEST_MAX_BYTES)
            except _ManifestTooLarge as e:
                raise device.Failed(f"{c.host}: texture pack {eff_pack} exceeds 64 MiB limit ({e.args[0]} bytes)")
            if res is None:
                raise device.Failed(f"{c.host}: texture pack {eff_pack} is not staged on {c.host}")
            texture_pack_sha = res[1]
        if texture_pack_sha256 and texture_pack_sha != texture_pack_sha256.strip().lower():
            raise device.Failed(
                f"texture pack {eff_pack} SHA-256 {texture_pack_sha[:16]} != "
                f"RADICAL_TEXTURE_PACK_SHA256 {texture_pack_sha256[:16]}"
            )

    if tree is None:
        try:
            tree = list_tree(c, app_dir)
        except _IncompleteListing as e:
            raise device.Failed(f"{c.host}: {app_dir}: {e}") from None
        if tree is None:
            raise device.Failed(f"{c.host}: {app_dir} is not installed")
        installed = {low: v for low, v in tree.items() if not _is_promoter_extra(low, meta.entries)}
        missing = sorted(set(meta.entries) - set(installed))
        if missing:
            raise device.Failed(
                f"{c.host}: installed app {app_dir} lacks {len(missing)} file(s) of the VPK: {', '.join(missing[:3])}"
            )
        extra = sorted(set(installed) - set(meta.entries))
        if extra:
            raise device.Failed(
                f"{c.host}: installed app {app_dir} has {len(extra)} file(s) the VPK doesn't: {', '.join(extra[:3])}"
            )
        for low in sorted(meta.entries):
            want_rel, want_sz, _ = meta.entries[low]
            if installed[low][1] != want_sz:
                raise device.Failed(
                    f"{c.host}: installed {app_dir}/{want_rel} is {installed[low][1]} bytes, the VPK's {want_sz}"
                )
        hash_keys |= {low for low in meta.entries
                      if low.startswith(prefix) and meta.entries[low][1] <= STAGE_HASH_SMALL_BYTES}
        ordered = sorted(k for k in hash_keys if k in installed)
        key_by_rel = {installed[low][0]: low for low in ordered}
        for rel, got_sha in _iter_remote_sha256(c, app_dir, [installed[low][0] for low in ordered]):
            want_rel, _, want_sha = meta.entries[key_by_rel[rel]]
            if got_sha is None:
                raise device.Failed(f"{c.host}: installed {app_dir}/{want_rel} could not be read")
            if got_sha != want_sha:
                raise device.Failed(
                    f"{c.host}: installed {app_dir}/{want_rel} differs from the VPK "
                    f"(SHA-256 {got_sha[:12]} != {want_sha[:12]}); re-deploy with --deploy full"
                )

    return vpk_data_digest(meta, data_rel), texture_subst_sha, texture_pack_sha


# ---- pre-run integrity checks (FTP tree listing and eboot-only deploy: console_deploy.py) ----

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
        "self_contained": is_app0(data_dir),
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
    if c.size(f"{data_dir}/globalgamemanagers") is None and c.size(f"{data_dir}/data.unity3d") is None:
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
            if (low in ("globalgamemanagers", "data.unity3d", "radical-textures.required",
                        "radical-textures/manifest.bin")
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
        if is_app0(data_dir):
            stage_digest, texture_subst_sha, texture_pack_sha = _verify_app0_data(
                c, meta, app0_rel(data_dir), tree=tree, texture_subst=texture_subst, texture_pack=pack_path,
                texture_pack_sha256=texture_pack_sha256,
            )
        else:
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
    for ga in getattr(a, "arg", ()) or ():
        if "\n" in ga or "\r" in ga:
            raise ValueError("--arg cannot contain newlines")
        lines.append(f"arg {ga}")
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
        if getattr(a, "calls", None):
            c.put(a.calls, f"{out}/calls.txt")  # RADICAL_TEST_CALLS names it (run_game)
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
        if getattr(a, "calls", None):
            remove_if_present(c, f"{out}/calls.txt")
        c.rest()  # the display off until the next run or button press (--screen off)

    if how == "aborted":
        (dest / "console-run.txt").write_text(
            f"host {c.host}\ntitle {title}\nrun {run_id}\nwall {secs:.1f} s\naborted\n"
            f"quit {'confirmed' if ended else 'NOT confirmed: the run marker stays'}\n",
            encoding="utf-8",
        )
        return 1, "aborted", None

    t_fetch = time.monotonic()
    fetch_folder(c, out, dest, skip=("shader-cache", "input.txt", "calls.txt", "sandbox"))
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


def _validate_arg_list(args_list, flag="--arg"):
    for v in args_list or ():
        if "\n" in v or "\r" in v:
            sys.exit(f"{flag}: {v!r} cannot contain newlines")


def _validate_game_prereqs(c, meta, env_list, input_path=None):
    """Validates local inputs, effective data/texture/shader paths (from radical-game.txt + env overrides),
    staged data existence, and optional texture_pack manifest BEFORE deploy/empty."""
    inputs = _resolve_state_inputs(meta, env_list)
    bench_mode = inputs["bench_mode"]
    data_dir = inputs["data_dir"]
    try:
        data_rel = app0_rel(data_dir)
        app0_inputs = [(name, app0_rel(inputs[name])) for name in ("schemas", "cg_programs")]
    except device.Failed as e:
        sys.exit(str(e))
    # An app0: path the VPK doesn't carry is a broken VPK, whatever the run: say so before anything is installed.
    for name, rel in app0_inputs:
        if rel is not None and not vpk_has(meta, rel):
            sys.exit(f"{meta.path}: {name} app0:/{rel} is not in the VPK")
    if not bench_mode:
        if data_rel is not None:
            if (f"{data_rel}/globalgamemanagers".lower() not in meta.entries
                    and f"{data_rel}/data.unity3d".lower() not in meta.entries):
                sys.exit(f"{meta.path}: the data folder is {data_dir}, but the VPK has no "
                         f"{data_rel}/globalgamemanagers or data.unity3d")
        elif not valid_data_path(data_dir):
            sys.exit(f"effective data folder {data_dir!r} is not a folder inside ux0:radical-data or app0:")
        elif c.size(f"{data_dir}/globalgamemanagers") is None and c.size(f"{data_dir}/data.unity3d") is None:
            sys.exit(f"no game data at {data_dir} on {c.host}: stage it with the game port's tool")
    if input_path and not Path(input_path).is_file():
        sys.exit(f"no input script: {input_path}")

    pack = (inputs["texture_pack"] or "").strip()
    pack_sha_override = (inputs["texture_pack_sha256"] or "").strip().lower()
    use_pack = bool(not bench_mode and pack and pack.lower() != "none")
    if use_pack and is_app0(pack):
        try:
            ent = meta.entries.get(app0_rel(pack).lower())
        except device.Failed as e:
            sys.exit(str(e))
        if ent is None:
            sys.exit(f"{meta.path}: texture pack {pack} is not in the VPK")
        if pack_sha_override and ent[2] != pack_sha_override:
            sys.exit(f"texture pack {pack} in the VPK has SHA-256 {ent[2]}, not "
                     f"RADICAL_TEXTURE_PACK_SHA256={pack_sha_override}")
        return inputs, (None if pack_sha_override else ent[2])
    if use_pack and not valid_data_path(pack):
        sys.exit(f"effective texture pack {pack!r} is not a file inside ux0:radical-data or app0:")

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
    if getattr(a, "calls", None):
        if not Path(a.calls).is_file():
            sys.exit(f"no test-calls file: {a.calls}")
        a.env = list(a.env) + [f"RADICAL_TEST_CALLS=ux0:data/radical-game/{meta.title_id}/calls.txt"]
    resolve_save_mode(
        meta.title_id,
        list(meta.cfg_envs) + list(a.env),
        clear_saves=bool(getattr(a, "clear_saves", False)),
        real_saves=bool(getattr(a, "real_saves", False)),
        clear_real_saves=bool(getattr(a, "clear_real_saves", False)),
    )
    _validate_arg_list(getattr(a, "arg", None))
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
    # A self-contained VPK's data is the installed app, so the installed tree is always checked (its file set, sizes
    # and key files; every file by SHA-256 with --no-install), where a staged one is checked only on request.
    want_verify = bool(getattr(a, "verify", False) or expect_build_id or expect_data_sha or expect_shader_sha
                       or inputs["self_contained"])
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


# ---- A/B runs on each console and parallel orchestration (schedules and summary math: run_metrics.py) ----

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
            env=state_env, arg=list(getattr(a, "arg", ()) or ()), input=a.input,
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


def _acquire_ab_workers(hosts, ctrl_root, holder, wait_s, pool=None,
                        ready_grace=WORKER_READY_GRACE_SECONDS):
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

    def _log_skipped(acquired, busy, failed, timed_out, still_busy, locked_at):
        kept = ", ".join(acquired)
        for h in candidates:
            if h in acquired:
                continue
            if h in busy:
                print(f"{h} is busy (lock held); continuing with {kept}", flush=True)
            elif h in failed:
                print(f"{h} failed to start (exit {failed[h]}); continuing with {kept}", flush=True)
            elif h in still_busy:
                print(f"{h} is still busy (lock held); continuing with {kept}", flush=True)
            elif h in timed_out:
                if h in locked_at:
                    print(f"{h} timed out waiting for ready.json after acquiring lock; continuing with {kept}",
                          flush=True)
                else:
                    print(f"{h} timed out waiting for worker startup; continuing with {kept}", flush=True)

    def _format_failure(context, busy, failed, timed_out, still_busy, locked_at):
        parts = []
        for h in candidates:
            if h in failed:
                parts.append(f"{h}: worker failed to start (exit {failed[h]})")
            elif h in timed_out:
                if h in locked_at:
                    parts.append(f"{h}: timed out waiting for ready.json after acquiring lock")
                else:
                    parts.append(f"{h}: timed out waiting for worker startup")
            elif h in busy or h in still_busy:
                parts.append(f"{h}: busy (lock held)")
        return f"{context}: " + "; ".join(parts)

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
        acquired_at = {}
        busy = {}
        failed = {}
        timed_out = set()
        still_busy = set()
        locked_at = {}
        retiring = {}
        retiring_locked = set()
        deadline = time.monotonic() + probe_grace

        def _is_pending(h):
            return (h not in acquired and h not in busy and h not in failed
                    and h not in timed_out and h not in still_busy)

        def _retire_nonblocking(hosts_to_retire, now):
            for h in hosts_to_retire:
                if h in retiring:
                    continue
                p, cdir = procs[h]
                if p.poll() is not None:
                    continue
                try:
                    _write_json_atomic(cdir / "abort.json", {"abort": True})
                except OSError:
                    pass
                retiring[h] = now
                if h in locked_at or (cdir / "ready.json").is_file() or _worker_holds_lock(h, p):
                    retiring_locked.add(h)

        def _tick_retiring(now):
            for h in list(retiring):
                p, cdir = procs[h]
                if p.poll() is not None:
                    del retiring[h]
                    retiring_locked.discard(h)
                    continue
                if h not in retiring_locked and ((cdir / "ready.json").is_file() or _worker_holds_lock(h, p)):
                    retiring_locked.add(h)
                limit = CLEANUP_WAIT_SECONDS if h in retiring_locked else NON_READY_WAIT_SECONDS
                if now - retiring[h] >= limit:
                    try:
                        p.terminate()
                    except OSError:
                        pass
                    del retiring[h]
                    retiring_locked.discard(h)

        def _recheck_acquired(cleanup_pool=False):
            crashed = []
            for h in list(acquired):
                p, _, _ = acquired[h]
                rc = p.poll()
                if rc is not None:
                    del acquired[h]
                    acquired_at.pop(h, None)
                    failed[h] = rc
                    crashed.append(h)
            if cleanup_pool and crashed:
                pool.shutdown(hosts=crashed)

        while True:
            now = time.monotonic()

            # Advance non-blocking retirements without stalling acquisition polling for other hosts.
            _tick_retiring(now)

            # Recheck already-acquired workers so a mid-wave crash is reclassified as failed.
            _recheck_acquired()

            for h, (p, cdir) in procs.items():
                if not _is_pending(h):
                    continue
                rc = p.poll()
                if rc is not None:
                    if rc == LOCK_NOT_TAKEN:
                        busy[h] = rc
                    else:
                        failed[h] = rc
                    continue
                ready_data = _read_json_or_none(cdir / "ready.json")
                if ready_data is not None:
                    acquired[h] = (p, cdir, ready_data)
                    acquired_at[h] = now
                elif h not in locked_at and _worker_holds_lock(h, p):
                    locked_at[h] = now

            # Enforce per-host readiness deadlines for workers that already hold their console lock.
            expired_locked = [
                h for h in procs
                if _is_pending(h) and h in locked_at and now >= locked_at[h] + ready_grace
            ]
            if expired_locked:
                timed_out.update(expired_locked)
                _retire_nonblocking(expired_locked, now)

            # Once the join window closes after the first acquire in a --wait wave, stop unlocked candidates
            # immediately (non-blockingly) and keep waiting only for workers that already hold their lock.
            first_acq = min(acquired_at.values()) if acquired_at else None
            if wave_wait > 0 and first_acq is not None and (now - first_acq) >= WORKER_JOIN_WINDOW_SECONDS:
                unlocked_pending = [h for h in procs if _is_pending(h) and h not in locked_at]
                if unlocked_pending:
                    still_busy.update(unlocked_pending)
                    _retire_nonblocking(unlocked_pending, now)

            # Enforce the outer wave deadline for any still-unlocked pending workers.
            if now >= deadline:
                unlocked_expired = [h for h in procs if _is_pending(h) and h not in locked_at]
                if unlocked_expired:
                    timed_out.update(unlocked_expired)
                    _retire_nonblocking(unlocked_expired, now)

            if not any(_is_pending(h) for h in procs):
                break
            time.sleep(0.1)

        # Cleanly finish shutting down and reaping every non-acquired worker in parallel.
        non_acquired = [h for h in wave_hosts if h not in acquired]
        pool.shutdown(hosts=non_acquired)

        # Final liveness check right before returning in case an acquired worker crashed during cleanup.
        _recheck_acquired(cleanup_pool=True)

        return acquired, busy, failed, timed_out, still_busy, locked_at

    try:
        acquired, busy, failed, timed_out, still_busy, locked_at = launch_wave(
            candidates, wave_wait=0, probe_grace=ready_grace,
        )
        if acquired:
            _log_skipped(acquired, busy, failed, timed_out, still_busy, locked_at)
            return acquired

        if failed or timed_out or still_busy or len(busy) != len(candidates):
            raise device.Failed(
                _format_failure("failed to start A/B worker(s)", busy, failed, timed_out, still_busy, locked_at)
            )

        if wait_s <= 0:
            raise device.Failed(f"all requested consoles are busy ({', '.join(candidates)}) and --wait is 0")

        print(f"all requested consoles are busy ({', '.join(candidates)}); waiting up to {wait_s:.0f} s for a free one",
              flush=True)
        acquired, busy, failed, timed_out, still_busy, locked_at = launch_wave(
            candidates, wave_wait=wait_s, probe_grace=wait_s + ready_grace,
        )
        if acquired:
            _log_skipped(acquired, busy, failed, timed_out, still_busy, locked_at)
            return acquired

        if failed or timed_out or still_busy or len(busy) != len(candidates):
            raise device.Failed(
                _format_failure(
                    f"failed to acquire console within {wait_s:.0f} s",
                    busy, failed, timed_out, still_busy, locked_at,
                )
            )
        raise device.Failed(f"no console became free within {wait_s:.0f} s")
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
    _validate_arg_list(getattr(a, "arg", None))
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
            "arg": list(getattr(a, "arg", ()) or ()),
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
    g.add_argument("--arg", action="append", default=[],
                   help="append one command-line argument to Environment.GetCommandLineArgs via run.txt "
                        "(use --arg=-flag for values starting with '-')")
    g.add_argument("--input")
    g.add_argument("--calls", help="a RADICAL_TEST_CALLS file, put beside run.txt (needs a --vita-test-controls VPK; "
                   "saves go to the harness's sandbox)")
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
    ab.add_argument("--arg", action="append", default=[],
                    help="append one command-line argument to Environment.GetCommandLineArgs via run.txt "
                         "(use --arg=-flag for values starting with '-')")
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
    _validate_arg_list(getattr(a, "arg", None), "--arg")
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
