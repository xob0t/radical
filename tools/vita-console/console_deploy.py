"""Deploying a VPK to a console for tools/vita-console/run.py, and the FTP helpers it shares with run.py's integrity
checks: plain listings, a recursive tree listing, streamed remote SHA-256, the verified eboot.bin swap and
deploy_vpk (none | full | auto). Every connection goes through device.Console, which checks the console's lock
receipt; nothing here takes or changes a lock.

run.py re-exports every name here, so `run.<name>` keeps working for callers and tests.
"""

import ftplib
import hashlib
import os
import secrets
import sys
import time
import zipfile
from pathlib import Path

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)
import device  # noqa: E402

EBOOT_MAX_BYTES = 256 << 20          # safety cap for streaming eboot.bin hash over FTP
# A full install of a VPK this big (unpacked) first asks the console agent how much ux0: has free. Below it the check
# would cost an agent launch for a few MiB.
INSTALL_ROOM_CHECK_BYTES = 128 << 20
INSTALL_ROOM_MARGIN_BYTES = 64 << 20
HASH_PROGRESS_BYTES = 64 << 20       # _compare_non_eboot prints progress every this many bytes hashed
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


def plain_entries(folder, entries):
    """A listing's entries, once every name is checked (device.plain_name): nothing is removed or written for a
    listing with a name that could reach outside the folder."""
    bad = [n for n, _, _ in entries if not device.plain_name(n)]
    if bad:
        raise device.Failed(f"{folder}: the listing has names that aren't plain: {bad[:5]!r}")
    return entries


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


# ---- fast FTP tree listing and eboot-only deploy ----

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
    total = sum(meta.non_eboot[low][1] for low in ordered_keys)
    done, shown, t0 = 0, 0, time.monotonic()
    for rel, got_sha in _iter_remote_sha256(c, app_dir, rel_list):
        low = key_by_rel[rel]
        want_rel, want_sz, want_sha = meta.non_eboot[low]
        done += want_sz
        if total >= HASH_PROGRESS_BYTES and done - shown >= HASH_PROGRESS_BYTES:
            shown = done
            secs = max(time.monotonic() - t0, 0.001)
            print(f"deploy: hashed {done >> 20} of {total >> 20} MiB installed in {app_dir} "
                  f"({done / 2**20 / secs:.1f} MiB/s)", flush=True)
        if got_sha is None:
            return f"unreadable installed file {want_rel}"
        if got_sha != want_sha:
            return f"hash mismatch on {want_rel} (console {got_sha[:12]} != VPK {want_sha[:12]})"
    return None, tree


def install_room_needed(vpk, meta):
    """Bytes ux0: must have free for a full install of `vpk`: the VPK as it streams in, its unpacked files and a
    margin (the budget of a VitaShell install, which keeps the VPK beside the unpacked copy). The app it replaces is
    not counted as free: it goes only once the new one is promoted."""
    unpacked = sum(sz for _, sz, _ in meta.entries.values())
    return os.path.getsize(vpk) + unpacked + INSTALL_ROOM_MARGIN_BYTES


def ensure_room_for_install(c, vpk, meta):
    """Before a full install of a big VPK (INSTALL_ROOM_CHECK_BYTES unpacked or more, e.g. one that carries its game
    data in app0:), asks the console agent how much ux0: has free and refuses the install when it lacks room, so a
    half-done install never fills the card. Returns {"free": bytes, "needed": bytes} or None when not checked."""
    unpacked = sum(sz for _, sz, _ in meta.entries.values())
    if unpacked < INSTALL_ROOM_CHECK_BYTES:
        return None
    need = install_room_needed(vpk, meta)
    _, free, how = c.df("ux0:")
    print(f"deploy: ux0: has {free / 2**30:.2f} GiB free ({how}); a full install of {meta.title_id} "
          f"({unpacked / 2**20:.0f} MiB unpacked) needs about {need / 2**30:.2f} GiB", flush=True)
    if free < need:
        raise device.Failed(
            f"{c.host}: ux0: has {free / 2**20:.0f} MiB free, but a full install of {Path(vpk).name} needs about "
            f"{need / 2**20:.0f} MiB (the VPK, its {unpacked / 2**20:.0f} MiB unpacked and a margin); nothing was "
            "installed. Free space on the card or use another console"
        )
    return {"free": free, "needed": need}


