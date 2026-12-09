"""The run harness: what tools that run radical.exe share (here, in tools/recovered and in game ports): where they may
write, what they may delete, and the environment every radical.exe they start gets.

- Output folders must resolve inside the work folder (never the work folder itself): this repo's work/, or the one a
  game port's tool names with set_work (its own work/).
- A folder is deleted only if it carries MARKER, the file these tools write into every folder they
  create, so a mistyped --out can't remove anything else.
- Child processes get a clean environment: every RADICAL_* variable from the caller's shell is
  dropped, then RADICAL_WINDOW=hidden, RADICAL_AUDIO=null (or the wav: the caller passes),
  RADICAL_FIXED_DT=1 and RADICAL_SYSTEM_LANGUAGE=English are set explicitly, plus only the variables
  the caller names (passing None drops a default).
"""

import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
WORK = REPO / "work"
MARKER = ".radical-coverage-output"
EXE = REPO / "build" / "radical.exe"
SCHEMAS = REPO / "work" / "typetrees"  # tools/typetrees/gen_schema.py writes them here


def set_work(path):
    """Makes `path` the folder output_dir and fresh_dir allow (a game port's tools pass their own work/)."""
    global WORK
    WORK = Path(path).resolve()


def output_dir(path):
    """`path` resolved; exits unless it is inside WORK (and not WORK itself)."""
    p = Path(path).resolve()
    work = WORK.resolve()
    if p == work or work not in p.parents:
        sys.exit(f"refusing output folder {p}: it must be inside {work}")
    return p


def fresh_dir(path):
    """Empties `path` (if it is one of ours) and recreates it with the marker. Exits if `path`
    exists without the marker: the tools delete only folders they created."""
    p = output_dir(path)
    if p.exists():
        if not (p / MARKER).is_file():
            sys.exit(f"refusing to delete {p}: it has no {MARKER}, so these tools didn't create it")
        shutil.rmtree(p)
    p.mkdir(parents=True)
    (p / MARKER).write_text("made by tools/coverage; safe for them to delete\n")
    return p


def child_env(**extra):
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("RADICAL_")}
    env.update({
        "RADICAL_WINDOW": "hidden",
        "RADICAL_AUDIO": "null",
        "RADICAL_FIXED_DT": "1",
        "RADICAL_SYSTEM_LANGUAGE": "English",
    })
    for k, v in extra.items():
        if not k.startswith("RADICAL_"):
            raise ValueError(k)
        if v is None:
            env.pop(k, None)
        else:
            env[k] = str(v)
    audio = env["RADICAL_AUDIO"]
    if env["RADICAL_WINDOW"] != "hidden" or not (audio == "null" or audio.startswith("wav:")):
        raise ValueError("children run hidden, with null or wav: audio")
    return env


def run_radical(exe, game, work, schemas, frames, env, timeout=1800, game_assembly=None, il2cpp_data=None,
                steam_appid=None):
    """Runs radical.exe with an explicit --frames; returns its exit code. game_assembly and il2cpp_data (together)
    run a build of the game's code from recovered IL (tools/recovered/build.py) instead of the game's own.
    steam_appid, if given, is passed as --steam-appid for an un-stubbed Steam binary."""
    if int(frames) <= 0:
        raise ValueError("an explicit positive --frames is required")
    if (game_assembly is None) != (il2cpp_data is None):
        raise ValueError("--game-assembly and --il2cpp-data go together")
    cmd = [str(exe), "--game", str(game), "--frames", str(int(frames)), "--work", str(work), "--schemas", str(schemas)]
    if game_assembly is not None:
        cmd += ["--game-assembly", str(game_assembly), "--il2cpp-data", str(il2cpp_data)]
    if steam_appid is not None:
        cmd += ["--steam-appid", str(steam_appid)]
    with open(Path(work) / "stdout.txt", "w", encoding="utf-8", errors="replace") as out:
        return subprocess.run(cmd, env=env, stdout=out, stderr=subprocess.STDOUT, timeout=timeout).returncode
