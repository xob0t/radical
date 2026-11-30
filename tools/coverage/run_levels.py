#!/usr/bin/env python3
"""Level coverage for T2D under Radical: reach each of the 19 levels, play it by script, and
summarise what the run logged (exceptions, icall stubs, warnings, frame CPU time, memory, audio).

How a level is reached (see docs/coverage.md):
  1. `make-save` (once): a sandbox save in which every level counts as completed, written by the
     game's own save code. The TEST-ONLY call harness (RADICAL_TEST_CALLS, runtime/player/
     test_calls.h) calls SaveStats.setHighestRankThisLevel(d, level, 5) for every difficulty and
     level, SaveStats.setCheatsUnlocked(true) (the flag the game's own menu cheat code sets), then
     SaveStats.saveStats(). Nothing else uses the harness.
  2. Each level run is a plain run with an input script and no harness: title -> Options -> the
     game's Cheat Menu (Infinite Health and Infinite Time on) -> Start -> Select Mode -> Level
     Training -> No Problemo -> the level select, Right/Left to the level -> its briefing -> play.
     Level Training is the game's own level select; it lets you start any level you have completed.

Every run is deterministic (RADICAL_FIXED_DT=1), hidden (RADICAL_WINDOW=hidden) and records its
audio to a WAV under the run's work folder (never the speakers). Each level gets its own --work
folder under <out>/<NN-slug>/ with a fresh copy of the save's sandbox; the game folder is only read.

  python -I tools/coverage/run_levels.py --game "<T2D folder>" make-save
  python -I tools/coverage/run_levels.py --game "<T2D folder>" run [--levels 0,3,18] [--play-frames 7200]
  python -I tools/coverage/run_levels.py summary          # table from the last runs' results

--game-assembly <dll> --il2cpp-data <dir> (with make-save and run) runs the build of the game's code from recovered
IL (tools/recovered/build.py, docs/recovered.md) instead of the game's own GameAssembly.dll.

Outputs (all under work/, never committed): <out>/<NN-slug>/run/{radical.log,icall-report.txt},
<out>/<NN-slug>/render/shot-*.png, <out>/<NN-slug>/result.json and <out>/summary.md. --out must be
inside the repo's work/ folder, and only folders this tool created (they carry common.MARKER) are
ever deleted. Child processes get a clean environment (common.child_env): the harness variable
reaches make-save only. Exit code: 0 if every child exited 0 (and make-save wrote its save), else 1.
"""

import argparse
import json
import math
import re
import shutil
import statistics
import struct
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402

REPO = Path(__file__).resolve().parents[2]
SAVE_CLASS = "com.bitmapbureau.terminator.savedata.SaveStats"

# Level Training's list, in its order: Game.initGame(5) sets Game.levelIDs to this (story order).
# Names are the game's level names (Script.levelName text) as the level select shows them.
LEVELS = [
    (11, "Desert Town"),
    (13, "Cyberdyne Research"),
    (12, "Cyberdyne Factory"),
    (0, "Future War 1"),
    (4, "Future War 2"),
    (1, "Biker Bar"),
    (2, "Truck Chase"),
    (3, "Hospital"),
    (5, "Cyberdyne HQ (level 5)"),
    (6, "Cyberdyne HQ (level 6)"),
    (7, "Cyberdyne HQ (level 7)"),
    (8, "Freeway Chase"),
    (9, "Steel Mill"),
    (14, "Police Station"),
    (15, "Future War 4"),
    (10, "Future War 3"),
    (16, "Future War 1 (story)"),
    (17, "Future War 2 (story)"),
    (18, "Future War 3 (story)"),
]


def slug(pos):
    level_id, name = LEVELS[pos]
    s = re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-")
    return f"{pos:02d}-L{level_id:02d}-{s}"


# --- input scripts --------------------------------------------------------------------------


