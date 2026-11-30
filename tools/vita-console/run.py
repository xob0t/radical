"""Runs a Radical VPK on a PS Vita console and fetches what it wrote: the console's counterpart of
tools/recovered/vita_emu.sh (a game) and tools/vita-engine/emu.sh (the engine probes).

    python -I tools/vita-console/run.py --host <ip> game --vpk <file> --out <dir> [--frames N] [--seconds S]
        [--env RADICAL_NAME=value]... [--input <script>] [--clear-saves] [--keep-cache] [--no-install]
    python -I tools/vita-console/run.py --host <ip> probes --vpk <file> --out <dir> [--seconds S] [--keep-cache]
        [--texture-pack <console manifest path> --texture-pack-sha256 <hex>] [--no-install]

The host is given, with no default, and the run must be inside the console's lock (rubinite-vita's
`lock.py run vita-device ...`; tools/vita-console/device.py checks it). Publishing staged data takes the same lock,
so nothing a run reads changes under it.

game: the VPK's title (param.sfo) and data folder (radical-game.txt) are read; the data must be staged there
(<data>/globalgamemanagers). The VPK is installed with vitacompanion, ux0:data/radical-game/<title>/ is emptied (but
its shader-cache with --keep-cache), run.txt is written (frames, env lines, RADICAL_RUN_ID, the input script) and the
title launched. If radical-game.txt names a texture pack, the manifest staged there is read over FTP and its SHA-256
pinned (RADICAL_TEXTURE_PACK_SHA256), unless an --env names the pack itself. While it runs, vitacompanion's perf (clocks, CPU load, the system's own fps count, battery) is logged
every 10 s to perf.txt. The run ends at the log's RESULT line, when the app is gone without one, or at --seconds.
Then everything in that folder but the shader cache comes back to <out>/<run>/, with the saves (ux0:data/radical).
It passes (exit 0) only when radical.log names this run's ID, ends with RESULT exit 0, and, with --frames, the icall
report says that many frames completed (tools/recovered/vita_result.py's rules, without Vita3K's).

probes: the engine probe VPK (hosts/vita/vita.cmake, RDCL00010). ux0:data/radical-engine/ is emptied (but its
shader-cache with --keep-cache); with --texture-pack, ux0:radical-data/texture-pack.request names that manifest and
its SHA-256 for the probe's texture-pack check, and is removed after the run. Passes on "RESULT PASS" in log.txt.
"""

import argparse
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
SAVES = "ux0:data/radical"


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


def empty_folder(c, folder, keep=()):
    entries = c.listing(folder)
    if entries is None:
        c.mkdirs(folder)
        return
    for name, is_dir, _ in entries:
        if name in keep:
            continue
        p = f"{folder}/{name}"
        c.remove_tree(p) if is_dir else c.remove(p)


def fetch_folder(c, folder, dest, skip=()):
    dest.mkdir(parents=True, exist_ok=True)
    for name, is_dir, _ in c.listing(folder) or []:
        if name in skip:
            continue
        if is_dir:
            fetch_folder(c, f"{folder}/{name}", dest / name)
        else:
            (dest / name).write_bytes(c.get(f"{folder}/{name}"))


def launch_and_wait(c, title, log_path, marker_re, seconds, perf_log):
    c.cmd("quit all", timeout=5)
    time.sleep(2)
    t_launch = time.time()
    reply = c.cmd(f"launch {title}", timeout=5)
    print(f"launch {title}: {reply}", flush=True)
    seen_running, gone_polls, last_perf, data = False, 0, 0.0, None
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
        data = c.get_or_none(log_path)
        if data is not None and re.search(marker_re, data):
            return data, time.time() - t_launch, "ended"
        if gone_polls >= 3:
            return data, time.time() - t_launch, "app gone without a RESULT line (crashed?)"
        time.sleep(3)
    return data, time.time() - t_launch, f"no RESULT line in {seconds} s"


