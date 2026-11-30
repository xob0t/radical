"""What tools/recovered's tests share. Everything they write goes under work/tests/recovered.

- driver(): the repair driver build.py built (work/recovered/bin/RecoveredRepairs), or None. `build.py tools --engine
  <dir> --cecil <dll>` builds it with no game pack; any pack's repair stage builds it too.
- toolchain(): the engine and Cecil that driver was built from (its toolchain.json), or None.
- valve_dll(): Valve's steam_api64.dll for the signature tests: RADICAL_TEST_VALVE_DLL, else work/plugins/steam_api64.dll.
"""

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
REPO = TOOLS.parents[1]
WORK = REPO / "work"
OUT = WORK / "tests" / "recovered"
sys.path.insert(0, str(TOOLS))
import build  # noqa: E402

CSC = build.CSC
BIN = WORK / "recovered" / "bin" / "RecoveredRepairs"


def fresh(name):
    d = OUT / name
    if d.exists():
        shutil.rmtree(d)
    d.mkdir(parents=True)
    return d


def valve_dll():
    p = Path(os.environ.get("RADICAL_TEST_VALVE_DLL") or WORK / "plugins" / "steam_api64.dll")
    return p if p.is_file() else None


def driver():
    exe = BIN / "RecoveredRepairs.exe"
    return exe if exe.is_file() and CSC.is_file() else None


def toolchain():
    f = BIN / "toolchain.json"
    if not f.is_file():
        return None
    t = json.loads(f.read_text(encoding="utf-8"))
    if not (Path(t["engine"]) / "Engine.cs").is_file() or not Path(t["cecil"]).is_file():
        return None
    return t


def csc(out, src, *extra):
    """Compiles src (a library, or an exe if out ends in .exe) with the .NET Framework's csc; asserts it worked."""
    target = "-target:exe" if str(out).endswith(".exe") else "-target:library"
    r = subprocess.run([str(CSC), "-nologo", "-optimize+", target, f"-out:{out}", *map(str, extra), str(src)],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stdout
    return out