class Script:
    def __init__(self):
        self.lines = []

    def tap(self, frame, key, hold=3, note=""):
        self.lines.append(f"frame {frame} tap {key} {hold}" + (f"   # {note}" if note else ""))

    def down(self, frame, key):
        self.lines.append(f"frame {frame} down {key}")

    def up(self, frame, key):
        self.lines.append(f"frame {frame} up {key}")

    def text(self):
        return "\n".join(self.lines) + "\n"


def level_script(pos, play_frames, achievements=False):
    """Returns (script text, frame the level starts playing, last frame). achievements: the Options menu lists the
    game's own Achievements, one item before Language and the Cheat Menu. The recovered build does (it is the game's
    plain PC build, STEAM_BUILD false: docs/recovered.md); the shipped Steam build hides it."""
    s = Script()
    s.lines.append(f"# Coverage: Level Training position {pos}, {LEVELS[pos][1]} (level {LEVELS[pos][0]})")
    s.tap(600, "Return", note="skip the intro to the title menu")
    s.tap(900, "DownArrow", note="Options")
    s.tap(940, "Return")
    f = 1000
    for _ in range(8 if achievements else 7):
        s.tap(f, "DownArrow", note="down to Cheat Menu")
        f += 20
    s.tap(f, "Return", note="Cheat Menu"); f += 60
    s.tap(f, "RightArrow", note="Infinite Health on"); f += 40
    for _ in range(3):
        s.tap(f, "DownArrow"); f += 20
    s.tap(f, "RightArrow", note="Infinite Time on"); f += 40
    s.tap(f, "DownArrow", note="Back"); f += 20
    s.tap(f, "Return"); f += 60
    s.tap(f, "DownArrow", note="Options' Back"); f += 20
    s.tap(f, "Return"); f += 80
    s.tap(f, "UpArrow", note="Start"); f += 20
    s.tap(f, "Return", note="Select Mode"); f += 100
    for _ in range(5):
        s.tap(f, "DownArrow", note="down to Level Training"); f += 25
    s.tap(f, "Return", note="Level Training -> Difficulty"); f += 100
    s.tap(f, "Return", note="No Problemo -> the level select"); f += 300
    # Right wraps forward, Left from the first level to the last.
    if pos <= len(LEVELS) // 2:
        moves = [("RightArrow", pos)]
    else:
        moves = [("LeftArrow", len(LEVELS) - pos)]
    for key, n in moves:
        for _ in range(n):
            s.tap(f, key, note="next level"); f += 40
    s.tap(f, "Return", note="choose the level -> briefing"); f += 550
    s.tap(f, "Return", note="briefing: start"); f += 150
    start = f
    # Play, in 600-frame cycles (frame offsets in the cycle):
    #   0-240    hold Right; fire (Z) from 100 on (melee levels root the player while attacking);
    #            jump (X) every 45 frames; Up + jump at 40, 104, 170, 220 (onto a ledge)
    #   240-300  Space twice (opens doors: "OPEN [SPC]")
    #   300-330  walk Left, firing; 330-360 stand, firing
    #   360-480  hold Up (climbs a ladder; aims up elsewhere), firing, jumping at 380 and 430
    #   480-600  hold Right, firing half as often
    #   Down + jump at 560 (drops through a platform)
    end = start + play_frames
    held = None

    def hold(t, key):
        nonlocal held
        if held != key:
            if held:
                s.up(t, held)
            if key:
                s.down(t, key)
            held = key

    for c0 in range(start, end, 600):
        hold(c0, "RightArrow")
        for k in range(0, 240, 8):
            if c0 + k >= end:
                break
            if k >= 100:
                s.tap(c0 + k, "Z", 2)
            if k % 45 == 0:
                s.tap(c0 + k + 1, "X", 4)
        for k in (40, 104, 170, 220):
            if c0 + k + 7 < end:
                s.tap(c0 + k, "UpArrow", 14)
                s.tap(c0 + k + 3, "X", 4)
        for k in (250, 280):
            if c0 + k < end:
                s.tap(c0 + k, "Space", 3)
        if c0 + 300 < end:
            hold(c0 + 300, "LeftArrow")
        if c0 + 330 < end:
            hold(c0 + 330, None)
        if c0 + 360 < end:
            hold(c0 + 360, "UpArrow")
        for k in (380, 430):
            if c0 + k < end:
                s.tap(c0 + k, "X", 4)  # jump with Up held
        if c0 + 480 < end:
            hold(c0 + 480, "RightArrow")
        for k in range(300, 600, 8):
            if c0 + k < end and (k < 480 or k % 16 == 0):
                s.tap(c0 + k, "Z", 2)
        for k in (560,):
            if c0 + k + 3 < end:
                s.tap(c0 + k, "DownArrow", 12)
                s.tap(c0 + k + 3, "X", 4)
    hold(end, None)
    return s.text(), start, end


