"""A PS Vita console over vitacompanion (Wi-Fi FTP 1337 / commands 1338, or USB CDC serial via `usb:<port|auto>`) and
Radical's console agent (tools/vita-console/agent, title RDCT00001): what a port's staging and run tools need on a
console.

Which console, and its lock. The host is always given; there is no default. Radical's tools drive only the consoles
the local config lists (its `consoles`, docs/local-config.md; tools/local_config.py reads it), each bound to its own
lock file, and refuse any other address, or every address when there is no local config. A console marked
`only_while_held` is a fallback: it is used only while the other console's lock is held. Before every connection a
Console checks the lock receipt that Radical's `tools/vita-console/lock.py run vita-device` (LOCK_TOOL) gives the
command it runs: RADICAL_LOCKS names vita-device, VITA_DEVICE_LOCK (or lock.py's default, vita-port-kit's shared
<LOCALAPPDATA>/vita-port-kit/vita-device.lock) is this host's lock file, that file's `pid` line is
RADICAL_DEVICE_LOCK_PID, and that lock.py process is still alive. The receipt of a vita-port-kit port's lock.py
(RUB_LOCKS and RUB_DEVICE_LOCK_PID) passes the same checks: both write the same lock file. A typo in the host, or a lock
taken for another console, stops the tool before it connects. wrapper_env(host) is the environment to start lock.py
with, so it takes the host's own lock file:

    python -I tools/vita-console/lock.py run vita-device "<you>: <purpose>" --wait 1800 -- <command...>

    python -I tools/vita-console/device.py --host <ip|usb:auto> df [ux0:]
    python -I tools/vita-console/device.py --host <ip|usb:auto> hash <console folder>  # agent's SHA-256 of every file
    python -I tools/vita-console/device.py --host <ip|usb:auto> ls <console folder>
    python -I tools/vita-console/device.py --host <ip|usb:auto> settle                 # run markers and publish intents

As a library (a port's tools load it by path):
    c = device.Console(host)          # checks the host and the lock receipt
    c.df("ux0:") -> (max bytes, free bytes, how)
    c.hash(folder) -> {relative path: (size, sha256)}, plus the folders, from the agent on the console
    c.put(file, path), c.get(path) -> bytes, c.size(path), c.mkdirs(path), c.rename(a, b), c.listing(folder),
    c.remove_tree(folder), c.install(vpk), c.cmd(chain), c.wait_file(path, marker, seconds)
    c.awake(), c.keep_awake(), c.rest()  # panel off while running/resting (screen="off", the default)

The screen. A tool's work shouldn't keep the console's OLED lit (docs/vita-console.md, "The screen"). On vitacompanion
1.13+ (supporting `panel on|off`), awake() ensures the OS display is awake and turns only the OLED/LCD panel off
(`nosleep on; screen on; wait 500ms; panel off`) while apps keep running; keep_awake() sends `nosleep on` during polls
without lighting the panel; rest() keeps the panel off (`nosleep on; panel off`). Console(host, screen="on") sends
`panel on` so the screen lights back up. On older vitacompanion builds without `panel`, awake()/rest() fall back to
`screen on` / `screen off`.

Data a run reads, and publishing it (the module's functions take a Console, or anything with its methods):
- Run markers. A run writes ux0:data/radical-console/runs/<title> before it launches a title (mark_run) and removes
  it only once the title is quit and perf shows no app (end_run). A run cut short (an FTP reset, a killed tool) leaves
  it. settle_runs quits every app and confirms it before the marker goes; a publish settles first, and refuses while
  any app shows as running.
- Publishing a verified folder by renaming (publish). A console has no links, so the folder in place goes aside and
  the new one takes its name: two renames. Before the first, the intent (the destination, the new folder, the name
  the old one goes to, the new version's digest) is written to ux0:data/radical-console/publish/. Every run and every
  staging reconciles intents left there before anything else (reconcile): it looks at what is where and finishes the
  publish (the new folder is still whole) or puts the old folder back. A rename whose FTP reply is lost is reconciled
  the same way at once, over a new connection.
- Pruning (prune): only versions the stager wrote and verified: <dest>.v-<16 hex>[-<6 hex>] folders holding the
  stager's marker (.radical-stager: its owner and the version's digest) and a version record with that digest, and
  that stager's own interrupted uploads (<dest>.v-<16 hex>.tmp-*, with its marker). Anything else is kept and named.
- Every recursive delete (remove_tree) checks the folder is inside ux0:radical-data/ (one level down) or one of
  Radical's own roots under ux0:data/ (DATA_ROOTS, one level below the root), and every name an FTP listing gives
  before it removes anything: a name with a slash, a backslash, a control character, surrounding spaces, or "." or
  "..", stops it.

The agent is installed when the one on the console isn't this build's (its eboot's size and SHA-256 are compared
over FTP: vitacompanion's FTP server can read ux0:app), then launched with a request and left to exit by itself.
vitacompanion's `quit all` ends every app but the shell (whether it ends one suspended in the LiveArea isn't tested);
`quit <title>` ends that one.
"""

import ctypes
import ftplib
import hashlib
import importlib.util
import io
import json
import os
import posixpath
import re
import secrets
import socket
import sys
import time
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
AGENT_VPK = ROOT / "work" / "vita-console" / "radical_console_agent.vpk"  # tools/vita-console/build.sh
AGENT_TITLE = "RDCT00001"
AGENT_DIR = "ux0:data/radical-console"
RUNS = f"{AGENT_DIR}/runs"        # a file per title a run launched and hasn't seen quit
JOURNAL = f"{AGENT_DIR}/publish"  # a file per publish that hasn't finished
LOCK = "vita-device"              # lock.py's name for a console's lock
LOCK_TOOL = HERE / "lock.py"      # Radical's lock (tools/vita-console/lock.py)
# The receipts lock.py run gives its command: Radical's, and a vita-port-kit port's (RUB_ prefix).
RECEIPT_PREFIXES = ("RADICAL", "RUB")
LOCAL_CONFIG = ROOT / "tools" / "local_config.py"  # the consoles and their locks (docs/local-config.md)
DEFAULT_LOCK_FILE = "vita-device.lock"  # what lock.py takes when VITA_DEVICE_LOCK isn't set

