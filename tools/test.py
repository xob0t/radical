"""Build and run Radical's Windows engine tests, or rerun selected Unity cases."""

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build-test"
SUITE = ROOT / "tests" / "conformance"
CONFORMANCE = (sys.executable, "-I", ROOT / "tools" / "conformance" / "conformance.py")


def select(names):
    """Resolve selectors before building. An exact case wins over a probe of the same name."""
    suites = [(SUITE / "cases", []), (SUITE / "2020" / "cases", ["--unity-2020"])]
    if not names:
        return [(flags, ["--all"]) for _, flags in suites]

    cases = [{p.stem: p for p in folder.glob("*.json")} for folder, _ in suites]
    probes = set(names).difference(*cases)
    missing = probes.copy()
    selected = []
    for (_, flags), files in zip(suites, cases):
        ids = set(names).intersection(files)
        if probes:
            for case, path in files.items():
                probe = json.loads(path.read_text(encoding="utf-8"))["probe"]
                if probe in probes:
                    ids.add(case)
                    missing.discard(probe)
        if ids:
            selected.append((flags, sorted(ids)))
    if missing:
        raise SystemExit("Unknown case or probe: " + ", ".join(sorted(missing)))
    return selected


def run(*command):
    result = subprocess.run(command, cwd=ROOT, creationflags=getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0))
    if result.returncode:
        raise SystemExit(result.returncode)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("names", nargs="*", help="case IDs or probe names (case IDs take precedence, default: all tests)")
    names = parser.parse_args(argv).names
    start = time.monotonic()
    suites = select(names)
    if not (BUILD / "build.ninja").is_file():
        run("cmake", "-G", "Ninja", "-S", ROOT, "-B", BUILD, "-DRADICAL_PHYSICS3D=ON", "-DRADICAL_NAVMESH=ON")
    target = ["--target", "radical"] if names else []
    run("cmake", "--build", BUILD, "--parallel", "6", *target)
    built = time.monotonic()
    if not names:
        run("ctest", "--test-dir", BUILD, "-L", "^native$", "--parallel", "4", "--output-on-failure", "--no-tests=error")
    for flags, cases in suites:
        run(*CONFORMANCE, "check", *flags)
        run(*CONFORMANCE, "test", *cases, "--strict", "--radical-exe", BUILD / "radical.exe", *flags)
    print(f"Passed (build {built - start:.1f}s, tests {time.monotonic() - built:.1f}s)")


if __name__ == "__main__":
    main()