def _expected_livearea_appmeta(meta):
    """Maps LiveArea entries in `meta.entries` (`sce_sys/icon0.png`, `sce_sys/pic0.png`,
    `sce_sys/livearea/contents/*`) to `{ur0_rel_lower: (ur0_rel, size)}`."""
    expected = {}
    for low, (rel, sz, _sha) in meta.entries.items():
        if low in ("sce_sys/icon0.png", "sce_sys/pic0.png"):
            ur0_rel = rel[len("sce_sys/"):]
            expected[ur0_rel.lower()] = (ur0_rel, int(sz))
        elif low.startswith("sce_sys/livearea/contents/"):
            rest = rel[len("sce_sys/livearea/contents/"):]
            if rest and "/" not in rest:
                ur0_rel = f"livearea/contents/{rest}"
                expected[ur0_rel.lower()] = (ur0_rel, int(sz))
    return expected


def verify_livearea_appmeta(c, meta):
    """Checks that LiveArea files carried in `meta` (`icon0.png`, `pic0.png`, `livearea/contents/*`) were
    promoted into `ur0:appmeta/<TITLE_ID>/` with matching sizes.

    PS Vita's ScePromoterUtil skips promoting `pic0.png` and `livearea/` into `ur0:appmeta/<TITLE_ID>/` when
    upgrading in place over a title that was first installed without `sce_sys/livearea/` (app.db `tbl_appinfo`
    key 1363286379 retains bit 0x1000). Reading `ur0:appmeta/<TITLE_ID>/` over FTP catches that silent drop
    immediately after deploy without touching `app.db`.
    """
    expected = _expected_livearea_appmeta(meta)
    if not expected:
        return {"present": False, "ok": True, "missing": [], "mismatched": [], "poisoned_upgrade": False}

    root = f"ur0:appmeta/{meta.title_id}"
    need_contents = any(k.startswith("livearea/contents/") for k in expected)
    found = {}
    top = None
    try:
        top = c.listing(root)
        if top is not None:
            for name, is_dir, sz in plain_entries(root, top):
                if not is_dir:
                    found[name.lower()] = int(sz)
        if need_contents:
            contents_dir = f"{root}/livearea/contents"
            sub = c.listing(contents_dir)
            if sub is not None:
                for name, is_dir, sz in plain_entries(contents_dir, sub):
                    if not is_dir:
                        found[f"livearea/contents/{name.lower()}"] = int(sz)
    except (*_FTP_ERRORS, device.Failed) as e:
        return {
            "present": True, "ok": False, "missing": [], "mismatched": [],
            "poisoned_upgrade": False, "error": str(e),
        }

    missing = []
    mismatched = []
    for low in sorted(expected):
        rel, want_sz = expected[low]
        if low not in found:
            missing.append(rel)
        elif found[low] != want_sz:
            mismatched.append(f"{rel} (console {found[low]} != VPK {want_sz})")
    # Poisoned in-place upgrade signature: ur0:appmeta/<TID>/ exists with icon0.png matching the VPK,
    # while every expected livearea/contents/* entry (and pic0.png, if carried by the VPK) is missing
    # and no other LiveArea entry has a size mismatch.
    expected_contents = [low for low in expected if low.startswith("livearea/contents/")]
    missing_lower = {m.lower() for m in missing}
    poisoned_upgrade = bool(
        top is not None
        and "icon0.png" in expected
        and "icon0.png" in found
        and found["icon0.png"] == expected["icon0.png"][1]
        and bool(expected_contents)
        and all(low in missing_lower for low in expected_contents)
        and ("pic0.png" not in expected or "pic0.png" in missing_lower)
        and not mismatched
    )
    return {
        "present": True,
        "ok": not missing and not mismatched,
        "missing": missing,
        "mismatched": mismatched,
        "poisoned_upgrade": poisoned_upgrade,
    }