OWNER_FILE = ".radical-stager"     # in a version a stager wrote: {"owner", "digest"}
RETIRED_FILE = ".radical-retired"  # in a version put aside: when, so pruning removes the oldest first
# Radical's own roots under ux0:data/ (saves, sandboxed test saves, game runs, engine probes, console agent).
DATA_ROOTS = ("radical", "radical-test", "radical-game", "radical-engine", "radical-console")
AGENT_POLL_RETRIES = 10            # consecutive transient FTP/USB drops allowed while waiting for the agent
# A connection that broke, or a reply that never came: the command may or may not have run.
LOST = (OSError, EOFError, ftplib.error_temp, ftplib.error_reply, ftplib.error_proto)
MISSING = (ftplib.error_perm, FileNotFoundError)


_usb_mod = None


def _usb_transport():
    global _usb_mod
    if _usb_mod is None:
        spec = importlib.util.spec_from_file_location("radical_vita_usb_transport", HERE / "usb_transport.py")
        _usb_mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(_usb_mod)
    return _usb_mod


def is_usb_host(host):
    return isinstance(host, str) and host.lower().startswith("usb:")


def usb_port_name(host):
    port = host[4:].strip()
    return None if port in ("", "auto") else port


def parse_help_commands(text):
    """Parses vitacompanion's `help` output into a frozenset of lowercase command names, or None if unparseable."""
    if not text:
        return None
    cmds = set()
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        word = line.split()[0].lower()
        if word in ("command", "error:") or word.startswith("-"):
            continue
        if re.fullmatch(r"[a-z][a-z0-9_-]*", word):
            cmds.add(word)
    return frozenset(cmds) if cmds else None


def has_perf(c):
    """True when the console's vitacompanion supports `perf` (or capability detection isn't available, e.g. mocks)."""
    fn = getattr(c, "has_cmd", None)
    return fn("perf", default=True) if callable(fn) else True


class Failed(Exception):
    pass


# ---- which console, and its lock ----
def lock_home():
    if os.environ.get("VITA_PORT_KIT_HOME"):
        return Path(os.environ["VITA_PORT_KIT_HOME"])
    local = os.environ.get("LOCALAPPDATA")
    return (Path(local) if local else Path.home() / "AppData" / "Local") / "vita-port-kit"


_lc = None


def _local_config():
    global _lc
    if _lc is None:
        spec = importlib.util.spec_from_file_location("radical_local_config", LOCAL_CONFIG)
        _lc = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(_lc)
    return _lc


def devices():
    """The consoles this PC's tools may drive, from the local config's `consoles`: {host: (lock file, the console it
    is a fallback for, or None)}. Failed when the table is malformed, or two consoles share a lock file."""
    lc = _local_config()
    try:
        table = lc.get("consoles", {})
        if not isinstance(table, dict):
            raise Failed(f"consoles in the local config ({lc.path()}) must be an object (docs/local-config.md)")
        out = {}
        for host, entry in table.items():
            lock = entry.get("lock") if isinstance(entry, dict) else None
            if not lock:
                raise Failed(f"consoles.{host} in the local config ({lc.path()}) names no lock file")
            out[host] = (lc.expand(lock), entry.get("only_while_held"))
    except lc.Missing as e:
        raise Failed(str(e)) from None
    seen = {}
    for host, (lock, other) in out.items():
        key = os.path.normcase(os.path.realpath(lock))
        if key in seen:
            raise Failed(f"consoles {seen[key]} and {host} share the lock file {lock} in the local config: each "
                         "console needs its own")
        seen[key] = host
        if other is not None and (other == host or other not in out):
            raise Failed(f"consoles.{host}.only_while_held names {other!r}, which isn't another console in the "
                         "local config")
    return out


def _entry(host):
    if not host:
        raise Failed("no console host given (there is no default)")
    table = devices()
    if host not in table:
        known = ", ".join(sorted(table)) or "none: there is no local config, or it lists no consoles"
        raise Failed(f"refusing console {host!r}: Radical's tools drive only the consoles the local config lists "
                     f"({known}; docs/local-config.md)")
    return table[host]


def lock_file(host):
    """The lock file of a console Radical's tools may drive, or Failed."""
    return _entry(host)[0]


def _holder(lock, alive=None):
    """Who holds a lock file: None when it is free (no file, or the lock.py its pid line names has ended), the pid of
    that live lock.py, or 0 for a lock with no pid line (`lock.py take`: held, by no process)."""
    try:
        text = lock.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    m = re.search(r"^pid (\d+) (\d+)\s*$", text, re.M)
    if m is None:
        return 0
    return int(m[1]) if (alive or process_start)(int(m[1])) == int(m[2]) else None


def ancestors():
    """The pids of this process's parent, its parent, and so on (a Toolhelp snapshot; empty off Windows)."""
    if os.name != "nt":
        return set()

    class Entry(ctypes.Structure):
        _fields_ = [("dwSize", ctypes.c_uint32), ("cntUsage", ctypes.c_uint32), ("th32ProcessID", ctypes.c_uint32),
                    ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", ctypes.c_uint32),
                    ("cntThreads", ctypes.c_uint32), ("th32ParentProcessID", ctypes.c_uint32),
                    ("pcPriClassBase", ctypes.c_long), ("dwFlags", ctypes.c_uint32),
                    ("szExeFile", ctypes.c_wchar * 260)]

    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.CreateToolhelp32Snapshot.restype = ctypes.c_void_p
    k.CreateToolhelp32Snapshot.argtypes = [ctypes.c_uint32, ctypes.c_uint32]
    k.Process32FirstW.argtypes = k.Process32NextW.argtypes = [ctypes.c_void_p, ctypes.POINTER(Entry)]
    k.CloseHandle.argtypes = [ctypes.c_void_p]
    snap = k.CreateToolhelp32Snapshot(2, 0)  # TH32CS_SNAPPROCESS
    if not snap or snap == ctypes.c_void_p(-1).value:
        raise Failed(f"can't list processes (error {ctypes.get_last_error()}) to check the console's fallback rule")
    parent = {}
    try:
        e = Entry()
        e.dwSize = ctypes.sizeof(Entry)
        ok = k.Process32FirstW(snap, ctypes.byref(e))
        while ok:
            parent[e.th32ProcessID] = e.th32ParentProcessID
            ok = k.Process32NextW(snap, ctypes.byref(e))
    finally:
        k.CloseHandle(snap)
    out, pid = set(), os.getpid()
    while pid in parent and len(out) < 256:
        pid = parent[pid]
        if not pid or pid in out:
            break
        out.add(pid)
    return out


