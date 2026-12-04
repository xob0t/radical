#!/bin/bash
# Copies a texture pack (a manifest and its pages, written by a game port's build step) to the Vita host's emulated
# ux0, at ux0:radical-data/texture-pack on every Vita3K instance (<root>/data/Vita3K/ux0/radical-data/texture-pack
# on the Vita host, outside any repository), for the engine probe's texture-pack check (hosts/vita/main.cpp,
# tools/vita-engine/emu.sh). It writes `<sha256> ux0:radical-data/<versioned-dir>/manifest.bin` to
# ux0:radical-data/texture-pack.request as the single atomic commit point: the probe reads that immutable version
# directory directly, and fails if it isn't there or is another. The `texture-pack` symlink is updated afterwards as a
# convenience only.
#
#   bash tools/texture-pack/stage.sh <manifest> [--all]
#   bash tools/texture-pack/stage.sh --clear       # no pack requested: the probe runs its synthetic cases only
#
# Copies the manifest and every container. The --all option selects the same files.
#
# The host is RADICAL_STAGE_HOST, else the local config's (docs/local-config.md: vita_host.ssh, or RADICAL_VITA_HOST);
# <root> is its vita_host.root (or RADICAL_VITA_ROOT). Without them the staging refuses before ssh.
#
# How it publishes safely:
# - Local preflight validates the manifest and verifies every file against what the manifest declares (manifest.py's
#   pack_files and verify_pack), pinning expected sizes and SHA-256s in a checksum list (CHECK_SHA) before touching ssh.
# - One remote flock on a per-destination lock file is held for the entire operation in a single ssh session:
#   reconcile, transfer, verify into an immutable versioned folder (texture-pack.v-<manifest16>-<content16>),
#   atomically write texture-pack.request (the single commit point), update the convenience texture-pack symlink
#   (migrating a legacy real directory without an ENOENT window via renameat2 RENAME_EXCHANGE), and prune old versions.
#   --clear takes the exact same lock.
# - Reader holds: readers (tools/vita-engine/emu.sh) take a shared flock on `<version>.hold` while briefly holding the
#   staging lock, then release the staging lock and keep the shared hold for the whole run. Pruning and --clear only
#   delete a version (or migrated legacy directory) after taking an exclusive non-blocking flock on its `.hold` file.
set -euo pipefail
MANIFEST=
ALL=
CLEAR=
while [ $# -gt 0 ]; do
  case "$1" in
    --all) ALL=1; shift ;;
    --clear) CLEAR=1; shift ;;
    -*) echo "unknown argument $1" >&2; exit 2 ;;
    *)
      if [ -n "$MANIFEST" ]; then
        echo "unexpected extra argument: $1" >&2
        exit 2
      fi
      MANIFEST="$1"
      shift
      ;;
  esac
done
if [ -n "$CLEAR" ]; then
  if [ -n "$MANIFEST" ] || [ -n "$ALL" ]; then
    echo "--clear cannot be combined with a manifest or --all" >&2
    exit 2
  fi
fi

. "$(cd "$(dirname "$0")/../.." && pwd)/tools/vita_host.sh"
HOST="${RADICAL_STAGE_HOST:-}"
[ -n "$HOST" ] || HOST=$(vita_host_ssh) || exit 2
VROOT=$(vita_host_root) || exit 2
DEFAULT_ROOT="$VROOT/data/Vita3K/ux0/radical-data"
ROOT="${RADICAL_STAGE_ROOT:-$DEFAULT_ROOT}"
while [ "$ROOT" != "/" ] && [ "${ROOT%/}" != "$ROOT" ]; do
  ROOT="${ROOT%/}"
