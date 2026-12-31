"""Build and run Radical's Windows engine tests, or rerun selected Unity cases."""

import argparse
import json
import os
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
    result = subprocess.run(command, cwd=ROOT, creationflags=getattr(subprocess, "IDLE_PRIORITY_CLASS", 0))
    if result.returncode:
        raise SystemExit(result.returncode)


def configure():
    dn = Path(os.environ.get("RADICAL_DN2CPP_ROOT") or ROOT / "work/dn2cpp").resolve()
    if not (dn / "runtime/core/dn2cpp.h").is_file() and not os.environ.get("RADICAL_DN2CPP_ROOT"):
        common = subprocess.check_output(["git", "rev-parse", "--path-format=absolute", "--git-common-dir"],
                                         cwd=ROOT, text=True).strip()
        dn = Path(common).parent / "work/dn2cpp"
    options = ["RADICAL_PHYSICS3D:BOOL=ON", "RADICAL_NAVMESH:BOOL=ON", "RADICAL_ENGINE_GATE:BOOL=ON",
               f"RADICAL_TEST_PYTHON:FILEPATH={Path(sys.executable).as_posix()}",
               f"RADICAL_TEST_DN2CPP_ROOT:PATH={dn.as_posix()}"]
    cache = BUILD / "CMakeCache.txt"
    if (BUILD / "build.ninja").is_file() and cache.is_file() and set(options) <= set(cache.read_text().splitlines()):
        return
    run("cmake", "-G", "Ninja", "-S", ROOT, "-B", BUILD, *("-D" + opt for opt in options))


def test_engine(names):
    start = time.monotonic()
    suites = select(names)
    configure()
    target = ["--target", "radical"] if names else []
    run("cmake", "--build", BUILD, "--parallel", "6", *target)
    built = time.monotonic()
    if not names:
        run("ctest", "--test-dir", BUILD, "-L", "^engine$", "--parallel", "6", "--output-on-failure", "--no-tests=error")
    for flags, cases in suites:
        run(*CONFORMANCE, "check", *flags)
        run(*CONFORMANCE, "test", *cases, "--strict", "--jobs", "8", "--radical-exe", BUILD / "radical.exe", *flags)
    print(f"Passed (build {built - start:.1f}s, tests {time.monotonic() - built:.1f}s)")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("names", nargs="*", help="case IDs or probe names (case IDs take precedence, default: all tests)")
    names = parser.parse_args(argv).names
    BUILD.mkdir(exist_ok=True)
    with (BUILD / "test.lock").open("a+b") as lock:
        if os.name == "nt":
            import msvcrt
            try:
                msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
            except OSError:
                parser.error("another engine test is running in this checkout")
        test_engine(names)


if __name__ == "__main__":
    main()