def check_fallback(host, alive=None, mine=None):
    """Admission to a console marked only_while_held: the other console's lock must be held, and by another run, not
    by a lock.py this process runs under (mine: ancestors, for tests). Failed otherwise. Only wrapper_env and Console
    check it, when a run starts: the other console's lock going free during the run doesn't stop the run, which still
    quits its title and clears its marker under its own lock."""
    other = _entry(host)[1]
    if other is None:
        return
    holder = _holder(lock_file(other), alive)
    if holder is None:
        raise Failed(f"{host} is used only while {other}'s lock is held (the local config's only_while_held), and "
                     f"{other} is free: use {other}")
    if holder and holder in (ancestors() if mine is None else mine):
        raise Failed(f"{host} is used only while another run holds {other}'s lock, and this run holds it "
                     f"(lock.py, pid {holder}): use {other}")


def wrapper_env(host, env=None):
    """The environment to start `lock.py run vita-device` (LOCK_TOOL) with for this host: VITA_DEVICE_LOCK names
    the host's own lock file, whatever the caller's environment said."""
    lock = lock_file(host)
    check_fallback(host)  # admission (a fallback console)
    out = dict(os.environ if env is None else env)
    out["VITA_DEVICE_LOCK"] = str(lock)
    return out


def _same(a, b):
    return os.path.normcase(os.path.abspath(a)) == os.path.normcase(os.path.abspath(b))


def process_start(pid):
    """A live process's start time (a Windows FILETIME, as lock.py records it), or None when it has ended."""
    if os.name != "nt":
        raise Failed("the console's lock (tools/vita-console/lock.py) is Windows-only; so is checking its receipt")
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.OpenProcess.restype = ctypes.c_void_p
    k.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
    k.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    k.WaitForSingleObject.restype = ctypes.c_uint32
    k.GetProcessTimes.argtypes = [ctypes.c_void_p] + [ctypes.c_void_p] * 4
    k.CloseHandle.argtypes = [ctypes.c_void_p]
    handle = k.OpenProcess(0x101000, False, pid)  # SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return None
    try:
        if k.WaitForSingleObject(handle, 0) != 258:  # not WAIT_TIMEOUT: it has exited (or can't be waited on)
            return None
        times = [ctypes.c_ulonglong() for _ in range(4)]
        if not k.GetProcessTimes(handle, *(ctypes.byref(t) for t in times)):
            return None
        return times[0].value
    finally:
        k.CloseHandle(handle)


def require_lock(host, env=None, alive=None):
    """Checks that this process runs inside `lock.py run vita-device` holding this host's own lock, and that the lock
    is live: the lock file's pid line is this run's receipt (RADICAL_DEVICE_LOCK_PID, or RUB_DEVICE_LOCK_PID under a
    vita-port-kit port's lock.py) and that lock.py is still running. Returns the lock file; Failed otherwise.
    alive: process_start, for tests."""
    env = os.environ if env is None else env
    want = lock_file(host)
    prefix = next((p for p in RECEIPT_PREFIXES if LOCK in (env.get(f"{p}_LOCKS") or "").split(",")), None)
    if prefix is None:
        raise Failed(f"run this inside `python -I {LOCK_TOOL.relative_to(ROOT).as_posix()} run {LOCK} ...`, started "
                     f"with VITA_DEVICE_LOCK={want} ({host}'s lock; device.wrapper_env gives that environment)")
    held = env.get("VITA_DEVICE_LOCK") or str(lock_home() / DEFAULT_LOCK_FILE)
    if not _same(held, want):
        raise Failed(f"the console lock held here is {held}, not {want}: that lock doesn't cover {host}")
    receipt = (env.get(f"{prefix}_DEVICE_LOCK_PID") or "").split()
    if len(receipt) != 2 or not all(x.isdigit() for x in receipt):
        raise Failed(f"no lock receipt ({prefix}_DEVICE_LOCK_PID): run this inside `lock.py run {LOCK}`")
    try:
        text = want.read_text(encoding="utf-8", errors="replace")
    except OSError:
        raise Failed(f"{want} isn't there: nobody holds {host}'s lock") from None
    m = re.search(r"^pid (\d+) (\d+)\s*$", text, re.M)
    if not m or [m[1], m[2]] != receipt:
        first = (text.strip().splitlines() or ["?"])[0]
        raise Failed(f"{want} is held by another run ({first}), not by the lock.py this runs under")
    if (alive or process_start)(int(m[1])) != int(m[2]):
        raise Failed(f"the lock.py that took {want} has ended: the lock isn't held")
    return want


# ---- console paths and names ----
def plain_name(name):
    """A name an FTP listing may give that is safe to join to a folder and remove: one component, printable."""
    return (bool(name) and name == name.strip() and name not in (".", "..")
            and not re.search(r"[\x00-\x1f\x7f/\\]", name))


def checked_tree(folder):
    """A folder a recursive delete may start at: inside ux0:radical-data/ (at least one level down) or one of Radical's
    own roots under ux0:data/ (DATA_ROOTS, at least one level below the root), made of plain names."""
    dev, _, rest = (folder or "").partition(":")
    parts = rest.split("/")
    if dev == "ux0" and all(plain_name(p) for p in parts):
        if parts[0] == "radical-data" and len(parts) >= 2:
            return folder
        if parts[0] == "data" and len(parts) >= 3 and parts[1] in DATA_ROOTS:
            return folder
    raise Failed(f"refusing to remove {folder!r}: not a folder of Radical's on ux0:")


def remove_tree(c, folder):
    """Removes a console folder and everything in it. Every listed name is checked before anything is removed."""
    checked_tree(folder)
    entries = c.listing(folder)
    if entries is None:
        return
    bad = [n for n, _, _ in entries if not plain_name(n)]
    if bad:
        raise Failed(f"refusing to remove {folder}: its listing has names that aren't plain: {bad[:5]!r}")
    for name, is_dir, _ in entries:
        p = f"{folder}/{name}"
        if is_dir:
            remove_tree(c, p)
        else:
            c.remove(p)
    c.rmdir(folder)


def text_or_none(c, path):
    data = c.get_or_none(path)
    return None if data is None else data.decode("utf-8", "replace").strip()


