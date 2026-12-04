"""Radical's own lock for the Vita hardware that several sessions on one PC share: the PS Vita console (vita-device)
and the Vita host's Vita3K instances (vita3k-<n>). Windows only, standard library only.

    python -I tools/vita-console/lock.py run <name> "<holder: purpose>" [--wait SECONDS] -- <command...>
    python -I tools/vita-console/lock.py take <name> "<holder: purpose>" [--wait SECONDS]
    python -I tools/vita-console/lock.py release <name> "<holder>"
    python -I tools/vita-console/lock.py wait <name> [--wait SECONDS]
    python -I tools/vita-console/lock.py status

<name> is vita-device or vita3k-<n>. The lock files have the layout and format the vita-port-kit ports' lock.py
uses, so Radical and those ports exclude each other:
- vita-device: VITA_DEVICE_LOCK, else <kit_home>/vita-device.lock where <kit_home> is VITA_PORT_KIT_HOME or
  %LOCALAPPDATA%/vita-port-kit (vita-port-kit's shared console lock). tools/vita-console/device.py's wrapper_env sets
  VITA_DEVICE_LOCK to the lock file the local config binds the console to (docs/local-config.md).
- vita3k-<n>: <dir>/vita3k-<n>.lock, where <dir> is RADICAL_VITA3K_LOCKS, else the local config's vita3k_locks: the
  folder every session running instances on the Vita host takes them in. With neither, vita3k-<n> is refused.

The protocol (written for Radical from the lock files' format; no code is taken from the other ports' tools):
- A lock file's first line is "<holder: purpose> HH:MM". A lock taken by `run` has a second line, "pid <pid> <start>":
  this lock.py's process and its start time (a Windows FILETIME). A lock whose process has ended, or whose pid now
  names a process that started at another time, is stale and the next taker removes it. A lock with no pid line
  (`take`) is never stale. A holder that is a person ("user..." at the start, any case, or "USER" anywhere) on
  vita-device is never removed as stale.
- Taking publishes the whole file at once (a rename that fails when the lock exists). Removing goes through the handle
  the file was read and judged with, so a lock another job took in between is never the one deleted.
- Takers that wait queue in arrival order: each registers a ticket, <lock>.queue/<monotonic ns, 20 digits>-<pid>-
  <start>-0-<name>.wait, under a byte lock on <lock>.queue/admission, and takes the lock only when no earlier live
  ticket for the same name is ahead of it.
- `run` takes the lock, runs the command, and releases the lock however the command ends. It exits with the command's
  code, 130 after Ctrl+C (the command gets Ctrl+C too and ends in its own time), or 75 when the lock stayed held for
  --wait seconds (the default, 0, fails at once). The command runs in a Windows job that ends with this lock.py, so a
  killed lock.py doesn't leave the command running unsupervised, and its lock then counts as free. The command sees
  RADICAL_LOCK (this run's lock), RADICAL_LOCKS (every run it is inside) and, for vita-device, RADICAL_DEVICE_LOCK_PID
  ("<pid> <start>", the lock file's pid line), which device.py checks before it talks to a console.
"""

import argparse
import ctypes
import importlib.util
import math
import os
import re
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path

DEVICE = "vita-device"
INSTANCE = re.compile(r"vita3k-[0-9]+")
NOT_TAKEN = 75      # take, run and wait: the lock stayed held (EX_TEMPFAIL), as the other ports' lock.py
INTERRUPTED = 130   # run: after Ctrl+C
POLL_SECONDS = 5
PID_LINE = re.compile(r"^pid (\d+) (\d+)$", re.M)
ENV_PREFIX = "RADICAL"
GONE, UNKNOWN = "gone", "unknown"  # process_start's answers besides a start time


class Refused(Exception):
    pass


# ---- where the locks are ----
def kit_home(env=None):
    env = os.environ if env is None else env
    if env.get("VITA_PORT_KIT_HOME"):
        return Path(env["VITA_PORT_KIT_HOME"])
    local = env.get("LOCALAPPDATA")
    return (Path(local) if local else Path.home() / "AppData" / "Local") / "vita-port-kit"


def vita3k_dir(env=None):
    """The folder of the vita3k-<n> locks: RADICAL_VITA3K_LOCKS, else the local config's vita3k_locks; Refused
    when neither is set."""
    env = os.environ if env is None else env
    if env.get("RADICAL_VITA3K_LOCKS"):
        return Path(env["RADICAL_VITA3K_LOCKS"])
    lc = _local_config()
    try:
        folder = lc.get("vita3k_locks", env=env)
        if not folder:
            raise lc.Missing(f"vita3k_locks isn't set in the local config ({lc.path(env)}) and RADICAL_VITA3K_LOCKS "
                             "isn't either: every session on the Vita host must take vita3k-<n> in the same folder "
                             "(docs/local-config.md)")
        return lc.expand(folder, env)
    except lc.Missing as e:
        raise Refused(str(e)) from None


