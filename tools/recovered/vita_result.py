"""Decides whether a Vita3K run of a game VPK passed, from what tools/recovered/vita_emu.sh fetched.

    python -I tools/recovered/vita_result.py --results <dir> --run-id <id> --instance N --shot-rc RC
                                             --run-folder <green path> [--frames N]

It passes (exit 0, "PASS: ...") only when:
- `vita3k shot` exited 0 and named a results folder of this instance (--run-folder, from its "== <folder>" line;
  vita_emu.sh never falls back to the newest folder);
- the guest's radical.log is there and is this run's: it logs the run.txt lines it read, and they hold --run-id, which
  vita_emu.sh made fresh for this run;
- its last RESULT line is "RESULT exit 0" (hosts/vita/game_main.cpp writes it after the player loop returns);
- with --frames, icall-report.txt says that many frames completed.
Otherwise it prints "FAIL: <why>" and exits 1.
"""

import argparse
import re
import sys
from pathlib import Path


def verdict(results, run_id, instance, shot_rc, run_folder, frames=None):
    """None when the run passed, else why it didn't."""
    if shot_rc != 0:
        return f"vita3k shot exited {shot_rc}"
    if not run_folder:
        return "vita3k shot named no results folder for this run"
    if not re.fullmatch(rf"[0-9]{{8}}-[0-9]{{6}}-i{int(instance)}", Path(run_folder).name):
        return f"vita3k shot named {run_folder!r}, not a folder of instance {instance}"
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
    if frames is not None:
        report = Path(results) / "icall-report.txt"
        done = None
        if report.is_file():
            m = re.search(r"^Frames completed: ([0-9]+)", report.read_text(encoding="utf-8", errors="replace"), re.M)
            done = int(m.group(1)) if m else None
        if done != frames:
            return f"the icall report says {done if done is not None else 'no'} frames completed, not {frames}"
    return None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], allow_abbrev=False)
    ap.add_argument("--results", required=True)
    ap.add_argument("--run-id", required=True)
    ap.add_argument("--instance", type=int, required=True)
    ap.add_argument("--shot-rc", type=int, required=True)
    ap.add_argument("--run-folder", default="")
    ap.add_argument("--frames", type=int)
    a = ap.parse_args(argv)
    why = verdict(a.results, a.run_id, a.instance, a.shot_rc, a.run_folder, a.frames)
    if why:
        print(f"FAIL: {why}")
        return 1
    print(f"PASS: run {a.run_id}, RESULT exit 0" + (f", {a.frames} frames" if a.frames is not None else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