# ---- what runs ----
def app_status(c):
    """perf's "app:" line: "none", the app it names, or None if perf can't tell (unsupported, no answer, or no such line).
    A game the display's timeout paused, and one still starting, show as "none" too."""
    if not has_perf(c):
        return None
    try:
        out = c.cmd("perf", timeout=3)
    except OSError:
        return None
    m = re.search(r"^app:\s*(.*)$", out, re.M)
    if not m:
        return None
    return m.group(1).strip() or "none"


def quit_all(c, attempts=8):
    """vitacompanion's `quit all` (every app), then perf until it shows no app (when perf is supported). True once
    confirmed."""
    perf_ok = has_perf(c)
    for _ in range(attempts):
        try:
            reply = c.cmd("quit all", timeout=5)
        except OSError:
            time.sleep(2)
            continue
        time.sleep(2)
        if not perf_ok:
            if not (reply or "").lower().startswith("error"):
                return True
            continue
        if app_status(c) == "none":
            return True
    return False


def mark_run(c, title, run_id):
    """Before a run launches title: the marker a publish waits on until the title is seen quit."""
    c.mkdirs(RUNS)
    c.put_bytes(f"{run_id} {time.time():.0f}\n".encode(), f"{RUNS}/{title}")


def end_run(c, title):
    """After a run (however it ended): quit every app, confirm it, and only then remove the title's marker. On a
    broken connection it tries again over new ones. False, with the marker left, when it can't confirm."""
    for attempt in range(3):
        try:
            if quit_all(c):
                c.close()
                c.remove(f"{RUNS}/{title}")
                return True
        except MISSING:
            return True  # no marker
        except LOST:
            c.close()
            time.sleep(3)
    print(f"{title} couldn't be seen to quit on {c.host}: its run marker {RUNS}/{title} stays, and publishing data "
          "there is refused until a run or a staging settles it", flush=True)
    return False


def settle_runs(c):
    """Run markers left by runs cut short: every app is quit and that confirmed before they go; Failed if it can't be."""
    markers = [n for n, is_dir, _ in c.listing(RUNS) or [] if not is_dir and plain_name(n)]
    if not markers:
        return
    print(f"run markers left on {c.host}: {', '.join(markers)}; quitting every app first", flush=True)
    if not quit_all(c):
        raise Failed(f"{c.host}: apps from earlier runs ({', '.join(markers)}) couldn't be seen to quit")
    for n in markers:
        c.remove(f"{RUNS}/{n}")


def require_idle(c):
    """Before data a run reads changes: earlier runs settled, no app running (perf), and then every app quit, since
    perf shows a paused or starting app as none. Failed otherwise. On stock vitacompanion without `perf`, settles runs
    and issues `quit all` with a warning."""
    settle_runs(c)
    c.awake()
    time.sleep(2)
    if not has_perf(c):
        print(f"warning: {c.host} vitacompanion has no `perf` command; sending `quit all` before publish", flush=True)
        if not quit_all(c):
            raise Failed(f"{c.host}: `quit all` failed; nothing published")
        return
    status = app_status(c)
    if status is None:
        raise Failed(f"can't tell whether an app runs on {c.host} (perf didn't answer): nothing published")
    if status != "none":
        raise Failed(f"{status} is running on {c.host}: publishing would change data under it; nothing published "
                     "(quit it, or let its run end)")
    if not quit_all(c):
        raise Failed(f"{c.host}: couldn't confirm that no app runs; nothing published")


# ---- publishing by renaming ----
def owner_marker(owner, digest):
    return (json.dumps({"owner": owner, "digest": digest}) + "\n").encode()


def read_owner(c, folder):
    try:
        m = json.loads(text_or_none(c, f"{folder}/{OWNER_FILE}") or "null")
    except ValueError:
        return None
    return m if isinstance(m, dict) and isinstance(m.get("owner"), str) and isinstance(m.get("digest"), str) else None


TEMP_INTENT = re.compile(r".+\.json\.tmp-[0-9a-f]+")


def intent_path(dest):
    return f"{JOURNAL}/{re.sub(r'[^A-Za-z0-9_.-]', '_', dest)}.json"


def _version_name(dest, old):
    return f"{dest}.v-{old[:16]}" if re.fullmatch(r"[0-9a-f]{64}", old or "") else f"{dest}.v-old-{secrets.token_hex(4)}"


def publish(c, dest, tmp, digest, record, owner, keep):
    """Puts the verified folder tmp (its version record holds digest) at dest: the folder there goes aside as
    <dest>.v-<its digest>, tmp takes the name. The intent is journalled first, and any lost reply reconciled; then
    versions beyond keep (the new one included) that this owner wrote go. Refused while an app runs."""
    for p in (dest, tmp):
        checked_tree(p)
    require_idle(c)
    reconcile(c)
    if text_or_none(c, f"{tmp}/{record}") != digest:
        raise Failed(f"{tmp} has no version record of {digest[:16]}: not verified, not published")
    c.put_bytes(owner_marker(owner, digest), f"{tmp}/{OWNER_FILE}")
    aside = None
    if c.exists(dest):
        first = aside = _version_name(dest, text_or_none(c, f"{dest}/{record}"))
        while c.exists(aside):
            aside = f"{first}-{secrets.token_hex(3)}"
    intent = {"dest": dest, "tmp": tmp, "aside": aside, "digest": digest, "record": record}
    c.mkdirs(JOURNAL)
    final_intent = intent_path(dest)
    tmp_intent = f"{final_intent}.tmp-{secrets.token_hex(4)}"
    c.put_bytes((json.dumps(intent) + "\n").encode(), tmp_intent)
    c.rename(tmp_intent, final_intent)
    try:
        if aside:
            c.rename(dest, aside)
            print(f"  {dest} -> {aside}", flush=True)
        c.rename(tmp, dest)
        print(f"  {tmp} -> {dest}", flush=True)
    except LOST as e:
        print(f"  a rename's reply was lost ({e!r}); reconnecting to see which landed", flush=True)
        c.close()
    how = settle_intent(c, intent)
    if how != "published":
        raise Failed(f"publishing {dest} was {how}")
    if aside and c.exists(aside):
        c.put_bytes(f"{time.time():.3f}\n".encode(), f"{aside}/{RETIRED_FILE}")
    prune(c, dest, keep, owner, record)