_lc = None


def _local_config():
    global _lc
    if _lc is None:
        spec = importlib.util.spec_from_file_location("radical_local_config",
                                                      Path(__file__).resolve().parents[1] / "local_config.py")
        _lc = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(_lc)
    return _lc


def path(name, env=None):
    env = os.environ if env is None else env
    if name == DEVICE:
        return Path(env.get("VITA_DEVICE_LOCK") or kit_home(env) / "vita-device.lock")
    if INSTANCE.fullmatch(name or ""):
        return vita3k_dir(env) / f"{name}.lock"
    raise Refused(f"unknown lock {name!r}: {DEVICE} or vita3k-<n>")


def queue_dir(name):
    lock = path(name)
    return lock.with_name(lock.name + ".queue")


# ---- reading a lock ----
def text_of(name):
    """The lock file's text, or None when there is none (or it is being deleted)."""
    try:
        return path(name).read_text(encoding="utf-8", errors="replace")
    except (FileNotFoundError, PermissionError):
        return None


def first_line(text):
    lines = (text or "").strip().splitlines()
    return lines[0] if lines else None


def pid_line(text):
    m = PID_LINE.search(text or "")
    return (int(m[1]), int(m[2])) if m else None


def owner(text):
    """The name before the purpose: "me" in "me: purpose" or in a lock's "me: purpose 16:09"."""
    return re.sub(r" \d{1,2}:\d\d$", "", (text or "").strip()).split(":")[0].strip()


def person(text):
    """Whether a lock's text names a person at the console: "user" at the start (any case), or "USER" anywhere."""
    held = first_line(text) or ""
    return re.match(r"user\b", held, re.I) is not None or "USER" in held


# ---- processes (Win32) ----
def _k32():
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    vp, u32 = ctypes.c_void_p, ctypes.c_uint32
    k.OpenProcess.restype = vp
    k.OpenProcess.argtypes = [u32, ctypes.c_int, u32]
    k.GetExitCodeProcess.argtypes = [vp, vp]
    k.GetProcessTimes.argtypes = [vp, vp, vp, vp, vp]
    k.CloseHandle.argtypes = [vp]
    k.CreateFileW.restype = vp
    k.CreateFileW.argtypes = [ctypes.c_wchar_p, u32, u32, vp, u32, u32, vp]
    k.ReOpenFile.restype = vp
    k.ReOpenFile.argtypes = [vp, u32, u32, u32]
    k.ReadFile.argtypes = [vp, vp, u32, vp, vp]
    k.SetFilePointerEx.argtypes = [vp, ctypes.c_longlong, vp, u32]
    k.SetFileInformationByHandle.argtypes = [vp, ctypes.c_int, vp, u32]
    k.GetFileInformationByHandleEx.argtypes = [vp, ctypes.c_int, vp, u32]
    k.CreateJobObjectW.restype = vp
    k.CreateJobObjectW.argtypes = [vp, ctypes.c_wchar_p]
    k.SetInformationJobObject.argtypes = [vp, ctypes.c_int, vp, u32]
    k.AssignProcessToJobObject.argtypes = [vp, vp]
    k.GetCurrentProcess.restype = vp
    return k


def process_start(pid):
    """A running process's start time (FILETIME); GONE when no process has that pid or it has exited; UNKNOWN when
    Windows won't say (access denied): a live process then can't be told from a dead one, and the lock is kept."""
    if os.name != "nt":
        raise Refused("tools/vita-console/lock.py is Windows-only")
    k = _k32()
    handle = k.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return GONE if ctypes.get_last_error() == 87 else UNKNOWN  # ERROR_INVALID_PARAMETER: no such pid
    try:
        code = ctypes.c_ulong()
        if not k.GetExitCodeProcess(handle, ctypes.byref(code)):
            return UNKNOWN
        if code.value != 259:  # not STILL_ACTIVE
            return GONE
        times = [ctypes.c_ulonglong() for _ in range(4)]
        if not k.GetProcessTimes(handle, *(ctypes.byref(t) for t in times)):
            return UNKNOWN
        return times[0].value
    finally:
        k.CloseHandle(handle)


def stale_text(text):
    """Whether the text names a run whose lock.py has ended (or whose pid was reused). Inconclusive answers keep it."""
    held = pid_line(text)
    if held is None:
        return False
    try:
        start = process_start(held[0])
    except OSError:
        return False
    return start == GONE or (start != UNKNOWN and start != held[1])