done
LOCK_WAIT="${RADICAL_STAGE_LOCK_WAIT:-1800}"
KEEP="${RADICAL_STAGE_KEEP:-2}"
[ "$ROOT" != "/" ] && [[ "$ROOT" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$ROOT" =~ (^|/)\.\.(/|$) ]] ||
  { echo "bad RADICAL_STAGE_ROOT: $ROOT" >&2; exit 2; }
if [ -n "${RADICAL_STAGE_LOCK:-}" ]; then
  LOCK_PATH="$RADICAL_STAGE_LOCK"
elif [ "$ROOT" = "$DEFAULT_ROOT" ]; then
  LOCK_PATH="$VROOT/radical/locks/stage-texture-pack.lock"
else
  LOCK_PATH="$ROOT/.texture-pack.lock"
fi
[ "$LOCK_PATH" != "/" ] && [[ "$LOCK_PATH" != */ ]] && [[ "$LOCK_PATH" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$LOCK_PATH" =~ (^|/)\.\.(/|$) ]] ||
  { echo "bad RADICAL_STAGE_LOCK: $LOCK_PATH" >&2; exit 2; }
[[ "$LOCK_WAIT" =~ ^[0-9]+$ ]] || { echo "bad RADICAL_STAGE_LOCK_WAIT: $LOCK_WAIT" >&2; exit 2; }
[[ "$KEEP" =~ ^[1-9][0-9]*$ ]] || { echo "bad RADICAL_STAGE_KEEP: $KEEP" >&2; exit 2; }
LOCK_DIR=$(dirname "$LOCK_PATH")

# Shared remote Python helper for reconcile, publish, and clear (all run under the per-destination flock).
REMOTE_PY='
import ctypes
import errno
import hashlib
import json
import os
import re
import secrets
import shutil
import signal
import stat
import sys
from pathlib import Path

try:
    import fcntl
except ImportError:
    fcntl = None

EXPECTED_NAME = ".radical-stage-expected.json"
VERIFIED_NAME = ".radical-verified"
HEX64 = re.compile(r"^[0-9a-f]{64}$")
VERSION_DIR_RE = re.compile(r"^texture-pack\.v-([0-9a-f]{16})-([0-9a-f]{16})$")
REQUEST_VERSIONED_RE = re.compile(
    r"^([0-9a-f]{64}) ux0:radical-data/(texture-pack\.v-[0-9a-f]{16}-[0-9a-f]{16})/manifest\.bin$"
)


def _install_signal_handlers():
    def _on_term(signum, _frame):
        sys.exit(128 + signum)

    for name in ("SIGTERM", "SIGHUP"):
        sig = getattr(signal, name, None)
        if sig is not None:
            try:
                signal.signal(sig, _on_term)
            except (OSError, ValueError):
                pass


def plain(n):
    return (bool(n) and n == n.strip() and n not in (".", "..")
            and not re.search(r"[\x00-\x1f\x7f/\\]", n))


def read_regular_hash(path):
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(path, flags)
    except OSError as e:
        return None, None, f"missing or unreadable ({e})"
    with os.fdopen(fd, "rb") as fh:
        st = os.fstat(fh.fileno())
        if not stat.S_ISREG(st.st_mode):
            return None, None, "not a regular file"
        h = hashlib.sha256()
        size = 0
        while True:
            chunk = fh.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
            size += len(chunk)
        return size, h.hexdigest(), None


def fsync_dir(path):
    if hasattr(os, "O_DIRECTORY"):
        try:
            fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
        except OSError:
            pass


def write_file_atomic(parent, target, data):
    tmp = parent / f"{target.name}.tmp.{os.getpid()}.{secrets.token_hex(4)}"
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0)
    fd = os.open(tmp, flags, 0o644)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(tmp, target)
        fsync_dir(parent)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def verify_version_dir(vdir):
    """Returns (manifest_sha256, content_sha256) if vdir is a fully verified versioned pack directory, else None."""
    if os.path.islink(vdir) or not os.path.isdir(vdir):
        return None
    m = VERSION_DIR_RE.fullmatch(vdir.name)
    if not m:
        return None
    marker = vdir / VERIFIED_NAME
    if os.path.islink(marker) or not os.path.isfile(marker):
        return None
    try:
        info = json.loads(marker.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if not isinstance(info, dict):
        return None
    msha = info.get("manifest_sha256")
    csha = info.get("content_sha256")
    files = info.get("files")
    if not (isinstance(msha, str) and HEX64.fullmatch(msha)
            and isinstance(csha, str) and HEX64.fullmatch(csha)
            and isinstance(files, list) and files):
        return None
    if m.group(1) != msha[:16] or m.group(2) != csha[:16]:
        return None
    want_names = set()
    manifest_ok = False
    for entry in files:
        if not isinstance(entry, dict):
            return None
        fname, fsize, fsha = entry.get("name"), entry.get("size"), entry.get("sha256")
        if not (isinstance(fname, str) and plain(fname) and fname != VERIFIED_NAME
                and isinstance(fsize, int) and not isinstance(fsize, bool) and fsize >= 0
                and isinstance(fsha, str) and HEX64.fullmatch(fsha)):
            return None
        if fname in want_names:
            return None
        want_names.add(fname)
        if fname == "manifest.bin" and fsha == msha:
            manifest_ok = True
    if not manifest_ok:
        return None
    try:
        actual = set(os.listdir(vdir))
    except OSError:
        return None
    if actual != (want_names | {VERIFIED_NAME}):
        return None
    for entry in files:
        got_size, got_sha, err = read_regular_hash(vdir / entry["name"])
        if err or got_size != entry["size"] or got_sha != entry["sha256"]:
            return None
    return msha, csha


def format_request(msha, vname):
    return f"{msha} ux0:radical-data/{vname}/manifest.bin\n".encode("utf-8")


def read_request(req):
    """Returns (kind, sha, vname): kind is missing | versioned | legacy | invalid."""
    if not os.path.lexists(req):
        return "missing", None, None
    if os.path.islink(req) or not os.path.isfile(req):
        return "invalid", None, None
    try:
        text = req.read_text(encoding="utf-8").strip()
    except OSError:
        return "invalid", None, None
    m = REQUEST_VERSIONED_RE.fullmatch(text)
    if m:
        return "versioned", m.group(1), m.group(2)
    if HEX64.fullmatch(text):
        return "legacy", text, None
    return "invalid", None, None


def swap_symlink_atomic(root, dest, target_name):
    link_tmp = root / f"texture-pack.link-new.{os.getpid()}.{secrets.token_hex(4)}"
    os.symlink(target_name, link_tmp)
    try:
        os.replace(link_tmp, dest)
        fsync_dir(root)
    except BaseException:
        try:
            os.unlink(link_tmp)
        except OSError:
            pass
        raise


def rename_exchange(src, dst):
    """Atomically exchanges src and dst via Linux renameat2(RENAME_EXCHANGE). Returns True on success or False
    when renameat2 is unavailable or unsupported on this platform/filesystem."""
    if sys.platform != "linux":
        return False
    libc = ctypes.CDLL(None, use_errno=True)
    fn = getattr(libc, "renameat2", None)
    if fn is None:
        return False
    fn.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint]
    fn.restype = ctypes.c_int
    rc = fn(-100, os.fsencode(src), -100, os.fsencode(dst), 2)
    if rc != 0:
        err = ctypes.get_errno()
        if err in (errno.ENOSYS, errno.EINVAL, errno.EOPNOTSUPP):
            return False
        raise OSError(err, os.strerror(err), str(src), None, str(dst))
    return True


def update_convenience_symlink(root, dest, target_name):
    """Points `dest` at `target_name`. If `dest` is a legacy real directory, defers migration while a reader holds
    `texture-pack.hold` (so path-based reads under `texture-pack/` stay on the legacy version); once unheld, migrates
    it to `texture-pack.legacy.*` atomically with renameat2(RENAME_EXCHANGE) so there is no ENOENT window."""
    if os.path.islink(dest):
        try:
            if os.readlink(dest) == target_name:
                return
        except OSError:
            pass
        swap_symlink_atomic(root, dest, target_name)
        return
    if os.path.isdir(dest):
        if not is_unheld(dest):
            print("kept texture-pack: legacy directory is held by a reader; migration deferred")
            return
        legacy = root / f"texture-pack.legacy.{os.getpid()}.{secrets.token_hex(4)}"
        old_hold = root / "texture-pack.hold"
        new_hold = root / f"{legacy.name}.hold"
        linked_hold = False
        exchanged = False
        os.symlink(target_name, legacy)
        try:
            if os.path.lexists(old_hold) and not os.path.islink(old_hold) and os.path.isfile(old_hold):
                os.link(old_hold, new_hold)
                linked_hold = True
            if rename_exchange(legacy, dest):
                exchanged = True
            else:
                # Non-Linux / unsupported-fs fallback.
                os.unlink(legacy)
                os.replace(dest, legacy)
                exchanged = True
                try:
                    swap_symlink_atomic(root, dest, target_name)
                except BaseException as swap_err:
                    rollback_err = None
                    try:
                        if not os.path.lexists(dest) and os.path.exists(legacy):
                            os.replace(legacy, dest)
                            exchanged = False
                    except OSError as rb_err:
                        rollback_err = rb_err
                    if rollback_err is not None:
                        raise RuntimeError(
                            f"symlink swap failed ({swap_err}); rollback of legacy dir also failed ({rollback_err})"
                        ) from swap_err
                    raise
            fsync_dir(root)
            if linked_hold:
                try:
                    os.unlink(old_hold)
                except OSError:
                    pass
        except BaseException:
            if not exchanged and os.path.islink(legacy):
                try:
                    os.unlink(legacy)
                except OSError:
                    pass
            if not exchanged and linked_hold and os.path.exists(old_hold) and os.path.exists(new_hold):
                try:
                    os.unlink(new_hold)
                except OSError:
                    pass
            raise
        return
    swap_symlink_atomic(root, dest, target_name)


def _open_hold_exclusive_nb(hold):
    """If `hold` exists and is a regular file, acquires a non-blocking exclusive flock on it and returns the open
    fd. Returns None if no hold file exists, or False if another process holds a lock on it."""
    if not os.path.lexists(hold) or os.path.islink(hold) or not os.path.isfile(hold):
        return None
    if fcntl is None:
        return None
    try:
        fd = os.open(hold, os.O_RDWR | getattr(os, "O_NOFOLLOW", 0))
    except OSError:
        try:
            fd = os.open(hold, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0))
        except OSError:
            return False
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        os.close(fd)
        return False
    except OSError as e:
        os.close(fd)
        if e.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
            return False
        raise
    return fd


def is_unheld(p):
    hold = Path(str(p) + ".hold")
    fd = _open_hold_exclusive_nb(hold)
    if fd is False:
        return False
    if fd is not None:
        os.close(fd)
    return True


def try_remove_held_dir(p):
    """Deletes directory `p` (and `<p>.hold` if present) only if no reader holds `<p>.hold`. Returns True if removed."""
    hold = Path(str(p) + ".hold")
    fd = _open_hold_exclusive_nb(hold)
    if fd is False:
        print(f"kept {p.name}: a reader holds it")
        return False
    unlinked = False
    try:
        shutil.rmtree(p)
        if os.path.lexists(hold) and not os.path.isdir(hold):
            try:
                os.unlink(hold)
                unlinked = True
            except OSError:
                pass
        print(f"removed {p.name}")
        return True
    finally:
        if fd is not None:
            os.close(fd)
        if not unlinked and os.name == "nt" and os.path.lexists(hold) and not os.path.isdir(hold):
            try:
                os.unlink(hold)
            except OSError:
                pass


def try_remove_orphan_hold(hold):
    fd = _open_hold_exclusive_nb(hold)
    if fd is False:
        return False
    unlinked = False
    try:
        if os.path.lexists(hold) and not os.path.isdir(hold):
            try:
                os.unlink(hold)
                unlinked = True
            except OSError:
                pass
        return True
    finally:
        if fd is not None:
            os.close(fd)
        if not unlinked and os.name == "nt" and os.path.lexists(hold) and not os.path.isdir(hold):
            try:
                os.unlink(hold)
            except OSError:
                pass


def reconcile(root):
    """Heals state from any interrupted prior publish, migration, or --clear before starting new work.
    `texture-pack.request` is the single commit point; never resurrects a removed request or promotes unverified data."""
    dest = root / "texture-pack"
    req = root / "texture-pack.request"
    kind, req_sha, req_vname = read_request(req)

    if kind == "versioned":
        verified = verify_version_dir(root / req_vname)
        if verified is not None and verified[0] == req_sha:
            update_convenience_symlink(root, dest, req_vname)
            return
        # Request points to missing or unverified version: drop invalid request and broken symlink.
        if os.path.lexists(req) and not os.path.isdir(req):
            os.unlink(req)
        if os.path.islink(dest):
            os.unlink(dest)
        return

    if kind == "legacy":
        if os.path.islink(dest):
            target = os.readlink(dest)
            if plain(target):
                verified = verify_version_dir(root / target)
                if verified is not None and verified[0] == req_sha:
                    write_file_atomic(root, req, format_request(req_sha, target))
                    return
        elif os.path.isdir(dest):
            # Legacy real directory with legacy sha-only request: leave intact until a verified publish migrates it.
            return
        # Missing dest or broken symlink with legacy sha-only request: recover only from a verified version matching req_sha.
        candidates = []
        for name in os.listdir(root):
            if VERSION_DIR_RE.fullmatch(name):
                p = root / name
                if not os.path.islink(p) and os.path.isdir(p):
                    try:
                        mtime = os.lstat(p).st_mtime
                    except OSError:
                        continue
                    candidates.append((mtime, name, p))
        candidates.sort(reverse=True)
        for _, name, p in candidates:
            verified = verify_version_dir(p)
            if verified is not None and verified[0] == req_sha:
                write_file_atomic(root, req, format_request(req_sha, name))
                update_convenience_symlink(root, dest, name)
                return
        if os.path.lexists(req) and not os.path.isdir(req):
            os.unlink(req)
        if os.path.islink(dest):
            os.unlink(dest)
        return

    if kind == "invalid":
        if os.path.lexists(req) and not os.path.isdir(req):
            os.unlink(req)
        if os.path.islink(dest):
            os.unlink(dest)
        return

    # kind == "missing": cleared or never staged. Never resurrect texture-pack.request; drop leftover symlink.
    if os.path.islink(dest):
        os.unlink(dest)


def cleanup_and_prune(root, active_name, keep):
    stale_exact = ("texture-pack.old", "texture-pack.new", "texture-pack.request.new")
    stale_prefixes = (
        "texture-pack.stage.",
        "texture-pack.link-new.",
        "texture-pack.request.tmp.",
        "texture-pack.broken.",
    )
    versions = []
    for name in sorted(os.listdir(root)):
        if name.endswith(".hold"):
            continue
        p = root / name
        if name in stale_exact or any(name.startswith(pref) for pref in stale_prefixes):
            if os.path.islink(p) or not os.path.isdir(p):
                try:
                    os.unlink(p)
                except OSError:
                    pass
            else:
                shutil.rmtree(p, ignore_errors=True)
            continue
        if name.startswith("texture-pack.legacy."):
            if os.path.islink(p) or not os.path.isdir(p):
                try:
                    os.unlink(p)
                except OSError:
                    pass
            else:
                try_remove_held_dir(p)
            continue
        if name.startswith("texture-pack.v-") and name != active_name:
            if not os.path.islink(p) and os.path.isdir(p) and verify_version_dir(p) is not None:
                try:
                    mtime = os.lstat(p).st_mtime
                except OSError:
                    mtime = 0.0
                versions.append((mtime, name, p))
            else:
                if os.path.islink(p) or not os.path.isdir(p):
                    try:
                        os.unlink(p)
                    except OSError:
                        pass
                else:
                    try_remove_held_dir(p)
    versions.sort(reverse=True)
    for _, _, p in versions[max(keep - 1, 0):]:
        try_remove_held_dir(p)

    # Remove orphan .hold files whose target directory no longer exists (only if unheld).
    dest = root / "texture-pack"
    for name in sorted(os.listdir(root)):
        if not name.endswith(".hold"):
            continue
        if not (name == "texture-pack.hold" or name.startswith("texture-pack.v-") or name.startswith("texture-pack.legacy.")):
            continue
        target_name = name[:-5]
        target_path = root / target_name
        if target_name == "texture-pack":
            if not os.path.islink(dest) and os.path.isdir(dest):
                continue
        elif os.path.lexists(target_path):
            continue
        try_remove_orphan_hold(root / name)


def clear_all(root):
    """Clears the active request, removes the convenience symlink, and deletes all unheld version/legacy directories."""
    req = root / "texture-pack.request"
    dest = root / "texture-pack"
    # Single commit point for "no pack requested": remove texture-pack.request first.
    if os.path.lexists(req) and not os.path.isdir(req):
        os.unlink(req)
        fsync_dir(root)
    if os.path.islink(dest) or (os.path.lexists(dest) and not os.path.isdir(dest)):
        os.unlink(dest)
    elif os.path.isdir(dest):
        try_remove_held_dir(dest)

    stale_exact = ("texture-pack.old", "texture-pack.new", "texture-pack.request.new")
    stale_prefixes = (
        "texture-pack.stage.",
        "texture-pack.link-new.",
        "texture-pack.request.tmp.",
        "texture-pack.broken.",
    )
    for name in sorted(os.listdir(root)):
        if name.endswith(".hold"):
            continue
        p = root / name
        if name in stale_exact or any(name.startswith(pref) for pref in stale_prefixes):
            if os.path.islink(p) or not os.path.isdir(p):
                try:
                    os.unlink(p)
                except OSError:
                    pass
            else:
                shutil.rmtree(p, ignore_errors=True)
            continue
        if name.startswith("texture-pack.v-") or name.startswith("texture-pack.legacy."):
            if os.path.islink(p) or not os.path.isdir(p):
                try:
                    os.unlink(p)
                except OSError:
                    pass
            else:
                try_remove_held_dir(p)

    for name in sorted(os.listdir(root)):
        if not name.endswith(".hold"):
            continue
        if not (name == "texture-pack.hold" or name.startswith("texture-pack.v-") or name.startswith("texture-pack.legacy.")):
            continue
        target_name = name[:-5]
        if not os.path.lexists(root / target_name) or (target_name == "texture-pack" and os.path.islink(root / target_name)):
            try_remove_orphan_hold(root / name)
    fsync_dir(root)


def publish(root, stage, want_sha, want_check_sha, keep):
    exp_path = stage / EXPECTED_NAME
    if not os.path.lexists(exp_path):
        sys.exit("incomplete transfer: missing checksum list")
    _, got_check_sha, err = read_regular_hash(exp_path)
    if err:
        sys.exit(f"checksum list unreadable: {err}")
    if got_check_sha != want_check_sha:
        sys.exit(f"checksum list SHA-256 mismatch: {got_check_sha} != {want_check_sha}")

    meta = json.loads(exp_path.read_text(encoding="utf-8"))
    if meta.get("manifest_sha256") != want_sha:
        sys.exit("checksum list manifest SHA-256 mismatch")
    entries = meta.get("files")
    if not isinstance(entries, list) or not entries:
        sys.exit("checksum list has no files")

    expected_srcs = set()
    for entry in entries:
        src, dst = entry.get("src"), entry.get("dst")
        if not (isinstance(src, str) and isinstance(dst, str) and plain(src) and plain(dst)
                and dst != VERIFIED_NAME):
            sys.exit(f"unsafe entry in checksum list: {entry!r}")
        expected_srcs.add(src)

    actual = set(os.listdir(stage))
    want_actual = expected_srcs | {EXPECTED_NAME}
    if actual != want_actual:
        missing = sorted(want_actual - actual)
        extra = sorted(actual - want_actual)
        sys.exit(f"incomplete or unexpected staged files (missing={missing[:5]}, extra={extra[:5]})")

    verified_files = []
    for entry in entries:
        src, dst = entry["src"], entry["dst"]
        size, digest, err = read_regular_hash(stage / src)
        if err or size != entry["size"] or digest != entry["sha256"]:
            want_size = entry["size"]
            sys.exit(f"staged file {src} failed verification: err={err} size={size}/{want_size} sha256={digest}")
        verified_files.append({"name": dst, "size": size, "sha256": digest})

    for entry in entries:
        src, dst = entry["src"], entry["dst"]
        if src != dst:
            os.replace(stage / src, stage / dst)

    _, msha, err = read_regular_hash(stage / "manifest.bin")
    if err or msha != want_sha:
        sys.exit(f"staged manifest.bin SHA-256 mismatch: err={err} sha256={msha} != {want_sha}")

    exp_path.unlink()
    verified_doc = json.dumps(
        {"manifest_sha256": want_sha, "content_sha256": want_check_sha, "files": verified_files},
        sort_keys=True,
    ).encode("utf-8") + b"\n"
    write_file_atomic(stage, stage / VERIFIED_NAME, verified_doc)

    vname = f"texture-pack.v-{want_sha[:16]}-{want_check_sha[:16]}"
    vdir = root / vname
    dest = root / "texture-pack"
    req = root / "texture-pack.request"

    if os.path.lexists(vdir):
        if verify_version_dir(vdir) == (want_sha, want_check_sha):
            shutil.rmtree(stage)
        else:
            if not is_unheld(vdir):
                sys.exit(f"existing version {vname} failed verification while held by a reader")
            broken = root / f"texture-pack.broken.{os.getpid()}.{secrets.token_hex(4)}"
            os.replace(vdir, broken)
            os.replace(stage, vdir)
            shutil.rmtree(broken, ignore_errors=True)
    else:
        os.replace(stage, vdir)
    os.utime(vdir, None)
    fsync_dir(root)

    # Single atomic commit point: publish `<sha256> ux0:radical-data/<vname>/manifest.bin` to texture-pack.request.
    # The version directory is already verified and immutable; no re-hash or rollback is needed if this fails.
    try:
        write_file_atomic(root, req, format_request(want_sha, vname))
    except Exception as e:
        sys.exit(f"updating texture-pack.request failed (prior active version untouched): {e}")

    # Update the convenience symlink after the request commit point (migrating a legacy real dir without ENOENT).
    try:
        update_convenience_symlink(root, dest, vname)
    except Exception as e:
        sys.exit(f"texture-pack.request committed {vname}, but updating convenience symlink failed: {e}")

    cleanup_and_prune(root, vname, keep)


_install_signal_handlers()
mode = sys.argv[1]
root = Path(sys.argv[2])
if mode == "reconcile":
    reconcile(root)
elif mode == "clear":
    clear_all(root)
elif mode == "publish":
    publish(root, Path(sys.argv[3]), sys.argv[4], sys.argv[5], int(sys.argv[6]))
else:
    sys.exit(f"unknown mode: {mode}")
'
QPY="'${REMOTE_PY//\'/\'\\\'\'}'"

if [ -n "$CLEAR" ]; then
  CLEAR_SCRIPT='
set -euo pipefail
ROOT=$1
PY_CODE=$2
trap "exit 130" INT
trap "exit 143" TERM
trap "exit 129" HUP
mkdir -p -- "$ROOT"
python3 -c "$PY_CODE" clear "$ROOT" </dev/null
'
  QCLEAR="'${CLEAR_SCRIPT//\'/\'\\\'\'}'"
  RC=0
  ssh "$HOST" "mkdir -p -- '$LOCK_DIR' && exec flock -E 75 -w $LOCK_WAIT '$LOCK_PATH' bash -c $QCLEAR _ '$ROOT' $QPY" || RC=$?
  if [ "$RC" -eq 75 ]; then
    echo "$HOST:$LOCK_PATH stayed held (another texture-pack staging)" >&2
    exit 3
  fi
  if [ "$RC" -ne 0 ]; then
    exit "$RC"
  fi
  echo "cleared"
  exit 0
fi

[ -n "$MANIFEST" ] && [ -f "$MANIFEST" ] || { echo "usage: stage.sh <manifest> [--all] | --clear" >&2; exit 2; }
HERE=$(cd "$(dirname "$0")" && pwd)
DIR=$(cd "$(dirname "$MANIFEST")" && pwd)
MODE=probe-pages
[ -n "$ALL" ] && MODE=all-files

TMPDIR=$(mktemp -d)
cleanup() {
  [ -z "$TMPDIR" ] || rm -rf -- "$TMPDIR"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# Verify the manifest and every file it declares locally (manifest.py pack_files + verify_pack) before touching ssh.
# Pin the manifest-declared sizes and the SHA-256s computed from the verified bytes into .radical-stage-expected.json
# (pinned by CHECK_SHA on the remote command line), so truncated/corrupted local files or modified tar streams can
# never be published.
HERE_PY=$(cygpath -w "$HERE" 2>/dev/null || echo "$HERE")
MANIFEST_PY=$(cygpath -w "$MANIFEST" 2>/dev/null || echo "$MANIFEST")
DIR_PY=$(cygpath -w "$DIR" 2>/dev/null || echo "$DIR")
TMPDIR_PY=$(cygpath -w "$TMPDIR" 2>/dev/null || echo "$TMPDIR")
META=$(python -I -B -X utf8 - "$HERE_PY" "$MANIFEST_PY" "$DIR_PY" "$MODE" "$TMPDIR_PY" <<'EOF'
import hashlib
import importlib.util
import json
import os
import re
import stat
import struct
import sys
from pathlib import Path

here, manifest_path, pack_dir, mode, tmp_dir = (Path(p) for p in sys.argv[1:6])
spec = importlib.util.spec_from_file_location("radical_tp_manifest", here / "manifest.py")
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

EXPECTED_NAME = ".radical-stage-expected.json"
VERIFIED_NAME = ".radical-verified"

def plain(n):
    return (bool(n) and n == n.strip() and n not in (".", "..")
            and not re.search(r"[\x00-\x1f\x7f/\\]", n))

name = manifest_path.name
if not plain(name) or name in (EXPECTED_NAME, VERIFIED_NAME):
    sys.exit(f"unsafe manifest file name: {name!r}")

try:
    if manifest_path.is_symlink() or manifest_path.resolve(strict=True).parent != pack_dir.resolve(strict=True):
        sys.exit(f"{manifest_path}: not a regular file in {pack_dir}")
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0)
    fd = os.open(manifest_path, flags)
except OSError as e:
    sys.exit(f"cannot open manifest {manifest_path}: {e}")

with os.fdopen(fd, "rb") as fh:
    st = os.fstat(fh.fileno())
    if not stat.S_ISREG(st.st_mode):
        sys.exit(f"{manifest_path}: not a regular file")
    data = fh.read()

sha = hashlib.sha256(data).hexdigest()

try:
    listed = mod.pack_files(data)
    extra = [n for n, _ in listed] if mode == "all-files" else mod.probe_files(data)
except (ValueError, struct.error, UnicodeDecodeError) as e:
    sys.exit(f"{manifest_path}: invalid texture pack manifest: {e}")

digests = {}
try:
    bad = mod.verify_pack(pack_dir, data, mod.lz4_decoder(), digests)
except (ValueError, struct.error, UnicodeDecodeError) as e:
    sys.exit(f"{manifest_path}: manifest verification failed: {e}")
if bad:
    idx, why = bad[0]
    sys.exit(f"{manifest_path}: page {idx} failed manifest verification: {why} ({len(bad)} page(s) failed)")

declared_sizes = {}
for fname, fsize in listed:
    if fname in declared_sizes and declared_sizes[fname] != fsize:
        sys.exit(f"{manifest_path}: conflicting declared sizes for {fname}")
    declared_sizes[fname] = fsize

files = [name] + list(extra)
entries = []
seen_src = set()
seen_dst = set()
for f in files:
    if not plain(f) or f in (EXPECTED_NAME, VERIFIED_NAME):
        sys.exit(f"unsafe file name in pack: {f!r}")
    if f in seen_src:
        continue
    seen_src.add(f)
    if f == name:
        size = len(data)
        digest = sha
        dst = "manifest.bin"
    else:
        if f not in declared_sizes or f not in digests:
            sys.exit(f"{manifest_path}: file {f!r} was not verified against the manifest")
        size = declared_sizes[f]
        digest = digests[f]
        dst = f
    if dst in seen_dst:
        sys.exit(f"duplicate staged file name: {dst}")
    seen_dst.add(dst)
    entries.append({"src": f, "dst": dst, "size": size, "sha256": digest})

expected = json.dumps({"manifest_sha256": sha, "files": entries}, sort_keys=True).encode("utf-8") + b"\n"
(tmp_dir / EXPECTED_NAME).write_bytes(expected)
(tmp_dir / "files.txt").write_text("\n".join(e["src"] for e in entries) + "\n", encoding="utf-8", newline="\n")
check_sha = hashlib.sha256(expected).hexdigest()
print(f"{sha} {check_sha}")
EOF
)
read -r SHA CHECK_SHA <<< "${META%$'\r'}"
[[ "$SHA" =~ ^[0-9a-f]{64}$ ]] || { echo "bad sha256: $SHA" >&2; exit 1; }
[[ "$CHECK_SHA" =~ ^[0-9a-f]{64}$ ]] || { echo "bad checksum list sha256: $CHECK_SHA" >&2; exit 1; }

FILES=()
while IFS= read -r line; do
  line=${line%$'\r'}
  [ -n "$line" ] && FILES+=("$line")
done < "$TMPDIR/files.txt"
[ ${#FILES[@]} -gt 0 ] || { echo "no files to stage for $MANIFEST" >&2; exit 1; }

echo "staging ${#FILES[@]} files from $DIR (manifest $SHA)"

REMOTE_SCRIPT='
set -euo pipefail
ROOT=$1
SHA=$2
CHECK_SHA=$3
KEEP=$4
PY_CODE=$5
STAGE=""
cleanup() {
  [ -z "$STAGE" ] || rm -rf -- "$STAGE"
}
trap cleanup EXIT
trap "exit 130" INT
trap "exit 143" TERM
trap "exit 129" HUP

mkdir -p -- "$ROOT"
python3 -c "$PY_CODE" reconcile "$ROOT" </dev/null

STAGE=$(mktemp -d "$ROOT/texture-pack.stage.XXXXXX")
tar -C "$STAGE" -xf -

python3 -c "$PY_CODE" publish "$ROOT" "$STAGE" "$SHA" "$CHECK_SHA" "$KEEP" </dev/null
STAGE=""
du -shL -- "$ROOT/texture-pack"
'
QREMOTE="'${REMOTE_SCRIPT//\'/\'\\\'\'}'"
TAR_RC=0
SSH_RC=0
set +e
tar -cf - -C "$TMPDIR" .radical-stage-expected.json -C "$DIR" -- "${FILES[@]}" |
  ssh "$HOST" "mkdir -p -- '$LOCK_DIR' && exec flock -E 75 -w $LOCK_WAIT '$LOCK_PATH' bash -c $QREMOTE _ '$ROOT' '$SHA' '$CHECK_SHA' '$KEEP' $QPY"
PS=("${PIPESTATUS[@]}")
set -e
TAR_RC=${PS[0]}
SSH_RC=${PS[1]}
if [ "$SSH_RC" -eq 75 ]; then
  echo "$HOST:$LOCK_PATH stayed held (another texture-pack staging)" >&2
  exit 3
fi
if [ "$SSH_RC" -ne 0 ]; then
  exit "$SSH_RC"
fi
if [ "$TAR_RC" -ne 0 ]; then
  echo "tar failed while staging (exit $TAR_RC)" >&2
  exit "$TAR_RC"
fi
