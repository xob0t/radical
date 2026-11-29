#!/usr/bin/env python3
"""Checks the TEST-ONLY call harness's guards end to end: call files it must refuse (exit 2 before
the first frame) and one it must run (the save gets written).

  python -I tools/coverage/harness_cases.py [--game <T2D folder>] [--exe build/radical.exe]

The sandbox check itself (paths outside <work>/sandbox, '..' escapes, a sandbox outside --work) is
covered by `radical.exe --probe testcalls`: a real run always puts its sandbox inside --work, so it
can't be made to fail from outside. Output goes to work/coverage/harness-cases.
"""

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402

SS = "com.bitmapbureau.terminator.savedata.SaveStats"
CASES = {
    "not-allowlisted": "frame 30 call UnityEngine.Application Quit\n",
    "not-allowlisted-savestats": f"frame 30 call {SS} initStats\n",
    "wrong-signature": f"frame 30 call {SS} setCheatsUnlocked 1 false\n",
    "int-out-of-range": f"frame 30 call {SS} setHighestRankThisLevel 0 3000000000 5 false\n",
    "double-arg": f"frame 30 call {SS} setHighestRankThisLevel 0 1e100 5 false\n",
    "frame-overflow": f"frame 99999999999999999999 call {SS} saveStats\n",
    "frame-trailing-text": f"frame 30x call {SS} saveStats\n",
    "frame-negative": f"frame -1 call {SS} saveStats\n",
    "string-arg": f'frame 30 call {SS} saveStats "x"\n',
    "allowed": f"frame 30 call {SS} setCheatsUnlocked true false\nframe 31 call {SS} saveStats\n",
}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game", default=r"C:\Program Files (x86)\Steam\steamapps\common\Terminator 2D NO FATE")
    ap.add_argument("--exe", type=Path, default=common.REPO / "build" / "radical.exe")
    ap.add_argument("--schemas", type=Path, default=common.WORK / "typetrees")
    ap.add_argument("--out", type=Path, default=common.WORK / "coverage" / "harness-cases")
    args = ap.parse_args()
    out = common.fresh_dir(args.out)
    ok = True
    for name, text in CASES.items():
        work = out / name
        work.mkdir()
        (work / "calls.txt").write_text(text)
        rc = common.run_radical(args.exe.resolve(), args.game, work, args.schemas.resolve(), 40,
                                common.child_env(RADICAL_TEST_CALLS=work / "calls.txt"))
        log = (work / "run" / "radical.log").read_text(errors="replace") if (work / "run" / "radical.log").exists() else ""
        why = next((ln[2:].strip() for ln in log.splitlines() if ln.startswith("E test-calls")), "")
        saved = any((work / "sandbox").rglob("Terminator_SaveStats.dat"))
        want = 0 if name == "allowed" else 2
        good = rc == want and (saved if name == "allowed" else not saved)
        ok &= good
        print(f"{'ok ' if good else 'BAD'} {name}: rc {rc} (want {want}){', save written' if saved else ''}")
        if why:
            print(f"      {why[:150]}")
        if "sandbox check passed" not in log:
            print("      BAD: no 'sandbox check passed' line")
            ok = False
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