def settle_intent(c, intent):
    """Finishes or undoes one journalled publish from what is on the console, then drops the intent: "published"
    (the new version is at dest), "rolled back" (the old one is), or Failed when neither can be put there."""
    dest, tmp, aside, digest, record = (intent.get(k) for k in ("dest", "tmp", "aside", "digest", "record"))
    for p in (dest, tmp) + ((aside,) if aside else ()):
        checked_tree(p)
    if not re.fullmatch(r"[0-9a-f]{64}", digest or "") or not plain_name(record or ""):
        raise Failed(f"a publish intent for {dest} isn't one this tool wrote: {intent!r}")
    at_dest = c.exists(dest)
    if at_dest and text_or_none(c, f"{dest}/{record}") == digest:
        how = "published"
    elif c.exists(tmp) and text_or_none(c, f"{tmp}/{record}") == digest:
        # The new version is whole: finish the publish.
        if at_dest:
            if not aside or c.exists(aside):
                aside = _version_name(dest, text_or_none(c, f"{dest}/{record}")) + "-" + secrets.token_hex(3)
            c.rename(dest, aside)
            print(f"  {dest} -> {aside} (finishing an earlier publish)", flush=True)
        c.rename(tmp, dest)
        print(f"  {tmp} -> {dest} (finishing an earlier publish)", flush=True)
        how = "published"
    elif not at_dest and aside and c.exists(aside):
        c.rename(aside, dest)
        print(f"  {aside} -> {dest} (the new version is gone: the old one is put back)", flush=True)
        how = "rolled back"
    elif at_dest:
        how = "rolled back"  # nothing had moved, and the new version is gone
    else:
        raise Failed(f"{dest}: an earlier publish left nothing to put there ({tmp} and {aside} are gone); stage it again")
    try:
        c.remove(intent_path(dest))
    except MISSING:
        pass
    return how


def reconcile(c):
    """Every publish intent left on the console is settled (settle_intent). Run under the lock, before a run or a
    staging reads or writes anything. Temporary partial intent uploads (*.json.tmp-*) are removed and never acted on."""
    for name, is_dir, _ in c.listing(JOURNAL) or []:
        if is_dir or not plain_name(name):
            continue
        if TEMP_INTENT.fullmatch(name):
            try:
                c.remove(f"{JOURNAL}/{name}")
            except MISSING:
                pass
            continue
        if not name.endswith(".json"):
            continue
        try:
            intent = json.loads(text_or_none(c, f"{JOURNAL}/{name}") or "")
        except ValueError:
            raise Failed(f"{JOURNAL}/{name}: not a publish intent this tool wrote") from None
        if not isinstance(intent, dict) or intent_path(intent.get("dest") or "") != f"{JOURNAL}/{name}":
            raise Failed(f"{JOURNAL}/{name}: not a publish intent this tool wrote")
        print(f"{c.host}: a publish of {intent['dest']} didn't finish; settling it", flush=True)
        print(f"  {settle_intent(c, intent)}", flush=True)


def prune(c, dest, keep, owner, record, current_tmp=None):
    """Removes all but the newest keep versions of dest (the one in place counts) among those this owner wrote and
    verified, and this owner's other interrupted uploads. Anything else beside dest is kept, and said so."""
    parent, base = posixpath.split(dest)
    version = re.compile(re.escape(base) + r"\.v-([0-9a-f]{16})(-[0-9a-f]{6})?")
    upload = re.compile(re.escape(base) + r"\.v-([0-9a-f]{16})\.tmp-[A-Za-z0-9-]+")
    versions = []
    for name, is_dir, _ in c.listing(parent) or []:
        if not is_dir or not name.startswith(base + ".v-"):
            continue
        p = f"{parent}/{name}"
        if not plain_name(name):
            print(f"  kept {parent}/{name!r}: not a plain name", flush=True)
            continue
        mine = read_owner(c, p)
        if upload.fullmatch(name):
            if p != current_tmp and mine and mine["owner"] == owner:
                remove_tree(c, p)
                print(f"  removed {p} (an interrupted upload)", flush=True)
            continue
        m = version.fullmatch(name)
        valid = (m and mine and mine["owner"] == owner and mine["digest"].startswith(m.group(1))
                 and text_or_none(c, f"{p}/{record}") == mine["digest"])
        if not valid:
            print(f"  kept {p}: not a version this stager wrote and verified", flush=True)
            continue
        try:
            when = float(text_or_none(c, f"{p}/{RETIRED_FILE}") or 0)
        except ValueError:
            when = 0.0
        versions.append((when, name))
    for _, name in sorted(versions, reverse=True)[max(keep - 1, 0):]:
        remove_tree(c, f"{parent}/{name}")
        print(f"  removed {parent}/{name}", flush=True)


# vitacompanion commands no tool sends. Automated runs take deterministic back-buffer screenshots from the game itself
# (RADICAL_RENDER_SHOT); older vitacompanion builds' BMP `screenshot` OOM'd and crashed consoles running a game
# (2026-12-10), so tools keep blocking `screenshot` over port 1338 even on 1.13+ native SceShell captures.
REFUSED_COMMANDS = ("screenshot",)


def refuse_shell_screenshot(chain):
    """Failed if a vitacompanion command chain holds a refused command (REFUSED_COMMANDS)."""
    for part in chain.split(";"):
        words = part.split()
        if words and words[0].lower() in REFUSED_COMMANDS:
            raise Failed(f"vitacompanion's {words[0]!r} isn't sent: it crashed consoles running a game; use the game's "
                         "RADICAL_RENDER_SHOT for screenshots (docs/vita-console.md, \"The screen\")")


INSTALL_PROGRESS_BYTES = 64 << 20


def install_answer_seconds(size):
    """How long install() waits for the installer's answer after the last byte: 30 minutes, plus a second per MiB
    (promoting a VPK that carries its game data takes minutes after the transfer)."""
    return 1800 + size // (1 << 20)


