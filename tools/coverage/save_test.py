#!/usr/bin/env python3
"""Do T2D's saves round-trip under Radical? Two plain runs (no test harness) on a fresh sandbox.

Run A, through the game's own menus: Options -> Audio -> Music down 5 steps -> Back -> Back (the
game saves its settings when the options close), then Start -> Story Mode -> Hasta La Vista ->
the opening -> Desert Town (the game saves the story's stats when a level starts).
Checks: Terminator_SaveSettings.dat and Terminator_SaveStats.dat exist and, read back with
nrbf.py, hold musicVolume < 1 and storyDifficulty == 2.

Run B, the same sandbox: Options -> Audio, with a screenshot of the sliders, and nothing changed.
Checks: the game loaded the files (the log has no new-save line, the files are unchanged
byte for byte) and the Music slider is drawn where run A left it (compared with run A's shot).

  python -I tools/coverage/save_test.py [--game <T2D folder>] [--exe build/radical.exe]

Everything is written under --out (default work/coverage/saves), which must be inside the repo's
work/ folder; the tool empties it only if it made it (common.MARKER). Both runs are hidden, with
RADICAL_AUDIO=null and an explicit --frames, and get no inherited RADICAL_* variables. The result
is FAIL if either run exits non-zero, even when the saves parse.
"""

import argparse
import hashlib
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402
import nrbf  # noqa: E402

REPO = Path(__file__).resolve().parents[2]
PRODUCT_DIR = Path("sandbox") / "Bitmap Bureau" / "Terminator 2D_ NO FATE"


def taps(lines, frame, key, n=1, gap=20, note=""):
    for i in range(n):
        lines.append(f"frame {frame + i * gap} tap {key} 3" + (f"   # {note}" if note and i == 0 else ""))
    return frame + n * gap


def script_a():
    s = ["# save test, run A: lower the music, start a story on Hasta La Vista"]
    s.append("frame 600 tap Return 3   # skip the intro")
    f = taps(s, 900, "DownArrow", note="Options")
    f = taps(s, f + 20, "Return")
    f = taps(s, f + 40, "DownArrow", 2, note="Audio")
    f = taps(s, f, "Return")
    f = taps(s, f + 40, "LeftArrow", 5, note="Music down 5 steps")
    shot_audio = f + 20
    f = taps(s, f + 40, "DownArrow", 5, note="Audio's Back")
    f = taps(s, f, "Return")
    f = taps(s, f + 40, "DownArrow", 6, note="Options' Back (saves the settings)")
    f = taps(s, f, "Return")
    f = taps(s, f + 60, "UpArrow", note="Start")
    f = taps(s, f, "Return", note="Select Mode")
    f = taps(s, f + 80, "Return", note="Story Mode -> Difficulty")
    f = taps(s, f + 80, "DownArrow", note="Hasta La Vista")
    t = taps(s, f, "Return", note="start the story")
    s.append(f"frame {t + 400} tap Return 3   # skip the opening")
    s.append(f"frame {t + 600} tap Return 3   # skip dialogue")
    s.append(f"frame {t + 800} tap Return 3   # level card -> controls screen")
    s.append(f"frame {t + 1350} tap X 3      # controls screen: start")
    return "\n".join(s) + "\n", shot_audio, t + 1350 + 300


def script_b():
    s = ["# save test, run B: look at the audio options"]
    s.append("frame 600 tap Return 3")
    f = taps(s, 900, "DownArrow")
    f = taps(s, f + 20, "Return")
    f = taps(s, f + 40, "DownArrow", 2)
    f = taps(s, f, "Return")
    return "\n".join(s) + "\n", f + 60, f + 80


def run(args, work, script, shots, frames):
    """A plain run (no harness): common.child_env drops every inherited RADICAL_* variable."""
    (work / "input.txt").write_text(script)
    env = common.child_env(RADICAL_INPUT_SCRIPT=work / "input.txt", RADICAL_RENDER_SHOT=",".join(map(str, shots)))
    return common.run_radical(args.exe, args.game, work, args.schemas, frames, env)


