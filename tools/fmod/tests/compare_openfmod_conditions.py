"""Opt-in offline differential against boykopovar/OpenFmod v0.1.0. See ../README.md."""

import argparse
import hashlib
import itertools
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_fmod_bank import FMOD_DIR, TESTS_DIR, _find_csc, fb, fr  # noqa: E402


REVISION = "aa87c6a4ee36f502931b71e88e880bc161a7e4e9"
SOURCES = {
    "include/OpenFmod/Studio/Condition.hpp": "e68cbc15f4d77b8cacce7fcac02b00bb2c7f57b446da57da4f1a3edcd6b3eb82",
    "include/OpenFmod/Binary/Reader.hpp": "71f273f76be62d5ee941bf6614cb7f98ff67ec1787d379b7be06e63143df314e",
    "include/OpenFmod/Bank/Identity.hpp": "29934a8874229dc3447d43bf5afe07bb00b37919665122bb3601a50a12a06c01",
    "src/Studio/Condition.cpp": "be34aeaa13041cd4aa0451f490f461c40df59d19541f5534ae0c10092175e37b",
    "src/Binary/Reader.cpp": "55cdfbdd13fb7ed3917500c884c6012b0e7cad5e32fbb947a489fb2bf03cafc8",
}
SLOTS = {n.to_bytes(16, "little"): n - 1 for n in (1, 2)}


def build(checkout, cxx, tmp):
    # Isolate the reviewed files from unrelated headers and upstream build scripts.
    for name, digest in SOURCES.items():
        source = checkout / "core" / name
        contents = source.read_bytes().replace(b"\r\n", b"\n")
        if hashlib.sha256(contents).hexdigest() != digest:
            raise SystemExit(f"{source} does not match OpenFmod {REVISION}")
        (tmp / name).parent.mkdir(parents=True, exist_ok=True)
        (tmp / name).write_bytes(contents)
    csc = _find_csc()
    if csc is None:
        raise SystemExit("C# compiler (csc/mcs) required")
    reference = tmp / "OpenFmodConditions.exe"
    managed = tmp / "ConditionProbe.exe"
    subprocess.run([cxx, "-std=c++17", "-I", tmp / "include", TESTS_DIR / "OpenFmodConditions.cpp",
                    tmp / "src/Studio/Condition.cpp", tmp / "src/Binary/Reader.cpp", "-o", reference], check=True)
    compat = [FMOD_DIR / "compat" / f"Fmod{x}.cs" for x in ("Config", "Json", "Runtime", "Native", "Instance")]
    subprocess.run([csc, "-nologo", "-langversion:5", "-unsafe+", "-warnaserror+",
                    "-main:Radical.Fmod.ConditionProbe", f"-out:{managed}",
                    *compat, TESTS_DIR / "VoiceRevive.cs", TESTS_DIR / "ConditionProbe.cs"], check=True)
    return [reference], [managed] if os.name == "nt" else ["mono", managed]


def predicate(slot, flags, lo, hi):
    return struct.pack("<I16sIff", 0x11, (slot + 1).to_bytes(16, "little"), flags, lo, hi)


def conjunction(left, right):
    return struct.pack("<I", 2) + left + struct.pack("<II", 0x30, 0x1002) + right + struct.pack("<I", 0x30)


def vectors():
    closed = predicate(0, 0x5020, 0, 2)
    direct = closed + struct.pack("<I", 0x1003)
    grouped = conjunction(closed, struct.pack("<I", 0x03))
    for stopping in (False, True):
        yield b"", (0, 0), False, stopping
        for value in (1, 3):
            yield direct, (value, 0), False, stopping
            yield grouped, (value, 0), False, stopping
        for word in (0x03, 0x103):
            stop = struct.pack("<I", word)
            yield stop, (0, 0), False, stopping
            for value in (1, 2):
                yield conjunction(stop, predicate(1, 0x5220, 0, 2)), (0, value), True, stopping
    for flags in (0x5020, 0x5120, 0x5220, 0x5320):
        for discrete in (False, True):
            for lo, hi in ((-1, 1), (0, 0)):
                for value in (-2, -1, 0, 1, 2):
                    yield predicate(0, flags, lo, hi), (value, 0), discrete, False
        for value in (-0.5, -0.25, 0, 0.25, 0.5):
            yield predicate(0, flags, -0.25, 0.25), (value, 0), False, False
        raw = conjunction(predicate(0, flags, -1, 1), predicate(1, 0x5320, 0, 2))
        for values in itertools.product((-2, 0, 1), (-1, 0, 2)):
            yield raw, values, False, False


def export(builder, raw, values, discrete, stopping):
    condition = fb.read_condition(fb.Reader(struct.pack("<I", len(raw)) + raw))
    gate = builder.conditions(condition, SLOTS)
    data = {
        "parameters": [{"minimum": -3, "maximum": 3, "defaultValue": value, "discrete": discrete}
                       for value in values],
        "events": [{"path": "event:/Probe", "snapshot": -1, "parameters": [0, 1],
                    "transitions": [gate], "placements": [gate]}],
    }
    return f"{int(stopping)} {json.dumps(data)}\n"


def evaluate(command, rows):
    return subprocess.run(command, input="".join(rows), text=True, stdout=subprocess.PIPE,
                          check=True, timeout=30).stdout.splitlines()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path, help=f"Local OpenFmod checkout at {REVISION}")
    parser.add_argument("--cxx", default="g++", help="C++17 compiler with GCC-compatible options")
    args = parser.parse_args()
    cases = list(vectors())
    builder = fr.Builder(fb.Project([], {}, {kind: {} for kind in fb.KINDS}))
    with tempfile.TemporaryDirectory() as tmp:
        reference, managed = build(args.checkout, args.cxx, Path(tmp))
        expected = evaluate(reference, (f"{raw.hex() or '-'} {int(stop)} {a} {b}\n"
                                        for raw, (a, b), _, stop in cases))
        actual = evaluate(managed, (export(builder, *case) for case in cases))
    if len(expected) != len(cases) or len(actual) != len(cases):
        raise SystemExit(f"Expected {len(cases)} results, got OpenFmod={len(expected)} Radical={len(actual)}")
    for (raw, values, discrete, stop), ref, result in zip(cases, expected, actual):
        if ref not in ("0", "1") or result != f"{ref} {ref}":
            raise SystemExit(f"{raw.hex()} {values=} {discrete=} {stop=}: "
                             f"OpenFmod={ref}, Radical (transition placement)={result}")
    print(f"Both Radical gate types matched OpenFmod {REVISION} on {len(cases)} synthetic cases")


if __name__ == "__main__":
    main()
