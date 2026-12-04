"""Runs a Radical VPK on a PS Vita console and fetches what it wrote: the console's counterpart of
tools/recovered/vita_emu.sh (a game) and tools/vita-engine/emu.sh (the engine probes).

    python -I tools/vita-console/run.py --host <ip> game --vpk <file> --out <dir> [--frames N] [--seconds S]
        [--env RADICAL_NAME=value]... [--input <script>] [--clear-saves] [--keep-cache] [--no-install]
    python -I tools/vita-console/run.py --host <ip> probes --vpk <file> --out <dir> [--seconds S] [--keep-cache]
        [--texture-pack <console manifest path> --texture-pack-sha256 <hex>] [--no-install]

The host is given, with no default, and must be a console Radical's tools drive (192.168.1.139, or 192.168.1.151 when .139 is busy), and the run must be
inside that console's own lock (Radical's `tools/vita-console/lock.py run vita-device ...`, started with
device.wrapper_env(host);
tools/vita-console/device.py checks the receipt before every connection). Publishing staged data takes the same lock,
so nothing a run reads changes under it. Before anything else a run settles what earlier runs and stagings left
(device.settle_runs, device.reconcile). It writes a run marker for the title before it launches it, and removes it
only once the title is seen quit, also when the run fails or its connection breaks; a marker left blocks publishing
until it is settled.

game: the VPK's title (param.sfo) and data folder (radical-game.txt) are read; the data must be staged there
(<data>/globalgamemanagers). The VPK is installed with vitacompanion, ux0:data/radical-game/<title>/ is emptied (but
its shader-cache with --keep-cache), run.txt is written (frames, env lines, RADICAL_RUN_ID, the input script, and
clear_saves with --clear-saves: the host empties the game's own save folder, the one it resolves, before the game
starts) and the title launched. If radical-game.txt names a texture pack, the manifest staged there is read over FTP and its SHA-256
pinned (RADICAL_TEXTURE_PACK_SHA256), unless an --env names the pack itself. While it runs, vitacompanion's perf (clocks, CPU load, the system's own fps count, battery) is logged
every 10 s to perf.txt. The run ends at the log's RESULT line, when the app is gone without one, or at --seconds; run.txt and input.txt are then
removed from the console so a later LiveArea launch starts normally.
Then everything in that folder but the shader cache comes back to <out>/<run>/, with the game's saves: the
persistentDataPath radical.log names (ux0:data/radical/<product>), and nothing else of ux0:data/radical.
It passes (exit 0) only when radical.log names this run's ID, ends with RESULT exit 0, with --frames the icall
report says that many frames completed (tools/recovered/vita_result.py's rules, without Vita3K's), and with
--clear-saves the host logged that it cleared the saves.

probes: the engine probe VPK (hosts/vita/vita.cmake, RDCL00010). ux0:data/radical-engine/ is emptied (but its
shader-cache with --keep-cache); with --texture-pack, ux0:radical-data/texture-pack.request names that manifest and
its SHA-256 for the probe's texture-pack check, and is removed after the run. Passes on "RESULT PASS" in log.txt.
"""

import argparse
import ftplib
import hashlib
import re
import secrets
import struct
import sys
import time
import zipfile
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


def vpk_info(vpk):
    z = zipfile.ZipFile(vpk)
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
        for line in z.read("radical-game.txt").decode().splitlines():
            if line and not line.startswith("#") and " " in line:
                k, v = line.split(None, 1)
                cfg[k] = v.strip()
    if not re.fullmatch(r"[A-Z]{4}[0-9]{5}", tid):
        sys.exit(f"{vpk}: param.sfo has no TITLE_ID of four capital letters and five digits")
    return tid, cfg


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


