"""Decides whether a Vita3K run of a game VPK passed, from what tools/recovered/vita_emu.sh fetched.

    python -I tools/recovered/vita_result.py --results <dir> --run-id <id> --instance N --shot-rc RC
                                             --run-folder <Vita host path> [--frames N] [--clear-saves]
                                             [--fetch-error <msg>] [--save-error <msg>]
    python -I tools/recovered/vita_result.py --saves-product <radical.log>

It passes (exit 0, "PASS: ...") only when:
- `vita3k shot` exited 0 and named a results folder of this instance (--run-folder, from its "== <folder>" line;
  vita_emu.sh never falls back to the newest folder);
- the guest's radical.log is there and is this run's: it logs the run.txt lines it read, and they hold --run-id, which
  vita_emu.sh made fresh for this run;
- its last RESULT line is "RESULT exit 0" (hosts/vita/game_main.cpp writes it after the player loop returns);
- with --clear-saves, the host logged that it cleared the game's save folder ("saves cleared: ux0:data/radical/...");
- with --frames, icall-report.txt says that many frames completed;
- save collection did not fail (--save-error).
Otherwise it prints "FAIL: <why>" and exits 1.
"""

import argparse
import re
import sys
from pathlib import Path


def plain_name(name):
    """One safe path component (matches tools/vita-console/device.py's plain_name)."""
    return (bool(name) and name == name.strip() and name not in (".", "..")
            and not re.search(r"[\x00-\x1f\x7f/\\]", name))


def saves_product(log_text):
    """The game's own save folder name (<product> inside ux0:data/radical/), as the host logged it
    ("persistentDataPath ux0:data/radical/<product> (there); temporaryCachePath ux0:data/radical/<product>/temp "
    "(there); dataPath ..."), or None."""
    m = re.search(
        r"persistentDataPath ux0:data/radical/(?P<product>[^\r\n/\\]+) \((?:there|MISSING)\); "
        r"temporaryCachePath ux0:data/radical/(?P=product)/temp \((?:there|MISSING)\); dataPath ",
        log_text,
    )
    if not m or not plain_name(m.group("product")):
        return None
    return m.group("product")


def verdict(results, run_id, instance, shot_rc, run_folder, frames=None, clear_saves=False, save_error=None,
            fetch_error=None):
    """None when the run passed, else why it didn't."""
    if shot_rc != 0:
        return f"vita3k shot exited {shot_rc}"
    if not run_folder:
        return "vita3k shot named no results folder for this run"
    if not re.fullmatch(rf"[0-9]{{8}}-[0-9]{{6}}-i{int(instance)}", Path(run_folder).name):
        return f"vita3k shot named {run_folder!r}, not a folder of instance {instance}"
    if fetch_error:
        return fetch_error
    log = Path(results) / "radical.log"
    if not log.is_file():
        return "the guest wrote no radical.log"
    text = log.read_text(encoding="utf-8", errors="replace")
    if not re.search(rf"env RADICAL_RUN_ID={re.escape(run_id)}\s*$", text, re.M):
        return f"radical.log is not this run's (it doesn't name run {run_id})"
    results_lines = re.findall(r"RESULT exit (-?[0-9]+)", text)
    if not results_lines:
        return "the guest logged no RESULT line (it crashed or hung, or needs more --seconds)"
    if results_lines[-1] != "0":
        return f"the guest ended with RESULT exit {results_lines[-1]}"
    if clear_saves and not re.search(r"saves cleared: ux0:data/radical/", text):
        return "--clear-saves: the host didn't log that it cleared the saves (a VPK from before clear_saves?)"
    if frames is not None:
        report = Path(results) / "icall-report.txt"
        done = None
        if report.is_file():
            m = re.search(r"^Frames completed: ([0-9]+)", report.read_text(encoding="utf-8", errors="replace"), re.M)
            done = int(m.group(1)) if m else None
        if done != frames:
            return f"the icall report says {done if done is not None else 'no'} frames completed, not {frames}"
    if save_error:
        return save_error
    return None


def _write_utf8_line(text):
    """Writes one UTF-8 line to stdout without depending on the Windows console/pipe codepage."""
    buf = getattr(sys.stdout, "buffer", None)
    if buf is not None:
        sys.stdout.flush()
        buf.write((text + "\n").encode("utf-8"))
        buf.flush()
    else:
        sys.stdout.write(text + "\n")
        sys.stdout.flush()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], allow_abbrev=False)
    ap.add_argument("--saves-product", help="print the save folder name from a radical.log and exit")
    ap.add_argument("--results")
    ap.add_argument("--run-id")
    ap.add_argument("--instance", type=int)
    ap.add_argument("--shot-rc", type=int)
    ap.add_argument("--run-folder", default="")
    ap.add_argument("--frames", type=int)
    ap.add_argument("--clear-saves", action="store_true")
    ap.add_argument("--fetch-error", default="")
    ap.add_argument("--save-error", default="")
    a = ap.parse_args(argv)
    if a.saves_product is not None:
        log = Path(a.saves_product)
        if log.is_file():
            product = saves_product(log.read_text(encoding="utf-8", errors="replace"))
            if product:
                _write_utf8_line(product)
        return 0
    for name in ("results", "run_id", "instance", "shot_rc"):
        if getattr(a, name) is None:
            ap.error(f"--{name.replace('_', '-')} is required")
    why = verdict(a.results, a.run_id, a.instance, a.shot_rc, a.run_folder, a.frames, a.clear_saves,
                  a.save_error or None, a.fetch_error or None)
    if why:
        _write_utf8_line(f"FAIL: {why}")
        return 1
    _write_utf8_line(f"PASS: run {a.run_id}, RESULT exit 0" + (f", {a.frames} frames" if a.frames is not None else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