class Console:
    def __init__(self, host, agent_vpk=AGENT_VPK, env=None, alive=None, mine=None, screen="off"):
        if screen not in ("on", "off"):
            raise ValueError(f"screen {screen!r}: on or off")
        self._env, self._alive = env, alive
        self.screen = screen
        self.lock = require_lock(host, env, alive)
        check_fallback(host, alive, mine)  # admission only: every later step checks this console's own lock
        self.host = host
        self.is_usb = is_usb_host(host)
        self.agent_vpk = Path(agent_vpk)
        self._ftp = None
        self._usb = None
        self._cmds = None
        self._agent_ok = False

    def _drop_ftp(self):
        if self._ftp is not None:
            try:
                self._ftp.close()
            except Exception:
                pass
            self._ftp = None
        if self._usb is not None:
            try:
                self._usb.close()
            except Exception:
                pass
            self._usb = None

    def usb(self):
        self.check_lock()
        if self._usb is None:
            self._usb = _usb_transport().Vita(usb_port_name(self.host))
        return self._usb

    def check_lock(self):
        """The lock receipt, again: before every command or FTP/USB operation."""
        try:
            require_lock(self.host, self._env, self._alive)
        except Failed:
            self._drop_ftp()
            raise

    # ---- vitacompanion's command server ----
    def cmd(self, chain, timeout=10):
        refuse_shell_screenshot(chain)
        self.check_lock()
        if getattr(self, "is_usb", False):
            return self.usb().command(chain, timeout=max(timeout, 20)).strip()
        with socket.create_connection((self.host, 1338), timeout=10) as s:
            s.sendall((chain + "\n").encode())
            s.settimeout(timeout)
            out = b""
            try:
                while chunk := s.recv(4096):
                    out += chunk
            except (TimeoutError, socket.timeout):
                pass
        return out.decode(errors="replace").strip()

    def capabilities(self):
        """Probes vitacompanion's `help` once and returns the frozenset of supported commands, or None if unavailable."""
        cmds = getattr(self, "_cmds", None)
        if cmds is not None:
            return cmds
        try:
            out = self.cmd("help", timeout=3)
        except (OSError, Failed):
            return None
        parsed = parse_help_commands(out)
        if parsed is not None:
            self._cmds = parsed
        return parsed

    def has_cmd(self, name, default=True):
        """Whether vitacompanion advertises command `name` in `help` (falls back to `default` if `help` is unavailable)."""
        cmds = self.capabilities()
        return default if cmds is None else (name.lower() in cmds)

    def awake(self):
        """Wakes the console so apps aren't paused by ScePower display-off. With screen="off" and vitacompanion's
        `panel` command, turns only the OLED/LCD panel off while the app runs; with screen="on", turns the panel on."""
        try:
            if self.has_cmd("panel"):
                if self.screen == "off":
                    self.cmd("nosleep on; screen on; wait 500ms; panel off", timeout=5)
                else:
                    self.cmd("nosleep on; screen on; panel on", timeout=3)
            else:
                self.cmd("nosleep on; screen on", timeout=2)
        except OSError:
            pass

    def keep_awake(self):
        """Keeps the console from sleeping during polling loops without flashing the OLED back on (`screen on`)."""
        try:
            if self.screen == "off" and self.has_cmd("panel"):
                self.cmd("nosleep on", timeout=2)
            else:
                self.cmd("nosleep on; screen on", timeout=2)
        except OSError:
            pass

    def rest(self):
        """Leaves the OLED/LCD panel dark (screen="off") once nothing of ours runs: uses `panel off` when supported
        (keeping the console awake/unlocked without flashing on the next run) or falls back to `screen off`. Best
        effort: called from cleanup paths, it never raises."""
        if self.screen != "off":
            return
        try:
            if self.has_cmd("panel"):
                self.cmd("nosleep on; panel off", timeout=2)
            else:
                self.cmd("nosleep on; screen off", timeout=2)
        except (OSError, Failed):
            pass

    def _install_via_ftp(self, vpk, size):
        """Uploads a VPK via FTP/USB to ux0:data/radical-console/ and installs it from storage.
        Used for USB hosts (streaming `install -` is TCP-only) or when streamed `install -` hits OOM on large VPKs."""
        self.mkdirs(AGENT_DIR)
        remote = f"{AGENT_DIR}/install-{secrets.token_hex(4)}.vpk"
        t0 = time.monotonic()
        via = "USB" if self.is_usb else "FTP"
        print(f"install: uploading {size / 2**20:.1f} MiB via {via} to {remote}", flush=True)
        try:
            self.put(vpk, remote, blocksize=1 << 20)
            wait = install_answer_seconds(size)
            print(f"install: uploaded in {time.monotonic() - t0:.1f} s; promoting {remote}", flush=True)
            reply = self.cmd(f"install {remote}", timeout=wait)
        finally:
            try:
                self.remove(remote)
            except Exception as exc:
                print(f"install: warning: failed to remove staged {remote}: {exc}", flush=True)
        if not reply.startswith("Installed"):
            raise Failed(f"installing {vpk} (via {remote}): {reply or 'no answer'}")
        return reply

    def _install_via_promote(self, vpk, size):
        """Fallback for stock vitacompanion builds that have `promote <dir>` but not `install`: unpacks the VPK locally,
        uploads the files to ux0:data/radical-console/pkg-<hex>/, and calls `promote`."""
        self.mkdirs(AGENT_DIR)
        pkg_dir = f"{AGENT_DIR}/pkg-{secrets.token_hex(4)}"
        self.mkdirs(pkg_dir)
        made_dirs = {pkg_dir}
        t0 = time.monotonic()
        print(f"install: `install` unavailable on {self.host}; uploading unpacked VPK to {pkg_dir} for `promote`",
              flush=True)
        try:
            with zipfile.ZipFile(vpk) as zf:
                for info in zf.infolist():
                    rel = info.filename.replace("\\", "/").lstrip("/")
                    if not rel or rel.endswith("/"):
                        continue
                    parts = rel.split("/")
                    if any(not plain_name(p) for p in parts):
                        raise Failed(f"installing {vpk}: unsafe entry name {info.filename!r}")
                    parent = f"{pkg_dir}/{'/'.join(parts[:-1])}" if len(parts) > 1 else pkg_dir
                    if parent not in made_dirs:
                        self.mkdirs(parent)
                        made_dirs.add(parent)
                    self.put_bytes(zf.read(info), f"{pkg_dir}/{rel}")
            wait = install_answer_seconds(size)
            print(f"install: uploaded unpacked VPK in {time.monotonic() - t0:.1f} s; promoting {pkg_dir}", flush=True)
            reply = self.cmd(f"promote {pkg_dir}", timeout=wait)
        finally:
            try:
                self.remove_tree(pkg_dir)
            except Exception as exc:
                print(f"install: warning: failed to remove staged {pkg_dir}: {exc}", flush=True)
        if not reply.startswith("Promoted"):
            raise Failed(f"promoting {vpk} (via {pkg_dir}): {reply or 'no answer'}")
        return reply

    def install(self, vpk):
        """Installs a VPK: streams over TCP (`install - <size>`) when supported (falling back to upload + `install` on
        OOM or USB hosts), or unpacks + uploads + calls stock `promote` when `install` is unavailable."""
        self.check_lock()
        size = os.path.getsize(vpk)
        cached = getattr(self, "_cmds", None)
        if cached is not None and "install" not in cached:
            if "promote" in cached:
                return self._install_via_promote(vpk, size)
            raise Failed(f"installing {vpk}: {self.host} vitacompanion supports neither `install` nor `promote`")
        if getattr(self, "is_usb", False):
            if not self.has_cmd("install"):
                if self.has_cmd("promote"):
                    return self._install_via_promote(vpk, size)
                raise Failed(f"installing {vpk}: {self.host} vitacompanion supports neither `install` nor `promote`")
            return self._install_via_ftp(vpk, size)
        with socket.create_connection((self.host, 1338), timeout=30) as s, open(vpk, "rb") as f:
            s.sendall(f"install - {size}\n".encode())
            s.settimeout(300)  # the console stops reading while it writes out a large file
            sent, shown, t0 = 0, 0, time.monotonic()
            send_err = None
            try:
                while chunk := f.read(1 << 20):
                    s.sendall(chunk)
                    sent += len(chunk)
                    if size >= INSTALL_PROGRESS_BYTES and (sent - shown >= INSTALL_PROGRESS_BYTES or sent == size):
                        shown = sent
                        secs = max(time.monotonic() - t0, 0.001)
                        print(f"install: sent {sent >> 20} of {size >> 20} MiB ({sent / 2**20 / secs:.1f} MiB/s)",
                              flush=True)
            except OSError as exc:
                send_err = exc
            wait = install_answer_seconds(size)
            if size >= INSTALL_PROGRESS_BYTES and sent == size:
                print(f"install: all sent in {time.monotonic() - t0:.0f} s; waiting up to {wait} s for the console "
                      "to finish", flush=True)
            s.settimeout(wait)
            reply = b""
            try:
                while not reply.endswith(b"\n") and (chunk := s.recv(4096)):
                    reply += chunk
            except OSError:
                if not reply and send_err is not None:
                    raise Failed(f"installing {vpk}: connection dropped after {sent} of {size} bytes ({send_err})")
        reply = reply.decode(errors="replace").strip()
        if "unknown command" in reply.lower() and self.has_cmd("promote"):
            return self._install_via_promote(vpk, size)
        if "out of memory" in reply.lower():
            return self._install_via_ftp(vpk, size)
        if not reply.startswith("Installed"):
            raise Failed(f"installing {vpk}: {reply or 'no answer'}")
        return reply

    # ---- FTP ----
    def ftp(self):
        self.check_lock()
        if self._ftp is not None:
            try:
                self._ftp.voidcmd("NOOP")
                return self._ftp
            except ftplib.all_errors:
                self._drop_ftp()
        c = ftplib.FTP()
        c.connect(self.host, 1337, timeout=60)
        c.login()
        self._ftp = c
        return c

    def close(self):
        if self._usb is not None:
            try:
                self._usb.close()
            except Exception:
                pass
            self._usb = None
        if self._ftp is not None:
            try:
                require_lock(self.host, self._env, self._alive)
            except Failed:
                self._drop_ftp()
                return
            try:
                self._ftp.quit()
            except ftplib.all_errors + (EOFError,):  # all_errors is a tuple: nested in another, it raises TypeError
                self._drop_ftp()
            else:
                self._ftp = None

    def get(self, path):
        if self.is_usb:
            return self.usb().get_bytes(path)
        buf = io.BytesIO()
        self.ftp().retrbinary(f"RETR {path}", buf.write)
        return buf.getvalue()

    def get_or_none(self, path):
        try:
            return self.get(path)
        except MISSING:
            return None

    def put(self, src, path, blocksize=1 << 18):
        if self.is_usb:
            self.usb().put_file(src, path)
            return
        with open(src, "rb") as f:
            self.ftp().storbinary(f"STOR {path}", f, blocksize=blocksize)

    def put_bytes(self, data, path):
        if self.is_usb:
            self.usb().put_bytes(data, path)
            return
        self.ftp().storbinary(f"STOR {path}", io.BytesIO(data))

    def size(self, path):
        """The file's size, or None if there is no such file."""
        if self.is_usb:
            st = self.usb().stat(path)
            return None if st is None or st[0] else st[1]
        try:
            self.ftp().voidcmd("TYPE I")
            return self.ftp().size(path)
        except ftplib.error_perm:
            return None

    def listing(self, folder):
        """[(name, is_folder, size)] of a folder, or None if it isn't one. FTPVita's LIST is ls -l style."""
        if self.is_usb:
            return self.usb().listing(folder)
        lines = []
        try:
            self.ftp().retrlines(f"LIST {folder}", lines.append)
        except ftplib.error_perm:
            return None
        out = []
        for line in lines:
            parts = line.split(None, 8)
            if len(parts) < 9 or parts[8] in (".", ".."):
                continue
            out.append((parts[8], parts[0].startswith("d"), int(parts[4])))
        return out

    def exists(self, path):
        if self.is_usb:
            return self.usb().stat(path) is not None
        parent, name = posixpath.split(path)
        entries = self.listing(parent)
        want = name.lower()  # ux0: is exFAT and case-insensitive
        return entries is not None and any(n.lower() == want for n, _, _ in entries)

    def mkdirs(self, path):
        dev, _, rest = path.partition(":")
        cur = dev + ":"
        for part in [p for p in rest.split("/") if p]:
            cur = f"{cur}/{part}" if not cur.endswith(":") else f"{cur}{part}"
            if self.is_usb:
                self.usb().mkdir(cur)
                continue
            try:
                self.ftp().mkd(cur)
            except ftplib.error_perm:
                pass

    def rename(self, a, b):
        if self.is_usb:
            self.usb().rename(a, b)
            return
        self.ftp().rename(a, b)

    def remove(self, path):
        if self.is_usb:
            self.usb().delete(path)
            return
        self.ftp().delete(path)

    def rmdir(self, path):
        if self.is_usb:
            self.usb().delete(path)
            return
        self.ftp().rmd(path)

    def remove_tree(self, folder):
        remove_tree(self, folder)

    def wait_file(self, path, marker, seconds, poll=3):
        """Polls a file until it holds marker (keeping the console awake). Returns its bytes, or None at the timeout."""
        start = time.time()
        data = None
        while time.time() - start < seconds:
            self.keep_awake()
            try:
                data = self.get(path)
            except MISSING:
                pass
            except LOST:
                self.close()
            if data is not None and marker.encode() in data:
                return data
            time.sleep(poll)
        return None

    # ---- the agent ----
    def ensure_agent(self):
        if self._agent_ok:
            return
        if not self.agent_vpk.is_file():
            raise Failed(f"no {self.agent_vpk}: build it with bash tools/vita-console/build.sh")
        eboot = zipfile.ZipFile(self.agent_vpk).read("eboot.bin")
        have = self.get_or_none(f"ux0:app/{AGENT_TITLE}/eboot.bin")
        if have is None or hashlib.sha256(have).digest() != hashlib.sha256(eboot).digest():
            print(f"installing the console agent ({AGENT_TITLE}) on {self.host}", flush=True)
            self.cmd(f"quit {AGENT_TITLE}", timeout=3)
            self.install(str(self.agent_vpk))
        self._agent_ok = True

    def agent(self, lines, seconds=600, progress=None):
        """Runs the agent with a request ([command lines]) and returns its answer's lines, or raises Failed. The agent
        writes error.txt when it can't write its answer (or its progress), and that is raised at once."""
        self.ensure_agent()
        token = secrets.token_hex(8)
        self.mkdirs(AGENT_DIR)
        for name in ("result.txt", "progress.txt", "error.txt"):
            try:
                self.remove(f"{AGENT_DIR}/{name}")
            except MISSING:
                pass
        self.put_bytes(("\n".join([f"id {token}"] + list(lines)) + "\n").encode(), f"{AGENT_DIR}/request.txt")
        self.cmd(f"quit {AGENT_TITLE}", timeout=3)
        self.awake()
        time.sleep(1)
        reply = self.cmd(f"launch {AGENT_TITLE}", timeout=5)
        try:
            return self._agent_answer(token, reply, seconds, progress)
        finally:
            self.rest()

    def _agent_answer(self, token, reply, seconds, progress):
        start = time.time()
        last = None
        lost = 0
        while time.time() - start < seconds:
            self.keep_awake()
            try:
                data = self.get_or_none(f"{AGENT_DIR}/result.txt")
                if data is not None:
                    text = data.decode("utf-8", "replace")
                    out = text.splitlines()
                    if out and out[0] == f"id {token}" and out[-1] == f"DONE {token}":
                        return out
                    raise Failed(f"the agent's answer isn't this request's (or is cut short): {text[:200]!r}")
                err = self.get_or_none(f"{AGENT_DIR}/error.txt")
                if err is not None and f"id {token}".encode() in err:
                    raise Failed(f"the agent couldn't write on the console: {err.decode('utf-8', 'replace').strip()[:300]}")
                p = self.get_or_none(f"{AGENT_DIR}/progress.txt") if progress else None
                lost = 0
            except LOST as e:
                lost += 1
                self.close()
                if lost >= AGENT_POLL_RETRIES:
                    raise Failed(f"FTP to {self.host} failed {lost} times in a row while waiting for the agent ({e!r})")
                time.sleep(3)
                continue
            if progress and p and p != last:
                last = p
                progress(int(p.strip() or 0))
            time.sleep(3)
        raise Failed(f"no answer from the agent in {seconds} s (launch: {reply!r})")

    def df(self, device="ux0:"):
        for line in self.agent([f"df {device}"], seconds=120):
            parts = line.split()
            if parts[:2] == ["df", device]:
                if parts[2] == "error":
                    raise Failed(f"the console can't say how much is free on {device}: {line}")
                return int(parts[3]), int(parts[5]), parts[7]
        raise Failed(f"no df line for {device} in the agent's answer")

    def hash(self, folder, seconds=None, progress=None):
        """{relative path: (size, sha256)} and [relative folders] for every file under folder, hashed on the console,
        and the seconds the hashing took there."""
        lines = self.agent([f"hash {folder}"], seconds=seconds or 3600, progress=progress)
        files, dirs, secs = {}, [], None
        for line in lines:
            if line.startswith("hash "):
                parts = line.split()
                if parts[2] == "error":
                    raise Failed(f"hashing {folder} on the console failed: {line}")
                secs = float(parts[-1])
            elif line.startswith("file "):
                name, size, digest = line[5:].split("\t")
                files[name] = (int(size), digest)
            elif line.startswith("dir "):
                dirs.append(line[4:])
            elif line.startswith("error progress "):
                print(f"warning: the agent couldn't write its progress on the console: {line[15:]}", flush=True)
            elif line.startswith("error "):
                raise Failed(f"the agent: {line}")
        if secs is None:
            raise Failed(f"no hash line for {folder} in the agent's answer")
        return files, dirs, secs