def may_clear(name, text):
    return not (name == DEVICE and person(text)) and stale_text(text)


# ---- removing a lock through the handle it was judged with ----
FREE, KEPT, DELETED, BUSY = "free", "kept", "deleted", "busy"


class _StandardInfo(ctypes.Structure):
    _fields_ = [("AllocationSize", ctypes.c_longlong), ("EndOfFile", ctypes.c_longlong),
                ("NumberOfLinks", ctypes.c_uint32), ("DeletePending", ctypes.c_ubyte), ("Directory", ctypes.c_ubyte)]


def delete_judged(name, judge, attempts=1, pause=0.05):
    """(text, outcome). Opens the lock file sharing everything, reads it, asks judge(text), and if it says yes deletes
    that same file through a second handle made from the first (ReOpenFile), whatever its name holds by then. FREE: no
    file (or another job deleted it meanwhile); KEPT: the judge said no; BUSY: another job held it open without delete
    sharing for every attempt."""
    k = _k32()
    generic_read, delete_access, share_all, share_read_delete = 0x80000000, 0x00010000, 0x7, 0x5
    invalid = ctypes.c_void_p(-1).value
    handle = k.CreateFileW(str(path(name)), generic_read, share_all, None, 3, 0, None)  # OPEN_EXISTING
    if handle in (None, invalid):
        return None, FREE

    def gone():
        info = _StandardInfo()
        ok = k.GetFileInformationByHandleEx(handle, 1, ctypes.byref(info), ctypes.sizeof(info))  # FileStandardInfo
        return bool(ok) and (info.DeletePending or info.NumberOfLinks == 0)

    try:
        text = None
        for attempt in range(attempts):
            if attempt:
                time.sleep(pause)
            if gone():
                return text, FREE
            if text is None:
                chunks, buf, got = [], ctypes.create_string_buffer(4096), ctypes.c_ulong()
                k.SetFilePointerEx(handle, 0, None, 0)
                while k.ReadFile(handle, buf, len(buf), ctypes.byref(got), None) and got.value:
                    chunks.append(buf.raw[:got.value])
                text = b"".join(chunks).decode("utf-8", errors="replace").replace("\r\n", "\n")
                if not judge(text):
                    return text, KEPT
            second = k.ReOpenFile(handle, generic_read | delete_access, share_read_delete, 0)
            if second in (None, invalid):
                continue
            try:
                flag = ctypes.c_ubyte(1)
                if k.SetFileInformationByHandle(second, 4, ctypes.byref(flag), 1):  # FileDispositionInfo
                    return text, DELETED
            finally:
                k.CloseHandle(second)
        return text, BUSY
    finally:
        k.CloseHandle(handle)


def clear_stale(name):
    text, outcome = delete_judged(name, lambda t: may_clear(name, t))
    if outcome == DELETED:
        print(f"{name}: removed the lock of {first_line(text)}, whose lock.py has ended", flush=True)


# ---- the queue ----
def _tickets(queue):
    """(stamp, pid, start, name, path) of every well-formed ticket in the queue, oldest first."""
    out = []
    for entry in sorted(queue.glob("*.wait")):
        parts = entry.stem.split("-", 4)
        if len(parts) == 5 and all(p.isdigit() for p in parts[:3]):
            out.append((int(parts[0]), int(parts[1]), int(parts[2]), parts[4], entry))
    return out


def ahead(queue, stamp, name):
    """Whether a live ticket for `name` registered before `stamp` (None: any) waits in the queue. Stale ones go."""
    for when, pid, start, other, entry in _tickets(queue):
        if stamp is not None and when >= stamp:
            break
        if other != name:
            continue
        if stale_text(f"pid {pid} {start}"):
            entry.unlink(missing_ok=True)
        elif entry.exists():
            return True
    return False


def waiters(name):
    queue = queue_dir(name)
    if not queue.is_dir():
        return []
    return [e.name for _, pid, start, other, e in _tickets(queue)
            if other == name and not stale_text(f"pid {pid} {start}")]