# --- running ------------------------------------------------------------------------------------


def run_radical(args, work, frames, env):
    t0 = time.time()
    rc = common.run_radical(args.exe, args.game, work, args.schemas, frames, env,
                            game_assembly=args.game_assembly, il2cpp_data=args.il2cpp_data)
    return rc, time.time() - t0


def make_save(args):
    save = common.fresh_dir(args.out / "save")
    calls = ["# TEST-ONLY: every level completed (rank 5) on every difficulty, cheats unlocked,",
             "# written by the game's own SaveStats code (the harness's allowlist)."]
    for d in range(4):
        for level_id in range(19):
            calls.append(f"frame 30 call {SAVE_CLASS} setHighestRankThisLevel {d} {level_id} 5 false")
    calls.append(f"frame 30 call {SAVE_CLASS} setCheatsUnlocked true false")
    calls.append(f"frame 31 call {SAVE_CLASS} saveStats")
    (save / "unlock-calls.txt").write_text("\n".join(calls) + "\n")
    env = common.child_env(RADICAL_TEST_CALLS=save / "unlock-calls.txt")
    rc, secs = run_radical(args, save, 40, env)
    stats = list((save / "sandbox").rglob("Terminator_SaveStats.dat"))
    print(f"make-save: rc {rc}, {secs:.1f} s, save: {stats[0] if stats else 'MISSING'}")
    return 0 if rc == 0 and stats else 1


def run_level(args, pos):
    src = args.out / "save" / "sandbox"
    if not src.exists():
        sys.exit("no save: run make-save first")
    d = common.fresh_dir(args.out / slug(pos))
    shutil.copytree(src, d / "sandbox")
    text, start, end = level_script(pos, args.play_frames, achievements=args.game_assembly is not None)
    (d / "input.txt").write_text(text)
    frames = end + 60
    if args.shot_every > 0:
        shots = list(range(start + args.shot_every, end, args.shot_every))
    else:
        shots = [start + k for k in (60, 600, 1500, 3000, 4500, 6000, 9000, 12000, 15000) if start + k < end]
    shots.append(end)
    wav = d / "audio.wav"
    # A plain run: common.child_env drops RADICAL_TEST_CALLS and every other inherited RADICAL_*.
    env = common.child_env(RADICAL_INPUT_SCRIPT=d / "input.txt",
                           RADICAL_RENDER_SHOT=",".join(str(x) for x in [start - 200] + shots),
                           RADICAL_AUDIO=f"wav:{wav}")
    rc, secs = run_radical(args, d, frames, env)
    result = analyse(d, start, end, rc, secs, wav)
    result.update({"pos": pos, "level_id": LEVELS[pos][0], "name": LEVELS[pos][1], "shots": shots})
    if wav.exists() and not args.keep_wav:
        wav.unlink()
    (d / "result.json").write_text(json.dumps(result, indent=1))
    print(f"{slug(pos)}: rc {rc}, {secs:.1f} s, exceptions {len(result['exceptions'])}, "
          f"stubs in level {len(result['stubs_in_level'])}, work p50 {result['work_p50']} p99 {result['work_p99']} ms, "
          f"private max {result['private_max_mib']} MiB")
    return result


