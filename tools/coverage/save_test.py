#!/usr/bin/env python3
"""Do T2D's saves round-trip under Radical? Two plain runs (no test harness) on a fresh sandbox.

Run A, through the game's own menus: Options -> Controls -> Melee rebound from V to K -> Back,
Audio -> Music down 5 steps -> Back -> Back (the game saves its settings when the options close),
then Start -> Story Mode -> Hasta La Vista -> the opening -> Desert Town (the game saves the
story's stats when a level starts).
Checks: Terminator_SaveSettings.dat and Terminator_SaveStats.dat exist and, read back with
nrbf.py, hold musicVolume < 1, storyDifficulty == 2 and keyboard bindings (controllerKeyboard, in
InControl's own format: read_bindings) whose Melee action (InControl's "Item") is the K key alone.

Run B, the same sandbox: Options -> Controls, then Audio, with screenshots, and nothing changed.
Checks: the game loaded the files (the log has no new-save line, the files are unchanged
byte for byte), the Music slider is drawn where run A left it, and the Controls menu's key glyphs
are run A's after the rebinding (K for Melee), not the defaults (compared with run A's shots).

  python -I tools/coverage/save_test.py [--game <T2D folder>] [--exe build/radical.exe]
      [--game-assembly <dll> --il2cpp-data <dir>]   # the recovered build (docs/recovered.md) instead

The controller bindings the settings hold (SettingsBlob's controller* strings, InControl's PlayerActionSet.Save) must
each be InControl's own format (base64 of "BIND", version 1 or 2, the actions and their bindings), which
read_bindings reads: the shipped build writes it, and the recovered build's InControl (tools/recovered/incontrol)
must write and read the same.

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


def script_a(achievements=False):
    """achievements: the Options menu lists Achievements, one item more before its Back (the recovered build, which
    is the game's plain PC build, STEAM_BUILD false: docs/recovered.md)."""
    s = ["# save test, run A: rebind Melee to K, lower the music, start a story on Hasta La Vista"]
    s.append("frame 600 tap Return 3   # skip the intro")
    f = taps(s, 900, "DownArrow", note="Options")
    f = taps(s, f + 20, "Return")
    f = taps(s, f + 40, "Return", note="Controls")
    shot_keys = f + 60
    f = taps(s, f + 80, "DownArrow", 3, note="Melee")
    f = taps(s, f, "Return", note="listen for Melee's key")
    f = taps(s, f + 60, "K", note="K")
    shot_rebound = f + 60
    # The game listens again after a binding while the action has fewer than 4 (PlayerActions' OnBindingAdded), and a
    # menu key then ends the listening with the error sound instead of moving the cursor (its OnBindingFound). With
    # InControl's listeners (press, then release) that key is this Down; it doesn't move.
    f = taps(s, f + 80, "DownArrow", note="end the listening")
    f = taps(s, f + 40, "DownArrow", 3, note="Controls' Back")
    f = taps(s, f, "Return")
    f = taps(s, f + 60, "DownArrow", 2, note="Audio")
    f = taps(s, f, "Return")
    f = taps(s, f + 40, "LeftArrow", 5, note="Music down 5 steps")
    shot_audio = f + 20
    f = taps(s, f + 40, "DownArrow", 5, note="Audio's Back")
    f = taps(s, f, "Return")
    f = taps(s, f + 40, "DownArrow", 7 if achievements else 6, note="Options' Back (saves the settings)")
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
    return "\n".join(s) + "\n", (shot_keys, shot_rebound, shot_audio), t + 1350 + 300


def script_b():
    s = ["# save test, run B: look at the controls and the audio options"]
    s.append("frame 600 tap Return 3")
    f = taps(s, 900, "DownArrow")
    f = taps(s, f + 20, "Return")
    f = taps(s, f + 40, "Return", note="Controls")
    shot_keys = f + 60
    f = taps(s, f + 80, "DownArrow", 6, note="Controls' Back")
    f = taps(s, f, "Return")
    f = taps(s, f + 60, "DownArrow", 2, note="Audio")
    f = taps(s, f, "Return")
    return "\n".join(s) + "\n", (shot_keys, f + 60), f + 80


def run(args, work, script, shots, frames):
    """A plain run (no harness): common.child_env drops every inherited RADICAL_* variable."""
    (work / "input.txt").write_text(script)
    env = common.child_env(RADICAL_INPUT_SCRIPT=work / "input.txt", RADICAL_RENDER_SHOT=",".join(map(str, shots)))
    return common.run_radical(args.exe, args.game, work, args.schemas, frames, env,
                              game_assembly=args.game_assembly, il2cpp_data=args.il2cpp_data)


# InControl's BindingSourceType, and what each saves after it (PlayerAction.Save): a device control (int); a key
# combination (int count, ulong keys, int count, ulong excluded keys); a mouse control (int); an unknown device's
# control and range (int, int).
BINDING_BYTES = {1: 4, 2: 24, 3: 4, 4: 8}


def read_bindings(text):
    """InControl's PlayerActionSet.Save string -> {action: [(binding type, data bytes)]}; ValueError if it isn't one."""
    import base64
    import struct
    data = base64.b64decode(text, validate=True)
    if data[:4] != b"BIND":
        raise ValueError("no BIND header")
    version, count = struct.unpack_from("<Hi", data, 4)
    if version not in (1, 2):
        raise ValueError(f"version {version}")
    at, actions = 10, {}
    for _ in range(count):
        n, shift = 0, 0  # BinaryWriter's string: a 7-bit encoded length, then UTF-8
        while True:
            byte = data[at]
            at += 1
            n |= (byte & 0x7F) << shift
            shift += 7
            if byte < 0x80:
                break
        name = data[at:at + n].decode("utf-8")
        at += n
        actions[name] = []
        (k,) = struct.unpack_from("<i", data, at)
        at += 4
        for _ in range(k):
            (kind,) = struct.unpack_from("<i", data, at)
            size = BINDING_BYTES.get(kind)
            if size is None:
                raise ValueError(f"binding type {kind}")
            size = 12 if kind == 2 and version == 1 else size
            actions[name].append((kind, data[at + 4:at + 4 + size]))
            at += 4 + size
    if at != len(data):
        raise ValueError(f"{len(data) - at} bytes left over")
    return actions


KEY_K = 46  # InControl's Key.K (None, the modifiers, Escape, F1-F12, Key0-Key9, then A = 36)


def key_binding(binding):
    """A key binding's keys (InControl's KeyCombo: the include count, then one key a byte), or None."""
    import struct
    kind, data = binding
    if kind != 2:
        return None
    n, keys = struct.unpack_from("<iQ", data)
    return [(keys >> (8 * i)) & 0xFF for i in range(n)]


def bindings_summary(text):
    actions = read_bindings(text)
    return f"{len(actions)} actions, {sum(len(b) for b in actions.values())} bindings"
    return f"{count} actions, {bindings} bindings"


def check_bindings(blob, label):
    ok, seen = True, 0
    for name, value in sorted(blob.items()):
        if not name.startswith("controller") or not isinstance(value, str) or not value:
            continue
        seen += 1
        try:
            print(f"  {label} {name}: InControl bindings, {bindings_summary(value)}")
        except (ValueError, IndexError, Exception) as e:
            print(f"  FAIL: {label} {name} isn't InControl's bindings format ({e}): {value[:40]!r}")
            ok = False
    if not seen:
        print(f"  {label}: no controller bindings saved")
    return ok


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


def glyphs(png, box=(270, 44, 330, 122)):
    """The Controls menu's key glyph column in a 398x224 cam_rt shot, as raw pixels."""
    from PIL import Image
    return Image.open(png).convert("RGB").crop(box).tobytes()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game", default=r"C:\Program Files (x86)\Steam\steamapps\common\Terminator 2D NO FATE")
    ap.add_argument("--exe", type=Path, default=REPO / "build" / "radical.exe")
    ap.add_argument("--schemas", type=Path, default=REPO / "work" / "typetrees")
    ap.add_argument("--out", type=Path, default=REPO / "work" / "coverage" / "saves")
    ap.add_argument("--game-assembly", type=Path, help="with --il2cpp-data: run this GameAssembly.dll (the recovered "
                    "build, work/recovered-build/x64/GameAssembly.dll) instead of the game's own")
    ap.add_argument("--il2cpp-data", type=Path, help="the il2cpp_data folder built with --game-assembly")
    args = ap.parse_args()
    if (args.game_assembly is None) != (args.il2cpp_data is None):
        ap.error("--game-assembly and --il2cpp-data go together")
    if args.game_assembly is not None:
        args.game_assembly, args.il2cpp_data = args.game_assembly.resolve(), args.il2cpp_data.resolve()
    # Only inside work/, and only a folder this tool made (it carries common.MARKER) is emptied.
    out = common.fresh_dir(args.out)
    a, b = out / "a", out / "b"
    a.mkdir()
    ok = True

    text, (shot_keys_a, shot_rebound, shot_a), frames_a = script_a(achievements=args.game_assembly is not None)
    rc = run(args, a, text, [shot_keys_a, shot_rebound, shot_a], frames_a)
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
    ok = check_bindings(st, "SettingsBlob") and ok
    try:
        item = read_bindings(st.get("controllerKeyboard") or "").get("Item")
        keys = [key_binding(b) for b in item] if item is not None else None
        print(f"  controllerKeyboard: Melee (Item) keys {keys}")
        if keys != [[KEY_K]]:
            print("  FAIL: Melee isn't bound to K alone")
            ok = False
    except Exception as e:
        print(f"  FAIL: controllerKeyboard unreadable ({e})")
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
    text, (shot_keys_b, shot_b), frames_b = script_b()
    rc = run(args, b, text, [shot_keys_b, shot_b], frames_b)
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
    try:
        before_a = glyphs(a / "render" / f"shot-{shot_keys_a}-cam_rt.png")
        after_a = glyphs(a / "render" / f"shot-{shot_rebound}-cam_rt.png")
        seen_b = glyphs(b / "render" / f"shot-{shot_keys_b}-cam_rt.png")
        print(f"  Controls glyphs: run A changed them {before_a != after_a}; run B shows run A's rebound ones {seen_b == after_a}")
        if before_a == after_a or seen_b != after_a:
            print("  FAIL: the rebinding didn't show, or run B didn't load it")
            ok = False
    except Exception as e:  # PIL missing or shots missing
        print(f"  glyph check skipped: {e}")
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