@contextmanager
def admission(name, wait, end):
    """Registers this taker in the queue (when it will wait) and says whether an earlier one is ahead of it."""
    import msvcrt
    queue = queue_dir(name)
    queue.mkdir(parents=True, exist_ok=True)
    ticket = None
    try:
        while True:
            with open(queue / "admission", "a+b") as gate:
                gate.seek(0)
                try:
                    msvcrt.locking(gate.fileno(), msvcrt.LK_NBLCK, 1)
                except OSError as e:
                    if e.errno not in (13, 36):  # EACCES, EDEADLK: another taker holds the gate
                        raise
                else:
                    try:
                        stamp = None
                        if wait > 0:
                            stamp = time.monotonic_ns()
                            ticket = queue / f"{stamp:020d}-{os.getpid()}-{process_start(os.getpid())}-0-{name}.wait"
                            ticket.touch(exist_ok=False)
                        earlier = ahead(queue, stamp, name)
                    finally:
                        gate.seek(0)
                        msvcrt.locking(gate.fileno(), msvcrt.LK_UNLCK, 1)
                    break
            if time.monotonic() >= end:
                yield None, queue, True
                return
            time.sleep(0.05)
        yield ticket, queue, earlier
    finally:
        if ticket:
            ticket.unlink(missing_ok=True)


# ---- taking, releasing, waiting ----
def publish(lock, text):
    """Writes the whole lock file at once; FileExistsError when the lock exists."""
    with tempfile.NamedTemporaryFile(dir=lock.parent, prefix=lock.name + ".", suffix=".tmp", delete=False) as f:
        f.write(text.encode("utf-8"))
    pending = Path(f.name)
    try:
        if os.name == "nt":
            pending.rename(lock)  # Windows: refuses an existing destination
        else:
            os.link(pending, lock)
    finally:
        pending.unlink(missing_ok=True)


def holding(name):
    held = first_line(text_of(name))
    if not held:
        return "free"
    try:
        return f"{held} ({(time.time() - path(name).stat().st_mtime) / 60:.0f} min)"
    except FileNotFoundError:
        return held


def check_holder(holder):
    if not holder or not owner(holder) or len(holder.splitlines()) != 1 or not holder.isprintable():
        raise Refused('the holder is one printable line that starts with a name: "<you>: <purpose>"')


def check_wait(wait):
    if not math.isfinite(wait) or wait < 0:
        raise Refused("--wait takes a finite number of seconds, 0 or more")


def take(name, holder, wait, process=False):
    """0 once the lock is ours, NOT_TAKEN when it stayed held. process: the lock names this process (run)."""
    check_holder(holder)
    check_wait(wait)
    lock = path(name)
    lock.parent.mkdir(parents=True, exist_ok=True)
    mine = f"{holder} {time.strftime('%H:%M')}\n"
    if process:
        mine += f"pid {os.getpid()} {process_start(os.getpid())}\n"
    end = time.monotonic() + wait
    said = False
    with admission(name, wait, end) as (ticket, queue, queued):
        while True:
            if not queued:
                clear_stale(name)
                try:
                    publish(lock, mine)
                    return 0
                except (FileExistsError, PermissionError):  # held, or being deleted
                    pass
            why = "an earlier waiter is ahead" if queued else f"{name} held by: {holding(name)}"
            left = end - time.monotonic()
            if left <= 0 or not ticket:
                print(f"{name}: {why}", flush=True)
                return NOT_TAKEN
            if not said:
                said = True
                print(f"{why}; waiting up to {wait:.0f} s for {name}", flush=True)
            time.sleep(min(POLL_SECONDS, left))
            queued = ahead(queue, int(ticket.name.split("-", 1)[0]), name)


def release(name, holder):
    """Removes the lock if `holder` holds it and, for a run's lock, this process is that run."""
    me = owner(holder)

    def ours(text):
        held, proc = first_line(text), pid_line(text)
        if held is None or not me or owner(held) != me:
            return False
        return (proc is None or proc == (os.getpid(), process_start(os.getpid()))
                or (name == DEVICE and person(text) and stale_text(text)))

    text, outcome = delete_judged(name, ours, attempts=40)
    if outcome in (FREE, DELETED) or (outcome == KEPT and first_line(text) is None):
        return 0
    if outcome == KEPT:
        print(f"{name} is held by someone else: {first_line(text)}", flush=True)
    else:
        print(f"{name}: could not remove the lock; another job kept it open", flush=True)
    return 1


def wait_free(name, wait):
    """0 once nothing holds the lock (without taking it), NOT_TAKEN after `wait` seconds."""
    check_wait(wait)
    end, said = time.monotonic() + wait, False
    while True:
        clear_stale(name)
        if not path(name).exists():
            return 0
        if time.monotonic() >= end:
            print(f"{name} held by: {holding(name)}", flush=True)
            return NOT_TAKEN
        if not said:
            said = True
            print(f"{name} held by: {holding(name)}; waiting up to {wait:.0f} s", flush=True)
        time.sleep(max(0.0, min(POLL_SECONDS, end - time.monotonic())))