# --- analysis -----------------------------------------------------------------------------------

STATS_RE = re.compile(r"^I stats\s+frames (\d+)-(\d+): work p50 ([\d.]+) p99 ([\d.]+) max ([\d.]+) ms")
# A figure the host couldn't read is "unavailable"; such samples are skipped for that figure.
FIG = r"([\d.]+ MiB|unavailable)"
MEM_RE = re.compile(r"^I mem\s+frame (\d+): private " + FIG + r", working set " + FIG + r", GC heap " + FIG +
                    r" \(used " + FIG + r"\); objects (\d+): (.*?); Texture2D ([\d.]+) MiB CPU \+ ([\d.]+) MiB device, "
                    r"RenderTexture ([\d.]+) MiB device, Mesh ([\d.]+) MiB CPU \+ ([\d.]+) MiB device")


def figure_max(mems, group):
    """The largest figure in a group of MEM_RE matches, skipping "unavailable" samples; None if none."""
    values = [float(m.group(group).split()[0]) for m in mems if m.group(group) != "unavailable"]
    return max(values) if values else None


def parse_report(path):
    text = path.read_text(encoding="utf-8", errors="replace") if path.exists() else ""
    icalls = []
    m = re.search(r"Icalls called, in first-call order.*?\n(.*?)\nManaged exceptions", text, re.S)
    if m:
        rows = m.group(1).splitlines()
        for i, row in enumerate(rows):
            r = re.match(r"\s*(\d+)\s+(impl|STUB\+o|STUB|il2cpp)\s+(\d+)\s+(\S.*)$", row)
            if not r:
                continue
            phase = rows[i + 1] if i + 1 < len(rows) else ""
            fm = re.search(r"\[frame (\d+)", phase)
            stack = []
            for nxt in rows[i + 2:i + 8]:
                if nxt.strip().startswith("at "):
                    stack.append(nxt.strip()[3:])
                else:
                    break
            icalls.append({"kind": r.group(2), "calls": int(r.group(3)), "name": r.group(4).strip(),
                           "first_frame": int(fm.group(1)) if fm else -1, "stack": stack[:3]})
    exceptions = []
    m = re.search(r"Managed exceptions \((\d+) distinct\)\n-+\n(.*?)\nAll bound icalls", text, re.S)
    if m:
        for block in re.split(r"\n(?=x\d+ first in )", m.group(2).strip()):
            if not block.strip():
                continue
            lines = block.splitlines()
            head = re.match(r"x(\d+) first in (.*?) \[(.*)\]", lines[0])
            fm = re.search(r"frame (\d+)", lines[0])
            exceptions.append({"count": int(head.group(1)) if head else 0,
                               "where": head.group(2) if head else lines[0],
                               "first_frame": int(fm.group(1)) if fm else -1,
                               "message": lines[1].strip() if len(lines) > 1 else "",
                               "stack": [ln.strip() for ln in lines[2:8] if ln.strip()]})
    frames_done = re.search(r"Frames completed: (\d+)", text)
    crash = "NATIVE CRASH" in text
    return icalls, exceptions, int(frames_done.group(1)) if frames_done else 0, crash


def normalise(msg):
    msg = re.sub(r"0x[0-9a-fA-F]+", "0x?", msg)
    msg = re.sub(r"\b\d+(\.\d+)?\b", "N", msg)
    return msg