def _warn_livearea_appmeta(title_id, la):
    if not la.get("present") or la.get("ok"):
        return
    if la.get("error"):
        print(f"deploy: WARNING: could not verify ur0:appmeta/{title_id}/ LiveArea ({la['error']})", flush=True)
        return
    parts = []
    if la.get("missing"):
        parts.append(f"missing: {', '.join(la['missing'])}")
    if la.get("mismatched"):
        parts.append(f"size mismatch: {', '.join(la['mismatched'])}")
    detail = "; ".join(parts)
    if la.get("poisoned_upgrade"):
        print(
            f"deploy: WARNING: LiveArea metadata in ur0:appmeta/{title_id}/ is incomplete ({detail}). "
            f"On PS Vita, ScePromoterUtil skips promoting livearea/ and pic0.png into ur0:appmeta/{title_id}/ when "
            f"upgrading in place over a title originally installed without LiveArea (app.db tbl_appinfo key 1363286379 "
            f"retains bit 0x1000). Delete the {title_id} bubble on the Vita home screen (saves in ux0:data/radical/ "
            f"are unaffected) and reinstall with --deploy full.",
            flush=True,
        )
    else:
        print(
            f"deploy: WARNING: LiveArea metadata in ur0:appmeta/{title_id}/ does not match VPK ({detail}).",
            flush=True,
        )


def _full_install(c, vpk, meta):
    room = ensure_room_for_install(c, vpk, meta)
    if room is not None:
        _ensure_apps_stopped(c)  # the agent that answered df exits on its own; make sure nothing runs
    reply = c.install(str(vpk))
    la = verify_livearea_appmeta(c, meta)
    _warn_livearea_appmeta(meta.title_id, la)
    return reply, room, la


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
        reply, room, la = _full_install(c, vpk, meta)
        elapsed = time.monotonic() - t0
        print(f"deploy (full): {reply} ({elapsed:.1f} s)", flush=True)
        out = {"method": "full", "reason": "forced", "elapsed_s": elapsed, "room": room}
        if la["present"]:
            out["livearea"] = la
        return out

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

    la_auto = None
    if fallback is None:
        la_auto = verify_livearea_appmeta(c, meta)
        if la_auto["present"] and la_auto.get("mismatched"):
            fallback = f"ur0:appmeta/{meta.title_id} mismatch: {', '.join(la_auto['mismatched'][:3])}"

    if fallback is None:
        eboot_info = tree.get("eboot.bin") if tree else None
        live_rel = eboot_info[0] if eboot_info is not None else "eboot.bin"
        eboot_remote = f"{app_dir}/{live_rel}"
        if eboot_info is not None and eboot_info[1] == meta.eboot_size:
            res = stream_sha256_or_none(c, eboot_remote, max(meta.eboot_size, 1) + (1 << 20))
            if res is not None and res[1] == meta.eboot_sha256:
                if la_auto is not None:
                    _warn_livearea_appmeta(meta.title_id, la_auto)
                elapsed = time.monotonic() - t0
                print(f"deploy (up-to-date): {meta.title_id} matches VPK ({elapsed:.1f} s)", flush=True)
                out = {"method": "up-to-date", "reason": "all VPK entries match console", "elapsed_s": elapsed}
                if la_auto is not None and la_auto["present"]:
                    out["livearea"] = la_auto
                return out
        try:
            _atomic_replace_eboot(c, vpk, meta, app_dir, live_rel=live_rel)
        except _EbootSwapFailed as e:
            c.close()
            fallback = str(e)
        else:
            if la_auto is not None:
                _warn_livearea_appmeta(meta.title_id, la_auto)
            elapsed = time.monotonic() - t0
            mib = meta.eboot_size / (1 << 20)
            print(f"deploy (eboot-only): verified & swapped {mib:.1f} MiB eboot.bin at {app_dir}/eboot.bin ({elapsed:.1f} s)",
                  flush=True)
            out = {
                "method": "eboot-only",
                "reason": "non-eboot entries matched; verified temp upload & swapped eboot.bin over FTP",
                "elapsed_s": elapsed,
            }
            if la_auto is not None and la_auto["present"]:
                out["livearea"] = la_auto
            return out

    print(f"deploy: eboot-only skipped ({fallback}); running full install", flush=True)
    reply, room, la = _full_install(c, vpk, meta)
    elapsed = time.monotonic() - t0
    print(f"deploy (full): {reply} ({elapsed:.1f} s)", flush=True)
    out = {"method": "full", "reason": fallback, "elapsed_s": elapsed, "room": room}
    if la["present"]:
        out["livearea"] = la
    return out