def run_game(c, a):
    title, cfg = vpk_info(a.vpk)
    bench_mode = any(e.startswith("RADICAL_BENCH_ENTRY=") and len(e) > len("RADICAL_BENCH_ENTRY=") for e in a.env)
    data_dir = cfg.get("data", "")
    if not bench_mode and not valid_data_path(data_dir):
        sys.exit(f"radical-game.txt's data {data_dir!r} is not a folder inside ux0:radical-data")
    if a.input and not Path(a.input).is_file():
        sys.exit(f"no input script: {a.input}")
    pack = cfg.get("texture_pack", "")
    own_pack = any(e.startswith(("RADICAL_TEXTURE_PACK=", "RADICAL_TEXTURE_PACK_SHA256=")) for e in a.env)
    pin_pack = bool(not bench_mode and pack and pack != "none" and not own_pack)
    if pin_pack and not valid_data_path(pack):
        sys.exit(f"radical-game.txt's texture_pack {pack!r} is not a file inside ux0:radical-data")
    if not bench_mode and c.size(f"{data_dir}/globalgamemanagers") is None:
        sys.exit(f"no game data at {data_dir} on {c.host}: stage it with the game port's tool")
    pack_digest = None
    if pin_pack:
        # The run reads the version staged now: the host opens only a manifest of this SHA-256 (docs/vita-game.md,
        # "The texture pack"). A console has no links, and publishing takes the console's lock, so it stays put.
        try:
            res = stream_sha256_or_none(c, pack, MANIFEST_MAX_BYTES)
        except _ManifestTooLarge as e:
            sys.exit(f"the VPK names the texture pack {pack}, which on {c.host} exceeds the 64 MiB manifest limit ({e.args[0]} bytes)")
        if res is None:
            sys.exit(f"the VPK names the texture pack {pack}, which isn't on {c.host}: stage it with the port's tool")
        _, pack_digest = res
    out = f"ux0:data/radical-game/{title}"
    run_id = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + "-" + secrets.token_hex(4)
    dest = Path(a.out) / time.strftime("%Y%m%d-%H%M%S-console")
    dest.mkdir(parents=True, exist_ok=False)
    c.cmd("quit all", timeout=5)
    if not a.no_install:
        t = time.time()
        print(c.install(a.vpk), f"({time.time() - t:.0f} s)", flush=True)
    empty_folder(c, out, keep=("shader-cache", "source-cache.bin") if a.keep_cache else ())
    lines = [f"# tools/vita-console/run.py, run {run_id}"]
    if a.frames is not None:
        lines.append(f"frames {a.frames}")
    if a.clear_saves:
        lines.append("clear_saves 1")  # the host empties ux0:data/radical/<product>, the folder it resolves
    lines += [f"env {e}" for e in a.env]
    if pack_digest is not None:
        lines.append(f"env RADICAL_TEXTURE_PACK_SHA256={pack_digest}")
        print(f"texture pack {pack}: manifest SHA-256 {pack_digest[:16]}... pinned for the run", flush=True)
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
    fetch_folder(c, out, dest, skip=("shader-cache", "input.txt"))
    log = dest / "radical.log"
    saves = saves_folder(log.read_text(encoding="utf-8", errors="replace")) if log.is_file() else None
    if saves and c.listing(saves) is not None:
        fetch_folder(c, saves, dest / "saves")
    (dest / "console-run.txt").write_text(
        f"host {c.host}\ntitle {title}\nrun {run_id}\nwall {secs:.1f} s\n{how}\n"
        f"saves {saves or 'none named in the log'}\nquit {'confirmed' if ended else 'NOT confirmed: the run marker stays'}\n",
        encoding="utf-8")
    print(f"results: {dest}")
    why = verdict(dest, run_id, a.frames, a.clear_saves)
    print(f"FAIL: {why}" if why else f"PASS: run {run_id}, RESULT exit 0" +
          (f", {a.frames} frames" if a.frames is not None else ""))
    return 1 if why else 0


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


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], allow_abbrev=False)
    ap.add_argument("--host", required=True, help="the console's address (no default)")
    sub = ap.add_subparsers(dest="what", required=True)
    g = sub.add_parser("game")
    g.add_argument("--frames", type=int)
    g.add_argument("--env", action="append", default=[])
    g.add_argument("--input")
    g.add_argument("--clear-saves", action="store_true")
    p = sub.add_parser("probes")
    p.add_argument("--texture-pack")
    p.add_argument("--texture-pack-sha256")
    for s in (g, p):
        s.add_argument("--vpk", required=True)
        s.add_argument("--out", required=True)
        s.add_argument("--seconds", type=int, default=600)
        s.add_argument("--keep-cache", action="store_true")
        s.add_argument("--no-install", action="store_true")
    a = ap.parse_args(argv)
    for e in getattr(a, "env", []):
        if not re.fullmatch(r"RADICAL_[A-Z0-9_]+=[A-Za-z0-9_.,:/=+-]*", e) or e.startswith(("RADICAL_RUN_ID=",
                                                                                            "RADICAL_INPUT_SCRIPT=")):
            sys.exit(f"--env takes RADICAL_NAME=value, and not RADICAL_RUN_ID or RADICAL_INPUT_SCRIPT: {e}")
    try:
        c = device.Console(a.host)
        device.settle_runs(c)  # what earlier runs and stagings left, before anything else
        device.reconcile(c)
        rc = run_game(c, a) if a.what == "game" else run_probes(c, a)
        c.close()
    except device.Failed as e:
        sys.exit(str(e))
    return rc


if __name__ == "__main__":
    sys.exit(main())