def run_game(c, a):
    title, cfg = vpk_info(a.vpk)
    data_dir = cfg.get("data", "")
    if not re.fullmatch(r"ux0:radical-data/[A-Za-z0-9_./-]+", data_dir) or ".." in data_dir.split("/"):
        sys.exit(f"radical-game.txt's data {data_dir!r} is not a folder inside ux0:radical-data")
    if c.size(f"{data_dir}/globalgamemanagers") is None:
        sys.exit(f"no game data at {data_dir} on {c.host}: stage it with the game port's tool")
    out = f"ux0:data/radical-game/{title}"
    run_id = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + "-" + secrets.token_hex(4)
    dest = Path(a.out) / time.strftime("%Y%m%d-%H%M%S-console")
    dest.mkdir(parents=True, exist_ok=False)
    c.cmd("quit all", timeout=5)
    if not a.no_install:
        t = time.time()
        print(c.install(a.vpk), f"({time.time() - t:.0f} s)", flush=True)
    empty_folder(c, out, keep=("shader-cache",) if a.keep_cache else ())
    if a.clear_saves and c.listing(SAVES) is not None:
        c.remove_tree(SAVES)
    lines = [f"# tools/vita-console/run.py, run {run_id}"]
    if a.frames is not None:
        lines.append(f"frames {a.frames}")
    lines += [f"env {e}" for e in a.env]
    pack = cfg.get("texture_pack", "")
    own_pack = any(e.startswith(("RADICAL_TEXTURE_PACK=", "RADICAL_TEXTURE_PACK_SHA256=")) for e in a.env)
    if pack and pack != "none" and not own_pack:
        # The run reads the version staged now: the host opens only a manifest of this SHA-256 (docs/vita-game.md,
        # "The texture pack"). A console has no links, and publishing takes the console's lock, so it stays put.
        manifest = c.get_or_none(pack)
        if manifest is None:
            sys.exit(f"the VPK names the texture pack {pack}, which isn't on {c.host}: stage it with the port's tool")
        digest = hashlib.sha256(manifest).hexdigest()
        lines.append(f"env RADICAL_TEXTURE_PACK_SHA256={digest}")
        print(f"texture pack {pack}: manifest SHA-256 {digest[:16]}... pinned for the run", flush=True)
    if a.input:
        c.put(a.input, f"{out}/input.txt")
        lines.append(f"env RADICAL_INPUT_SCRIPT={out}/input.txt")
    lines.append(f"env RADICAL_RUN_ID={run_id}")
    c.put_bytes(("\n".join(lines) + "\n").encode(), f"{out}/run.txt")
    (dest / "run.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    with open(dest / "perf.txt", "w", encoding="utf-8") as perf:
        data, secs, how = launch_and_wait(c, title, f"{out}/radical.log", rb"RESULT exit -?[0-9]+", a.seconds, perf)
    print(f"{how} after {secs:.0f} s", flush=True)
    time.sleep(3)  # the icall report and frames.tsv are written after the RESULT line's flush
    c.cmd("quit all", timeout=5)
    time.sleep(2)
    fetch_folder(c, out, dest, skip=("shader-cache", "input.txt"))
    if c.listing(SAVES) is not None:
        fetch_folder(c, SAVES, dest / "saves")
    (dest / "console-run.txt").write_text(f"host {c.host}\ntitle {title}\nrun {run_id}\nwall {secs:.1f} s\n{how}\n",
                                          encoding="utf-8")
    print(f"results: {dest}")
    why = verdict(dest, run_id, a.frames)
    print(f"FAIL: {why}" if why else f"PASS: run {run_id}, RESULT exit 0" +
          (f", {a.frames} frames" if a.frames is not None else ""))
    return 1 if why else 0


def verdict(dest, run_id, frames):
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
    if frames is not None:
        report = dest / "icall-report.txt"
        m = re.search(r"^Frames completed: ([0-9]+)", report.read_text(encoding="utf-8", errors="replace"), re.M) \
            if report.is_file() else None
        done = int(m.group(1)) if m else None
        if done != frames:
            return f"the icall report says {done if done is not None else 'no'} frames completed, not {frames}"
    return None


def run_probes(c, a):
    title, _ = vpk_info(a.vpk)
    if title != PROBE_TITLE:
        sys.exit(f"{a.vpk} is {title}, not the engine probes ({PROBE_TITLE})")
    if bool(a.texture_pack) != bool(a.texture_pack_sha256):
        sys.exit("--texture-pack and --texture-pack-sha256 go together")
    dest = Path(a.out) / time.strftime("%Y%m%d-%H%M%S-console")
    dest.mkdir(parents=True, exist_ok=False)
    c.cmd("quit all", timeout=5)
    if not a.no_install:
        print(c.install(a.vpk), flush=True)
    empty_folder(c, PROBE_OUT, keep=("shader-cache",) if a.keep_cache else ())
    if a.texture_pack:
        if not re.fullmatch(r"[0-9a-f]{64}", a.texture_pack_sha256):
            sys.exit("--texture-pack-sha256 takes 64 hex digits")
        c.put_bytes(f"{a.texture_pack_sha256} {a.texture_pack}\n".encode(), PROBE_REQUEST)
    try:
        with open(dest / "perf.txt", "w", encoding="utf-8") as perf:
            data, secs, how = launch_and_wait(c, PROBE_TITLE, f"{PROBE_OUT}/log.txt", rb"RESULT (PASS|FAIL)",
                                              a.seconds, perf)
    finally:
        if a.texture_pack:
            try:
                c.remove(PROBE_REQUEST)
            except Exception:
                pass
    print(f"{how} after {secs:.0f} s", flush=True)
    c.cmd("quit all", timeout=5)
    time.sleep(2)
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
        rc = run_game(c, a) if a.what == "game" else run_probes(c, a)
        c.close()
    except device.Failed as e:
        sys.exit(str(e))
    return rc


if __name__ == "__main__":
    sys.exit(main())