def held_here(env=None):
    """The locks the runs this process is inside hold (RADICAL_LOCKS)."""
    env = os.environ if env is None else env
    return [n for n in dict.fromkeys((env.get(f"{ENV_PREFIX}_LOCKS") or "").split(",")) if n]


# ---- run ----
_job = None


def join_kill_on_close_job():
    """Puts this process (and so everything it starts) in a job that ends when this process does."""
    global _job
    if _job is not None or os.name != "nt":
        return

    class Basic(ctypes.Structure):
        _fields_ = [("a", ctypes.c_int64), ("b", ctypes.c_int64), ("LimitFlags", ctypes.c_uint32),
                    ("c", ctypes.c_size_t), ("d", ctypes.c_size_t), ("e", ctypes.c_uint32),
                    ("f", ctypes.c_size_t), ("g", ctypes.c_uint32), ("h", ctypes.c_uint32)]

    class Extended(ctypes.Structure):
        _fields_ = [("Basic", Basic), ("Io", ctypes.c_uint64 * 6), ("i", ctypes.c_size_t * 4)]

    k = _k32()
    job = k.CreateJobObjectW(None, None)
    info = Extended()
    info.Basic.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    if not job or not k.SetInformationJobObject(job, 9, ctypes.byref(info), ctypes.sizeof(info)) \
            or not k.AssignProcessToJobObject(job, k.GetCurrentProcess()):
        print(f"lock.py: could not put the command in a job (error {ctypes.get_last_error()}); it can outlive "
              "lock.py", flush=True)
        return
    _job = job  # never closed: the job ends with this process


def run(name, holder, wait, command):
    if not command:
        raise Refused("run: no command after --")
    join_kill_on_close_job()
    if take(name, holder, wait, process=True) != 0:
        return NOT_TAKEN
    try:
        env = dict(os.environ)
        env[f"{ENV_PREFIX}_LOCK"] = name
        env[f"{ENV_PREFIX}_LOCKS"] = ",".join(dict.fromkeys([*held_here(), name]))
        if name == DEVICE:
            env[f"{ENV_PREFIX}_DEVICE_LOCK_PID"] = f"{os.getpid()} {process_start(os.getpid())}"
        proc = subprocess.Popen(command, env=env)
        interrupted = False
        while True:
            try:
                code = proc.wait()
                return INTERRUPTED if interrupted else code
            except KeyboardInterrupt:
                interrupted = True
                print("lock.py: waiting for the command to end (Ctrl+Break stops both at once)", flush=True)
    finally:
        release(name, holder)


def status():
    try:
        instances = sorted((p.stem for p in vita3k_dir().glob("vita3k-*.lock") if INSTANCE.fullmatch(p.stem)),
                           key=lambda n: int(n.split("-")[1]))
    except Refused as e:
        instances = []
        print(f"vita3k-<n>    not shown: {e}")
    names = [DEVICE] + instances
    for name in names:
        note = " (stale: its lock.py has ended; the next take removes it)" if may_clear(name, text_of(name)) else ""
        waiting = waiters(name)
        print(f"{name:12} {holding(name)}{note}{f' ({len(waiting)} waiting)' if waiting else ''}  [{path(name)}]")
    return 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    command = argv[argv.index("--") + 1:] if "--" in argv else []
    argv = argv[:argv.index("--")] if "--" in argv else argv
    ap = argparse.ArgumentParser(prog="lock.py", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("action", choices=["take", "release", "run", "wait", "status"])
    ap.add_argument("name", nargs="?", help=f"{DEVICE} or vita3k-<n>")
    ap.add_argument("holder", nargs="?", help='"<you>: <purpose>"; release needs only the name')
    ap.add_argument("--wait", type=float, default=0, metavar="SECONDS",
                    help="take, run, wait: how long to wait for the lock (default 0: fail at once)")
    a = ap.parse_args(argv)
    try:
        if os.name != "nt":
            raise Refused("tools/vita-console/lock.py is Windows-only (its locks name Windows processes)")
        if a.action == "status":
            return status()
        if a.name is None:
            ap.error(f"{a.action} needs a lock name")
        path(a.name)
        if a.action == "wait":
            return wait_free(a.name, a.wait)
        if a.holder is None:
            ap.error(f"{a.action} needs a lock name and a holder")
        if a.action == "take":
            return take(a.name, a.holder, a.wait)
        if a.action == "release":
            return release(a.name, a.holder)
        return run(a.name, a.holder, a.wait, command)
    except Refused as e:
        print(f"lock.py: {e}", file=sys.stderr, flush=True)
        return 2


if __name__ == "__main__":
    sys.exit(main())