def wav_levels(path):
    """Per-second RMS (dBFS) and peak of a float32 or PCM16 WAV; None if missing."""
    if not path.exists():
        return None
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"RIFF":
        return None
    pos, fmt, samples = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            fmt = struct.unpack_from("<HHIIHH", body)
        elif cid == b"data":
            samples = body
        pos += 8 + size + (size & 1)
    if not fmt or samples is None:
        return None
    tag, ch, rate, _, _, bits = fmt
    import array
    if bits == 32:
        a = array.array("f")
    else:
        a = array.array("h")
    a.frombytes(samples[:len(samples) - len(samples) % a.itemsize])
    scale = 1.0 if bits == 32 else 32768.0
    per = rate * ch
    secs = []
    peak_all, clipped = 0.0, 0
    for i in range(0, len(a), per):
        chunk = a[i:i + per]
        if not chunk:
            break
        sq = sum((x / scale) ** 2 for x in chunk[::7]) / max(1, len(chunk[::7]))
        pk = max(abs(x) for x in chunk) / scale
        clipped += sum(1 for x in chunk[::7] if abs(x) / scale >= 0.999)
        peak_all = max(peak_all, pk)
        secs.append(round(10 * math.log10(sq) if sq > 0 else -120.0, 1))
    return {"seconds": len(secs), "rms_db": secs, "peak": round(peak_all, 3), "clipped_samples_sampled": clipped}


def analyse(d, start, end, rc, secs, wav):
    log = (d / "run" / "radical.log").read_text(encoding="utf-8", errors="replace") if (d / "run" / "radical.log").exists() else ""
    icalls, exceptions, frames_done, crash = parse_report(d / "run" / "icall-report.txt")
    stubs = [i for i in icalls if i["kind"].startswith("STUB")]
    stubs_in_level = [i for i in stubs if i["first_frame"] >= start]
    windows, mems = [], []
    warn = {}
    for line in log.splitlines():
        m = STATS_RE.match(line)
        if m:
            windows.append(tuple(float(x) for x in m.groups()))
            continue
        m = MEM_RE.match(line)
        if m:
            mems.append(m)
            continue
        if line.startswith(("W ", "E ")) and "matches no metadata method" not in line:
            key = line[:2] + normalise(line[2:].strip())[:220]
            warn[key] = warn.get(key, 0) + 1
    level_windows = [w for w in windows if w[0] >= start and w[1] <= end]
    level_mems = [m for m in mems if start <= int(m.group(1)) <= end]
    obj = {}
    if level_mems:
        for part in level_mems[-1].group(7).split(", "):
            k, _, v = part.rpartition(" ")
            obj[k] = int(v)
    audio = wav_levels(wav)
    level_audio = None
    if audio:
        s0, s1 = int(start / 60), int(end / 60)
        rms = audio["rms_db"][s0:s1]
        if rms:
            level_audio = {"rms_db_median": round(statistics.median(rms), 1), "rms_db_min": min(rms), "rms_db_max": max(rms),
                           "silent_seconds": sum(1 for x in rms if x < -60), "seconds": len(rms),
                           "peak": audio["peak"], "clipped_samples_sampled": audio["clipped_samples_sampled"]}
    return {
        "rc": rc, "seconds": round(secs, 1), "frames_done": frames_done, "crash": crash,
        "level_start": start, "level_end": end,
        "exceptions": exceptions,
        "stubs_all": [{"name": s["name"], "calls": s["calls"], "first_frame": s["first_frame"]} for s in stubs],
        "stubs_in_level": stubs_in_level,
        "warnings": sorted(([k, v] for k, v in warn.items()), key=lambda kv: -kv[1]),
        "work_p50": round(statistics.median(w[2] for w in level_windows), 2) if level_windows else None,
        "work_p99": round(max(w[3] for w in level_windows), 2) if level_windows else None,
        "work_max": round(max(w[4] for w in level_windows), 2) if level_windows else None,
        "private_max_mib": figure_max(level_mems, 2),
        "working_set_max_mib": figure_max(level_mems, 3),
        "gc_heap_max_mib": figure_max(level_mems, 4),
        "gc_used_max_mib": figure_max(level_mems, 5),
        "mem_samples_unavailable": sum(1 for m in level_mems if "unavailable" in m.group(0)),
        "objects_end": obj,
        "tex2d_device_mib": float(level_mems[-1].group(9)) if level_mems else None,
        "rt_device_mib": float(level_mems[-1].group(10)) if level_mems else None,
        "mesh_cpu_mib": float(level_mems[-1].group(11)) if level_mems else None,
        "audio": level_audio,
    }


