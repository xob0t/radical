"""Runs a Radical VPK on a PS Vita console and fetches what it wrote: the console's counterpart of
tools/recovered/vita_emu.sh (a game) and tools/vita-engine/emu.sh (the engine probes).

    python -I tools/vita-console/run.py --host <ip> game --vpk <file> --out <dir> [--frames N] [--seconds S]
        [--env RADICAL_NAME=value]... [--input <script>] [--clear-saves] [--keep-cache]
        [--deploy auto|full|none] [--no-install] [--window FIRST-LAST] [--stall-ms 50]
        [--expect-build-id ID] [--expect-data-sha HEX] [--expect-shader-sha HEX]
    python -I tools/vita-console/run.py --host <ip>[,<ip2>...] ab --vpk <file> --out <dir>
        --env-a RADICAL_NAME=value [--env-a ...] --env-b RADICAL_NAME=value [--env-b ...]
        [--env RADICAL_NAME=value ...] [--label-a A] [--label-b B] [--frames N] [--seconds S]
        [--input <script>] [--clear-saves] [--keep-cache] [--deploy auto|full|none] [--no-install]
        [--order auto|abba|baab|ab|ba] [--pairs 2] [--window FIRST-LAST] [--stall-ms 50]
        [--expect-build-id ID] [--expect-data-sha HEX] [--expect-shader-sha HEX]
        [--wait SECONDS] [--holder "<you>: <purpose>"]
    python -I tools/vita-console/run.py --host <ip> probes --vpk <file> --out <dir> [--seconds S] [--keep-cache]
        [--texture-pack <console manifest path> --texture-pack-sha256 <hex>] [--no-install]

The host is given, with no default, and must be a console the local config lists (docs/local-config.md), and every
console connection runs inside that console's own lock (Radical's `tools/vita-console/lock.py run vita-device ...`,
started with device.wrapper_env(host); tools/vita-console/device.py checks the receipt before every connection).
Publishing staged data takes the same lock, so nothing a run reads changes under it. Before anything else a run
settles what earlier runs and stagings left (device.settle_runs, device.reconcile). It writes a run marker for the
title before it launches it, and removes it only once the title is seen quit, also when the run fails or its
connection breaks; a marker left blocks publishing until it is settled.

Deploy (--deploy auto, the default for game and ab):
- Compares every non-eboot entry of the VPK (sce_sys/*, radical-game.txt, shader-cache.bin, cg/*, ...) against what
  is installed in ux0:app/<TITLE>/ (names, sizes, and SHA-256 hashes over FTP, ignoring Vita promoter files under
  sce_sys/package/ and sce_pfs/ unless present in the VPK).
- If all non-eboot entries match: pushes only eboot.bin over FTP (or skips upload completely when eboot.bin already
  matches by size and SHA-256).
- If anything else differs, is missing, or is extra: falls back to a full vitacompanion promoter install.
- --deploy full forces a full promoter install; --no-install / --deploy none skips deploy.

ab:
- Deploys or verifies the VPK once per console, checks build ID, staged data pack SHA, and shader cache hash before
  the first run (stopping on any mismatch, including cross-console mismatches), then interleaves A/B runs in separate
  processes switching state only via run.txt (--env) with no reinstall.
- With two (or more) hosts (--host ip1,ip2 or repeated --host), runs each console in parallel under its own lock
  (A/B on the first, B/A on the second), falls back to the free console alone if one is busy, compares each console
  only against itself, and combines the within-device deltas.
- Records per-run frames.tsv metrics (p50/p90 work_ms, fps, stalls) and phase timings (lock wait, deploy, boot to
  frame 0, scene warp, measurement window).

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

PROBE_TITLE = "RDCL00010"
PROBE_OUT = "ux0:data/radical-engine"
PROBE_REQUEST = "ux0:radical-data/texture-pack.request"
MANIFEST_MAX_BYTES = 64 << 20        # runtime/render/texture_pack.cpp & hosts/vita/main.cpp: 64 MiB limit
PROBE_MANIFEST_MAX_BYTES = MANIFEST_MAX_BYTES
PROBE_REQUEST_MAX_BYTES = 399        # hosts/vita/main.cpp: char buf[400], fread(..., sizeof buf - 1, ...)
EBOOT_MAX_BYTES = 256 << 20          # safety cap for streaming eboot.bin hash over FTP
SHADER_CACHE_MAX_BYTES = 64 << 20    # safety cap for streaming shader-cache.bin hash over FTP
DEFAULT_WINDOW_MARKER = r"\bframes=(\d+)-(\d+)\b"
DEFAULT_STALL_MS = 50.0
PROMOTER_PREFIXES = ("sce_sys/package/", "sce_pfs/")
PROMOTER_FILES = frozenset(("sce_sys/keystone", "sce_sys/clearsign"))
LOCK_NOT_TAKEN = 75


@dataclass
class VpkMeta:
    path: str
    title_id: str
    cfg: dict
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
    entries = {}
    with zipfile.ZipFile(vpk) as z:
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
    """The game's own save folder, as the host logged it ("persistentDataPath ux0:data/radical/<product> (there); "
    "temporaryCachePath ux0:data/radical/<product>/temp (there); dataPath ..."), or None. Only a folder right inside
    ux0:data/radical counts: nothing else there is fetched."""
    m = re.search(
        r"persistentDataPath (ux0:data/radical/(?P<product>[^\r\n/\\]+)) \((?:there|MISSING)\); "
        r"temporaryCachePath ux0:data/radical/(?P=product)/temp \((?:there|MISSING)\); dataPath ",
        log_text,
    )
    if not m or not device.plain_name(m.group("product")):
        return None
    return m.group(1)


def launch_and_wait(c, title, log_path, marker_re, seconds, perf_log):
    """Launches title and waits for its log's marker. The caller has written the run marker (device.mark_run) and
    ends the run with device.end_run, however this ends."""
    c.cmd("quit all", timeout=5)
    time.sleep(2)
    t_launch = time.time()
    reply = c.cmd(f"launch {title}", timeout=5)
    print(f"launch {title}: {reply}", flush=True)
    seen_running, gone_polls, last_perf, data, lost = False, 0, 0.0, None, 0
    while time.time() - t_launch < seconds:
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
            time.sleep(3)
            continue
        if data is not None and re.search(marker_re, data):
            return data, time.time() - t_launch, "ended"
        if gone_polls >= 3:
            return data, time.time() - t_launch, "app gone without a RESULT line (crashed?)"
        time.sleep(3)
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

def list_tree(c, folder):
    """Recursively lists `folder` over FTP, returning {rel_lower: (rel, size)} or None if `folder` does not exist."""
    top = c.listing(folder)
    if top is None:
        return None
    out = {}

    def walk(cur_dir, prefix, entries):
        for name, is_dir, sz in plain_entries(cur_dir, entries):
            rel = f"{prefix}/{name}" if prefix else name
            if is_dir:
                sub = c.listing(f"{cur_dir}/{name}")
                if sub is not None:
                    walk(f"{cur_dir}/{name}", rel, sub)
            else:
                out[rel.lower()] = (rel, int(sz))

    walk(folder, "", top)
    return out


def _is_promoter_extra(rel_lower, vpk_entries):
    if rel_lower in vpk_entries:
        return False
    return rel_lower.startswith(PROMOTER_PREFIXES) or rel_lower in PROMOTER_FILES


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


def _put_vpk_entry(c, vpk, entry_name, remote_path, expected_size):
    """Uploads one entry from `vpk` to `remote_path` over FTP and verifies the remote size."""
    with zipfile.ZipFile(vpk) as z:
        if hasattr(c, "ftp"):
            with z.open(entry_name, "r") as fh:
                c.ftp().storbinary(f"STOR {remote_path}", fh, blocksize=1 << 18)
        else:
            c.put_bytes(z.read(entry_name), remote_path)
    got = c.size(remote_path)
    if got != expected_size:
        raise device.Failed(f"uploaded {remote_path} size mismatch: console has {got}, expected {expected_size}")


def _ensure_apps_stopped(c):
    c.cmd("quit all", timeout=5)
    status = device.app_status(c)
    if status not in ("none", None):
        if not device.quit_all(c):
            raise device.Failed(f"{c.host}: could not quit running app ({status}) before deploying")


def _compare_non_eboot(c, app_dir, meta):
    """Returns None when every non-eboot entry of `meta` matches `app_dir` on the console by name, size, and SHA-256;
    otherwise returns a concise reason string explaining why a full install is required."""
    tree = list_tree(c, app_dir)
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
      - 'auto': compare all non-eboot entries by name/size/SHA-256; if they match, push only eboot.bin over FTP
                (or skip upload if eboot.bin already matches), otherwise fall back to full promoter install.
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
    else:
        cmp = _compare_non_eboot(c, app_dir, meta)
        if isinstance(cmp, str):
            fallback = cmp
            tree = None
        else:
            fallback, tree = cmp

    if fallback is None:
        eboot_remote = f"{app_dir}/eboot.bin"
        eboot_info = tree.get("eboot.bin") if tree else None
        if eboot_info is not None and eboot_info[1] == meta.eboot_size:
            res = stream_sha256_or_none(c, eboot_remote, max(meta.eboot_size, 1) + (1 << 20))
            if res is not None and res[1] == meta.eboot_sha256:
                elapsed = time.monotonic() - t0
                print(f"deploy (up-to-date): {meta.title_id} matches VPK ({elapsed:.1f} s)", flush=True)
                return {"method": "up-to-date", "reason": "all VPK entries match console", "elapsed_s": elapsed}
        try:
            _put_vpk_entry(c, vpk, meta.eboot_name, eboot_remote, meta.eboot_size)
        except ftplib.error_perm as e:
            fallback = f"FTP STOR eboot.bin refused ({e})"
        else:
            elapsed = time.monotonic() - t0
            mib = meta.eboot_size / (1 << 20)
            print(f"deploy (eboot-only): pushed {mib:.1f} MiB eboot.bin to {eboot_remote} ({elapsed:.1f} s)", flush=True)
            return {
                "method": "eboot-only",
                "reason": "non-eboot entries matched; pushed eboot.bin over FTP",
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


def verify_integrity(c, meta, data_dir, pack_path, bench_mode=False, verify_eboot_hash=False,
                     expect_build_id=None, expect_data_sha=None, expect_shader_sha=None):
    """Verifies build ID (installed eboot.bin + radical-game.txt), shader-cache.bin hash, and staged data pack SHA
    on the console before the first run. Raises device.Failed on any mismatch."""
    t0 = time.monotonic()
    app_dir = f"ux0:app/{meta.title_id}"

    if expect_build_id and not _matches_build_id(meta, expect_build_id):
        raise device.Failed(
            f"build ID mismatch: expected {expect_build_id!r}, VPK is {meta.build_id} "
            f"(eboot {meta.eboot_sha256[:16]})"
        )

    # 1. Installed eboot.bin and radical-game.txt
    if not meta.has_eboot:
        raise device.Failed(f"{meta.path}: VPK has no eboot.bin")
    remote_eboot = f"{app_dir}/eboot.bin"
    eboot_sz = c.size(remote_eboot)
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

    if meta.radical_game_sha256:
        rg_bytes = c.get_or_none(f"{app_dir}/radical-game.txt")
        if rg_bytes is None:
            raise device.Failed(f"{c.host}: {app_dir}/radical-game.txt is missing on console")
        rg_sha = hashlib.sha256(rg_bytes).hexdigest()
        if rg_sha != meta.radical_game_sha256:
            raise device.Failed(
                f"{c.host}: installed radical-game.txt SHA-256 {rg_sha[:16]} != VPK {meta.radical_game_sha256[:16]}"
            )

    # 2. Precompiled shader cache (app0:shader-cache.bin)
    remote_sc = f"{app_dir}/shader-cache.bin"
    installed_sc_sha = ""
    if meta.has_shader_cache:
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

    # 3. Staged game data & texture packs
    stage_digest = ""
    texture_subst_sha = ""
    texture_pack_sha = ""
    if not bench_mode:
        if c.size(f"{data_dir}/globalgamemanagers") is None:
            raise device.Failed(f"{c.host}: no game data at {data_dir} (stage it with the game port's tool)")

        stage_rec = device.text_or_none(c, f"{data_dir}/.radical-stage")
        if stage_rec:
            stage_digest = stage_rec.strip().splitlines()[0].strip()
        owner_rec = device.read_owner(c, data_dir)
        if owner_rec and stage_digest and owner_rec["digest"] != stage_digest:
            raise device.Failed(
                f"{c.host}: {data_dir} metadata mismatch: .radical-stage ({stage_digest[:16]}) != "
                f".radical-stager ({owner_rec['digest'][:16]})"
            )
        if not stage_digest and owner_rec:
            stage_digest = owner_rec["digest"]

        req_subst = device.text_or_none(c, f"{data_dir}/radical-textures.required")
        req_subst = req_subst.strip().splitlines()[0].strip() if req_subst else ""
        subst_manifest = f"{data_dir}/radical-textures/manifest.bin"
        if req_subst or c.size(subst_manifest) is not None:
            try:
                res = stream_sha256_or_none(c, subst_manifest, MANIFEST_MAX_BYTES)
            except _ManifestTooLarge as e:
                raise device.Failed(f"{c.host}: {subst_manifest} exceeds 64 MiB limit ({e.args[0]} bytes)")
            if res is None:
                raise device.Failed(
                    f"{c.host}: {data_dir}/radical-textures.required expects {req_subst[:16]}, "
                    f"but {subst_manifest} is missing"
                )
            texture_subst_sha = res[1]
            if req_subst and texture_subst_sha != req_subst:
                raise device.Failed(
                    f"{c.host}: staged texture substitution pack mismatch: {subst_manifest} is "
                    f"{texture_subst_sha[:16]}, but radical-textures.required expects {req_subst[:16]}"
                )

        if pack_path:
            try:
                res = stream_sha256_or_none(c, pack_path, MANIFEST_MAX_BYTES)
            except _ManifestTooLarge as e:
                raise device.Failed(f"{c.host}: texture pack {pack_path} exceeds 64 MiB limit ({e.args[0]} bytes)")
            if res is None:
                raise device.Failed(f"{c.host}: VPK names texture pack {pack_path}, which is not staged")
            texture_pack_sha = res[1]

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


def parse_run_metrics(dest, window=None, window_marker=DEFAULT_WINDOW_MARKER, stall_ms=DEFAULT_STALL_MS,
                      lock_wait_s=0.0, deploy_s=0.0, verify_s=0.0, wall_s=0.0, fetch_s=0.0):
    """Extracts per-run frames.tsv stats (p50/p90/p99/max work_ms, fps, stalls) and phase timings
    (lock_wait_s, deploy_s, verify_s, boot_to_frame0_s, scene_warp_s, measurement_window_s, wall_s, fetch_s)."""
    dest = Path(dest)
    log_path = dest / "radical.log"
    log_text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else ""
    tsv_path = dest / "frames.tsv"
    rows, skipped = read_frames_tsv(tsv_path) if tsv_path.is_file() else ([], 0)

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

    return {
        "frames_range": f"{int(sel[0]['frame'])}-{int(sel[-1]['frame'])}" if sel else (f"{lo}-{hi}" if lo is not None else ""),
        "window_source": window_source,
        "frame_count": len(sel),
        "skipped_rows": skipped,
        "work_p50": _quantile(work, 0.50),
        "work_p90": _quantile(work, 0.90),
        "work_p99": _quantile(work, 0.99),
        "work_mean": (sum(work) / len(work)) if work else 0.0,
        "work_max": max(work) if work else 0.0,
        "fps": fps,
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


def _execute_game_once(c, meta, a, dest, pack_digest, deploy_info=None, verify_info=None, lock_wait_s=0.0):
    """Runs one game launch on an already-validated and already-deployed console, fetches artifacts, and returns
    (rc, verdict_why, metrics)."""
    title = meta.title_id
    out = f"ux0:data/radical-game/{title}"
    run_id = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + "-" + secrets.token_hex(4)
    dest = Path(dest)
    dest.mkdir(parents=True, exist_ok=False)

    empty_folder(c, out, keep=("shader-cache", "source-cache.bin") if a.keep_cache else ())
    lines = [f"# tools/vita-console/run.py, run {run_id}"]
    if a.frames is not None:
        lines.append(f"frames {a.frames}")
    if a.clear_saves:
        lines.append("clear_saves 1")  # the host empties ux0:data/radical/<product>, the folder it resolves
    lines += [f"env {e}" for e in a.env]
    own_pack = any(e.startswith(("RADICAL_TEXTURE_PACK=", "RADICAL_TEXTURE_PACK_SHA256=")) for e in a.env)
    if pack_digest is not None and not own_pack:
        lines.append(f"env RADICAL_TEXTURE_PACK_SHA256={pack_digest}")
        print(f"texture pack: manifest SHA-256 {pack_digest[:16]}... pinned for the run", flush=True)

    marked = False
    ended = False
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
            data, secs, how = launch_and_wait(c, title, f"{out}/radical.log", rb"RESULT exit -?[0-9]+", a.seconds,
                                              perf)
        print(f"{how} after {secs:.0f} s", flush=True)
        time.sleep(3)  # icall-report.txt and frames.tsv are written before RESULT exit; let log_close() finish and the process exit
    finally:
        if marked:
            ended = device.end_run(c, title)  # quits it, confirms, then drops the marker; or leaves it
        # Remove run.txt and input.txt so a later manual launch from LiveArea isn't hijacked by test flags/scripts.
        remove_if_present(c, f"{out}/run.txt")
        if a.input:
            remove_if_present(c, f"{out}/input.txt")

    t_fetch = time.monotonic()
    fetch_folder(c, out, dest, skip=("shader-cache", "input.txt"))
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
    (dest / "timings.json").write_text(json.dumps({
        "host": c.host,
        "title": title,
        "run_id": run_id,
        "deploy": deploy_info,
        "integrity": verify_info,
        "metrics": metrics,
    }, indent=2) + "\n", encoding="utf-8")
    (dest / "console-run.txt").write_text(
        f"host {c.host}\ntitle {title}\nrun {run_id}\nwall {secs:.1f} s\n{how}\n"
        f"phases {format_phases_line(metrics['phases'])}\n"
        f"saves {saves or 'none named in the log'}\n"
        f"quit {'confirmed' if ended else 'NOT confirmed: the run marker stays'}\n",
        encoding="utf-8",
    )
    print(f"results: {dest}", flush=True)
    print(f"phases: {format_phases_line(metrics['phases'])}", flush=True)
    why = verdict(dest, run_id, a.frames, a.clear_saves)
    print(f"FAIL: {why}" if why else f"PASS: run {run_id}, RESULT exit 0" +
          (f", {a.frames} frames" if a.frames is not None else ""), flush=True)
    return (1 if why else 0), why, metrics


def _validate_game_prereqs(c, meta, a):
    """Validates local inputs, paths, staged data existence, and optional texture_pack manifest BEFORE deploy/empty."""
    bench_mode = any(e.startswith("RADICAL_BENCH_ENTRY=") and len(e) > len("RADICAL_BENCH_ENTRY=") for e in a.env)
    data_dir = meta.cfg.get("data", "")
    if not bench_mode and not valid_data_path(data_dir):
        sys.exit(f"radical-game.txt's data {data_dir!r} is not a folder inside ux0:radical-data")
    if a.input and not Path(a.input).is_file():
        sys.exit(f"no input script: {a.input}")
    pack = meta.cfg.get("texture_pack", "")
    own_pack = any(e.startswith(("RADICAL_TEXTURE_PACK=", "RADICAL_TEXTURE_PACK_SHA256=")) for e in a.env)
    pin_pack = bool(not bench_mode and pack and pack != "none" and not own_pack)
    if pin_pack and not valid_data_path(pack):
        sys.exit(f"radical-game.txt's texture_pack {pack!r} is not a file inside ux0:radical-data")
    if not bench_mode and c.size(f"{data_dir}/globalgamemanagers") is None:
        sys.exit(f"no game data at {data_dir} on {c.host}: stage it with the game port's tool")
    pack_digest = None
    if pin_pack:
        try:
            res = stream_sha256_or_none(c, pack, MANIFEST_MAX_BYTES)
        except _ManifestTooLarge as e:
            sys.exit(f"the VPK names the texture pack {pack}, which on {c.host} exceeds the 64 MiB manifest limit ({e.args[0]} bytes)")
        if res is None:
            sys.exit(f"the VPK names the texture pack {pack}, which isn't on {c.host}: stage it with the port's tool")
        _, pack_digest = res
    return bench_mode, data_dir, (pack if pin_pack else ""), pack_digest


def run_game(c, a):
    meta = inspect_vpk(a.vpk)
    bench_mode, data_dir, pack_path, pack_digest = _validate_game_prereqs(c, meta, a)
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
        verify_info = verify_integrity(
            c, meta, data_dir, pack_path,
            bench_mode=bench_mode,
            verify_eboot_hash=(deploy_info["method"] == "none"),
            expect_build_id=expect_build_id,
            expect_data_sha=expect_data_sha,
            expect_shader_sha=expect_shader_sha,
        )

    dest = Path(a.out) / time.strftime("%Y%m%d-%H%M%S-console")
    lock_wait_s = float(getattr(a, "lock_wait_s", 0.0) or 0.0)
    rc, _, _ = _execute_game_once(
        c, meta, a, dest, pack_digest,
        deploy_info=deploy_info, verify_info=verify_info, lock_wait_s=lock_wait_s,
    )
    return rc


def verdict(dest, run_id, frames, clear_saves=False):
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
    if clear_saves and not re.search(r"saves cleared: ux0:data/radical/", text):
        return "--clear-saves: the host didn't log that it cleared the saves (a VPK from before clear_saves?)"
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


def summarize_ab(device_results, label_a="A", label_b="B", wall_total_s=0.0):
    """Compares each device ONLY against itself, then combines within-device deltas across devices."""
    per_device = []
    for dev in device_results:
        host = dev["host"]
        runs = dev.get("runs", [])
        ok_runs = [r for r in runs if r.get("rc") == 0]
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
            }
        device_time_s = dev.get("device_time_s")
        if device_time_s is None:
            dep_s = (dev.get("deploy") or {}).get("elapsed_s", 0.0)
            ver_s = (dev.get("integrity") or {}).get("verify_s", 0.0)
            device_time_s = dep_s + ver_s + sum(
                (r.get("metrics", {}).get("phases", {}).get("wall_s", 0.0)
                 + r.get("metrics", {}).get("phases", {}).get("fetch_s", 0.0))
                for r in runs
            )
        per_device.append({
            "host": host,
            "deploy": dev.get("deploy"),
            "integrity": dev.get("integrity"),
            "lock_wait_s": dev.get("lock_wait_s", 0.0),
            "device_time_s": round(device_time_s, 3),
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
        d["runs"] and all(r.get("rc") == 0 for r in d["runs"]) for d in per_device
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
            m = r["metrics"]
            p = m["phases"]
            st_lbl = la if r["state"] == "A" else lb
            status = "PASS" if r["rc"] == 0 else f"FAIL({r.get('why') or r['rc']})"
            boot = f"{p['boot_to_frame0_s']:.1f}s" if p.get("boot_to_frame0_s") is not None else "n/a"
            lines.append(
                f"    #{r['index']} [{r['state']}:{st_lbl}] {status} frames={m['frames_range']} (n={m['frame_count']})"
                f" p50={m['work_p50']:.2f}ms p90={m['work_p90']:.2f}ms fps={m['fps']:.2f}"
                f" stalls(>{m['stall_ms']:.0f}ms)={m['stalls']} (max {m['work_max']:.1f}ms)"
            )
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
            )
        if sb:
            lines.append(
                f"  State B ({lb}, n={sb['n']}): p50={sb['work_p50']:.2f}ms p90={sb['work_p90']:.2f}ms"
                f" fps={sb['fps']:.2f} stalls={sb['stalls_mean']:.1f}/run ({sb['stalls_total']} total, max {sb['work_max']:.1f}ms)"
            )
        if d:
            lines.append(
                f"  Within-device delta ({lb} - {la} on {host}):"
                f" p50 {d['work_p50_ms']:+.2f}ms ({d['work_p50_pct']:+.2f}%),"
                f" p90 {d['work_p90_ms']:+.2f}ms ({d['work_p90_pct']:+.2f}%),"
                f" fps {d['fps']:+.2f} ({d['fps_pct']:+.2f}%),"
                f" stalls {d['stalls']:+.1f}/run"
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


def _run_ab_on_console(c, meta, a, schedule, host_out, lock_wait_s=0.0, verified_cb=None):
    """Runs deploy once + integrity check + scheduled A/B runs on one locked Console `c`."""
    t_dev0 = time.monotonic()
    shared_args = argparse.Namespace(
        vpk=a.vpk, out=str(host_out), frames=a.frames, seconds=a.seconds,
        env=list(a.env), input=a.input, clear_saves=a.clear_saves, keep_cache=a.keep_cache,
        no_install=a.no_install, deploy=a.deploy, window=a.window, window_marker=a.window_marker,
        stall_ms=a.stall_ms,
    )
    bench_mode, data_dir, pack_path, pack_digest = _validate_game_prereqs(c, meta, shared_args)
    deploy_mode = "none" if a.no_install else a.deploy
    if deploy_mode == "none":
        _ensure_apps_stopped(c)
        deploy_info = {"method": "none", "reason": "no-install", "elapsed_s": 0.0}
    else:
        deploy_info = deploy_vpk(c, a.vpk, meta, mode=deploy_mode)

    verify_info = verify_integrity(
        c, meta, data_dir, pack_path,
        bench_mode=bench_mode,
        verify_eboot_hash=(deploy_info["method"] == "none"),
        expect_build_id=a.expect_build_id,
        expect_data_sha=a.expect_data_sha,
        expect_shader_sha=a.expect_shader_sha,
    )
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
    for idx, state in enumerate(schedule, 1):
        state_env = _merge_env(a.env, a.env_a if state == "A" else a.env_b)
        run_args = argparse.Namespace(
            vpk=a.vpk, out=str(host_out), frames=a.frames, seconds=a.seconds,
            env=state_env, input=a.input, clear_saves=a.clear_saves, keep_cache=a.keep_cache,
            no_install=True, deploy="none", window=a.window, window_marker=a.window_marker,
            stall_ms=a.stall_ms,
        )
        stamp = time.strftime("%Y%m%d-%H%M%S")
        dest = host_out / f"{idx:02d}-{state}-{stamp}"
        print(f"[{c.host}] run {idx}/{len(schedule)} state={state} ({a.label_a if state == 'A' else a.label_b})", flush=True)
        rc, why, metrics = _execute_game_once(
            c, meta, run_args, dest, pack_digest,
            deploy_info=(deploy_info if idx == 1 else {"method": "none", "reason": "reused", "elapsed_s": 0.0}),
            verify_info=(verify_info if idx == 1 else {"verify_s": 0.0}),
            lock_wait_s=(lock_wait_s if idx == 1 else 0.0),
        )
        runs.append({
            "index": idx,
            "state": state,
            "dir": str(dest),
            "rc": rc,
            "why": why,
            "metrics": metrics,
        })

    return {
        "host": c.host,
        "deploy": deploy_info,
        "integrity": verify_info,
        "lock_wait_s": round(lock_wait_s, 3),
        "device_time_s": round(time.monotonic() - t_dev0, 3),
        "runs": runs,
    }


def _write_json_atomic(path, obj):
    path = Path(path)
    tmp = path.with_name(path.name + f".tmp-{secrets.token_hex(4)}")
    tmp.write_text(json.dumps(obj, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def _wait_for_file(path, timeout=3600.0, poll=0.1, abort_path=None):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if abort_path and Path(abort_path).is_file():
            return None
        if Path(path).is_file():
            return json.loads(Path(path).read_text(encoding="utf-8"))
        time.sleep(poll)
    return None


def _run_ab_worker(a):
    """Internal subprocess invoked inside `lock.py run vita-device` for one console in `run.py ab`."""
    ctrl = Path(a.control_dir)
    acquired_at = time.time()
    lock_wait_s = max(0.0, acquired_at - float(a.spawn_epoch))
    _write_json_atomic(ctrl / "ready.json", {
        "host": a.host,
        "pid": os.getpid(),
        "acquired_at": acquired_at,
        "lock_wait_s": round(lock_wait_s, 3),
    })

    plan = _wait_for_file(ctrl / "plan.json", timeout=600.0, abort_path=ctrl / "abort.json")
    if plan is None:
        return 0

    meta = inspect_vpk(plan["vpk"])
    ab_ns = argparse.Namespace(**plan["args"])
    c = None
    try:
        c = device.Console(a.host)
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
                go = _wait_for_file(ctrl / "go.json", timeout=1800.0, abort_path=ctrl / "abort.json")
                return bool(go and go.get("go"))
            return True

        res = _run_ab_on_console(
            c, meta, ab_ns, plan["schedule"], plan["host_out"],
            lock_wait_s=lock_wait_s, verified_cb=on_verified,
        )
        _write_json_atomic(ctrl / "result.json", {"ok": True, "result": res})
        return 0 if (not res.get("aborted") and all(r["rc"] == 0 for r in res["runs"])) else 1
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
    return subprocess.Popen(cmd, env=env)


def _acquire_ab_workers(hosts, ctrl_root, holder, wait_s):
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

    def launch_wave(wave_hosts, wave_wait, probe_grace):
        procs = {}
        for h in wave_hosts:
            cdir = ctrl_root / _host_slug(h)
            if cdir.exists():
                for f in cdir.glob("*.json"):
                    f.unlink(missing_ok=True)
            procs[h] = (_spawn_ab_worker(h, cdir, holder, wave_wait), cdir)
        acquired = {}
        busy = {}
        deadline = time.monotonic() + probe_grace
        first_acq = None
        while len(acquired) + len(busy) < len(procs):
            now = time.monotonic()
            for h, (p, cdir) in procs.items():
                if h in acquired or h in busy:
                    continue
                if (cdir / "ready.json").is_file():
                    acquired[h] = (p, cdir, json.loads((cdir / "ready.json").read_text(encoding="utf-8")))
                    if first_acq is None:
                        first_acq = now
                elif p.poll() is not None:
                    busy[h] = p.returncode
            if wave_wait > 0 and first_acq is not None and (now - first_acq) >= 2.0:
                break
            if wave_wait == 0 and now >= deadline:
                break
            if wave_wait > 0 and now >= deadline:
                break
            time.sleep(0.1)

        # Cancel any worker that did not acquire in time
        for h, (p, cdir) in procs.items():
            if h not in acquired:
                _write_json_atomic(cdir / "abort.json", {"abort": True})
        time.sleep(0.2)
        for h, (p, cdir) in procs.items():
            if h not in acquired and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
        return acquired, busy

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


def run_ab(hosts, a):
    """Orchestrates a single-install interleaved A/B on one or more PS Vita consoles."""
    # Validate all hosts and local inputs before acquiring any lock.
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
            c = device.Console(hosts[0])
            try:
                device.settle_runs(c)
                device.reconcile(c)
                dev_res = _run_ab_on_console(
                    c, meta, a, sched, out_root / _host_slug(hosts[0]),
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
    ctrl_root = out_root / "_control"
    ctrl_root.mkdir(parents=True, exist_ok=True)
    holder = a.holder or f"radical-ab: {meta.title_id} A/B"
    acquired = _acquire_ab_workers(hosts, ctrl_root, holder, a.wait)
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
        "clear_saves": a.clear_saves,
        "keep_cache": a.keep_cache,
        "no_install": a.no_install,
        "deploy": a.deploy,
        "window": a.window,
        "window_marker": a.window_marker,
        "stall_ms": a.stall_ms,
        "expect_build_id": a.expect_build_id,
        "expect_data_sha": a.expect_data_sha,
        "expect_shader_sha": a.expect_shader_sha,
    }

    try:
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
                while not vpath.is_file():
                    if p.poll() is not None:
                        break
                    time.sleep(0.2)
                if not vpath.is_file():
                    errors.append(f"{h}: worker exited ({p.returncode}) before completing deploy/verification")
                    continue
                vdata = json.loads(vpath.read_text(encoding="utf-8"))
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
                for h in active_hosts:
                    _, cdir, _ = acquired[h]
                    _write_json_atomic(cdir / "abort.json", {"abort": True, "errors": errors})
                for h in active_hosts:
                    acquired[h][0].wait()
                raise device.Failed("A/B aborted before first run:\n  " + "\n  ".join(errors))
            for h in active_hosts:
                _, cdir, _ = acquired[h]
                _write_json_atomic(cdir / "go.json", {"go": True})

        for h in active_hosts:
            acquired[h][0].wait()
    except KeyboardInterrupt:
        for h in active_hosts:
            p, cdir, _ = acquired[h]
            _write_json_atomic(cdir / "abort.json", {"abort": True})
            if p.poll() is None:
                p.terminate()
        for h in active_hosts:
            try:
                acquired[h][0].wait(timeout=15)
            except subprocess.TimeoutExpired:
                acquired[h][0].kill()
        raise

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
        if not re.fullmatch(r"RADICAL_[A-Z0-9_]+=[A-Za-z0-9_.,:/=+@-]*", e) or e.startswith(("RADICAL_RUN_ID=",
                                                                                            "RADICAL_INPUT_SCRIPT=")):
            sys.exit(f"{flag} takes RADICAL_NAME=value, and not RADICAL_RUN_ID or RADICAL_INPUT_SCRIPT: {e}")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], allow_abbrev=False)
    ap.add_argument("--host", action="append", required=True,
                    help="console address (no default); repeat or comma-separate for parallel `ab`")
    sub = ap.add_subparsers(dest="what", required=True)

    g = sub.add_parser("game")
    g.add_argument("--frames", type=int)
    g.add_argument("--env", action="append", default=[])
    g.add_argument("--input")
    g.add_argument("--clear-saves", action="store_true")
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
    ab.add_argument("--clear-saves", action="store_true")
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
    ab.add_argument("--wait", type=float, default=1800.0, help="seconds to wait if all consoles are busy (default 1800)")
    ab.add_argument("--holder", help='lock holder label: "<you>: <purpose>"')
    ab.add_argument("--lock-wait-s", type=float, default=0.0, help=argparse.SUPPRESS)

    w = sub.add_parser("_ab-worker", help=argparse.SUPPRESS)
    w.add_argument("--control-dir", required=True)
    w.add_argument("--spawn-epoch", required=True)

    p = sub.add_parser("probes")
    p.add_argument("--texture-pack")
    p.add_argument("--texture-pack-sha256")

    for s in (g, ab, p):
        s.add_argument("--vpk", required=True)
        s.add_argument("--out", required=True)
        s.add_argument("--seconds", type=int, default=600)
        s.add_argument("--keep-cache", action="store_true")
        s.add_argument("--no-install", action="store_true")

    a = ap.parse_args(argv)
    hosts = _parse_hosts(a.host)
    if not hosts:
        sys.exit("no console host given")
    if a.what in ("game", "probes", "_ab-worker") and len(hosts) != 1:
        sys.exit(f"{a.what} takes exactly one --host, got {len(hosts)}: {', '.join(hosts)}")

    _validate_env_list(getattr(a, "env", []), "--env")
    _validate_env_list(getattr(a, "env_a", []), "--env-a")
    _validate_env_list(getattr(a, "env_b", []), "--env-b")

    if a.what == "_ab-worker":
        a.host = hosts[0]
        return _run_ab_worker(a)

    try:
        if a.what == "ab":
            return run_ab(hosts, a)
        a.host = hosts[0]
        c = device.Console(a.host)
        device.settle_runs(c)  # what earlier runs and stagings left, before anything else
        device.reconcile(c)
        rc = run_game(c, a) if a.what == "game" else run_probes(c, a)
        c.close()
    except (device.Failed, ValueError) as e:
        sys.exit(str(e))
    return rc


if __name__ == "__main__":
    sys.exit(main())