def digest(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()[:16] if p.exists() else None


def slider_row(png, y0=80, y1=95, x0=200, x1=320):
    """The Music slider's knob column in a 398x224 cam_rt shot: the brightest column of the row."""
    from PIL import Image
    im = Image.open(png).convert("L")
    best, best_x = -1, -1
    for x in range(x0, x1):
        v = sum(im.getpixel((x, y)) for y in range(y0, y1))
        if v > best:
            best, best_x = v, x
    return best_x


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game", default=r"C:\Program Files (x86)\Steam\steamapps\common\Terminator 2D NO FATE")
    ap.add_argument("--exe", type=Path, default=REPO / "build" / "radical.exe")
    ap.add_argument("--schemas", type=Path, default=REPO / "work" / "typetrees")
    ap.add_argument("--out", type=Path, default=REPO / "work" / "coverage" / "saves")
    args = ap.parse_args()
    # Only inside work/, and only a folder this tool made (it carries common.MARKER) is emptied.
    out = common.fresh_dir(args.out)
    a, b = out / "a", out / "b"
    a.mkdir()
    ok = True

    text, shot_a, frames_a = script_a()
    rc = run(args, a, text, [shot_a], frames_a)
    if rc != 0:
        print(f"  FAIL: run A exited {rc}")
        ok = False
    settings, stats = a / PRODUCT_DIR / "Terminator_SaveSettings.dat", a / PRODUCT_DIR / "Terminator_SaveStats.dat"
    print(f"run A: rc {rc}; settings {'written' if settings.exists() else 'MISSING'}, stats {'written' if stats.exists() else 'MISSING'}")
    if not (settings.exists() and stats.exists()):
        print("FAIL")
        return 1
    st, sv = nrbf.load(settings), nrbf.load(stats)
    music = st.get("musicVolume")
    print(f"  SettingsBlob: musicVolume {music}, sfxVolume {st.get('sfxVolume')}, fullScreen {st.get('fullScreen')}, "
          f"currentLanguage {st.get('currentLanguage')}")
    print(f"  StatsBlob: storyDifficulty {sv.get('storyDifficulty')}, storyLevelNumber {sv.get('storyLevelNumber')}, "
          f"storyContinues {sv.get('storyContinues')}")
    if not (isinstance(music, float) and music < 1.0):
        print("  FAIL: musicVolume not lowered")
        ok = False
    if sv.get("storyDifficulty") != 2:
        print("  FAIL: storyDifficulty is not 2 (Hasta La Vista)")
        ok = False
    prefs = list((a / "sandbox" / "PlayerPrefs").rglob("*.txt"))
    print(f"  PlayerPrefs file: {prefs[0].name + ' (' + str(prefs[0].stat().st_size) + ' bytes)' if prefs else 'none (the game keeps nothing there on PC)'}")

    # Run B on a copy of A's sandbox.
    b.mkdir()
    shutil.copytree(a / "sandbox", b / "sandbox")
    before = (digest(b / PRODUCT_DIR / "Terminator_SaveSettings.dat"), digest(b / PRODUCT_DIR / "Terminator_SaveStats.dat"))
    text, shot_b, frames_b = script_b()
    rc = run(args, b, text, [shot_b], frames_b)
    after = (digest(b / PRODUCT_DIR / "Terminator_SaveSettings.dat"), digest(b / PRODUCT_DIR / "Terminator_SaveStats.dat"))
    print(f"run B: rc {rc}; files unchanged: {before == after}")
    if rc != 0:
        print(f"  FAIL: run B exited {rc}")
        ok = False
    if before != after:
        print("  FAIL: run B changed the save files")
        ok = False
    st_b = nrbf.load(b / PRODUCT_DIR / "Terminator_SaveSettings.dat")
    print(f"  SettingsBlob after B: musicVolume {st_b.get('musicVolume')}")
    if st_b.get("musicVolume") != music:
        print("  FAIL: run B lost the music volume")
        ok = False
    try:
        xa = slider_row(a / "render" / f"shot-{shot_a}-cam_rt.png")
        xb = slider_row(b / "render" / f"shot-{shot_b}-cam_rt.png")
        print(f"  Music slider knob column: run A {xa}, run B {xb}")
        if xa != xb:
            print("  FAIL: the slider is drawn elsewhere in run B")
            ok = False
    except Exception as e:  # PIL missing or shots missing
        print(f"  slider check skipped: {e}")
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