def summary(args):
    rows = []
    for pos in range(len(LEVELS)):
        p = args.out / slug(pos) / "result.json"
        if p.exists():
            rows.append(json.loads(p.read_text()))
    out = ["| # | Level (id) | rc | Exceptions | Stubs in level | Work p50 / p99 / max (ms) | Private max (MiB) | "
           "GC heap / used (MiB) | Mesh / Tex2D / RT / Material | Audio RMS median (dB), silent s |",
           "|---|---|---|---|---|---|---|---|---|---|"]
    for r in rows:
        o = r.get("objects_end", {})
        a = r.get("audio") or {}
        exc = sum(e["count"] for e in r["exceptions"])
        out.append(f"| {r['pos']} | {r['name']} ({r['level_id']}) | {r['rc']}{' CRASH' if r['crash'] else ''} | "
                   f"{len(r['exceptions'])} distinct, {exc} total | {len(r['stubs_in_level'])} | "
                   f"{r['work_p50']} / {r['work_p99']} / {r['work_max']} | {r['private_max_mib']} | "
                   f"{r['gc_heap_max_mib']} / {r['gc_used_max_mib']} | "
                   f"{o.get('Mesh', '?')} / {o.get('Texture2D', '?')} / {o.get('RenderTexture', '?')} / {o.get('Material', '?')} | "
                   f"{a.get('rms_db_median', '?')}, {a.get('silent_seconds', '?')} |")
    text = "\n".join(out) + "\n"
    (args.out / "summary.md").write_text(text)
    print(text)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game", default=r"C:\Program Files (x86)\Steam\steamapps\common\Terminator 2D NO FATE")
    ap.add_argument("--exe", type=Path, default=REPO / "build" / "radical.exe")
    ap.add_argument("--schemas", type=Path, default=REPO / "work" / "typetrees")
    ap.add_argument("--out", type=Path, default=REPO / "work" / "coverage")
    ap.add_argument("command", choices=["make-save", "run", "summary"])
    ap.add_argument("--levels", default="all", help="Level Training positions, e.g. 0,3,18 (default all)")
    ap.add_argument("--play-frames", type=int, default=7200, help="frames of scripted play per level")
    ap.add_argument("--keep-wav", action="store_true")
    ap.add_argument("--shot-every", type=int, default=0,
                    help="screenshot every N frames of play (default: the fixed list of 10)")
    ap.add_argument("--game-assembly", type=Path, help="with --il2cpp-data: run this GameAssembly.dll (the recovered "
                    "build, work/recovered-build/x64/GameAssembly.dll) instead of the game's own")
    ap.add_argument("--il2cpp-data", type=Path, help="the il2cpp_data folder built with --game-assembly")
    args = ap.parse_args()
    if (args.game_assembly is None) != (args.il2cpp_data is None):
        ap.error("--game-assembly and --il2cpp-data go together")
    if args.game_assembly is not None:
        args.game_assembly, args.il2cpp_data = args.game_assembly.resolve(), args.il2cpp_data.resolve()
    args.out = common.output_dir(args.out)
    args.exe = args.exe.resolve()
    args.schemas = args.schemas.resolve()
    if args.command == "make-save":
        return make_save(args)
    if args.command == "summary":
        summary(args)
        return 0
    positions = range(len(LEVELS)) if args.levels == "all" else [int(x) for x in args.levels.split(",")]
    failed = []
    for pos in positions:
        r = run_level(args, pos)
        if r["rc"] != 0:
            failed.append(f"{slug(pos)} (rc {r['rc']})")
    summary(args)
    if failed:
        print("FAILED: " + ", ".join(failed))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