def main(argv):
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--host", required=True)
    ap.add_argument("what", choices=("df", "hash", "ls", "settle"))
    ap.add_argument("path", nargs="?", default="ux0:")
    a = ap.parse_args(argv)
    try:
        c = Console(a.host)
        if a.what == "df":
            mx, free, how = c.df(a.path)
            print(f"{a.path} {free / 2**30:.2f} GiB free of {mx / 2**30:.2f} GiB ({how})")
        elif a.what == "ls":
            for name, is_dir, size in c.listing(a.path) or []:
                print(f"{'d' if is_dir else '-'} {size:>12} {name}")
        elif a.what == "settle":
            settle_runs(c)
            reconcile(c)
            print(f"{a.host}: no run markers or publish intents left")
        else:
            files, dirs, secs = c.hash(a.path, progress=lambda b: print(f"  {b / 2**20:.0f} MiB", flush=True))
            for name in sorted(files):
                print(f"{files[name][1]}  {files[name][0]:>12}  {name}")
            total = sum(s for s, _ in files.values())
            print(f"{len(files)} files, {total / 2**20:.1f} MiB in {secs:.1f} s on the console "
                  f"({total / 2**20 / max(secs, 0.001):.1f} MiB/s)")
        c.close()
    except Failed as e:
        sys.exit(str(e))


if __name__ == "__main__":
    main(sys.argv[1:])
