"""Synthetic condition records through the exporter and managed event gates."""

import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from test_fmod_bank import FMOD_DIR, TESTS_DIR, _find_csc, _guid, fb, fr


def probe_conditions(rows):
    """Evaluate (stopping, events dict) rows and return (transition, placement) booleans."""
    csc = _find_csc()
    if csc is None:
        raise unittest.SkipTest("C# compiler (csc/mcs) not available")
    lines = [f"{int(stopping)} {json.dumps(data)}\n" for stopping, data in rows]
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "ConditionProbe.exe"
        sources = [FMOD_DIR / "compat" / f"Fmod{name}.cs"
                   for name in ("Config", "Json", "Runtime", "Native", "Instance")]
        subprocess.run([csc, "-nologo", "-langversion:5", "-unsafe+", "-warnaserror+",
                        "-main:Radical.Fmod.ConditionProbe", f"-out:{exe}", *sources,
                        TESTS_DIR / "VoiceRevive.cs", TESTS_DIR / "ConditionProbe.cs"], check=True)
        cmd = [exe] if os.name == "nt" else ["mono", exe]
        result = subprocess.run(cmd, input="".join(lines), text=True, stdout=subprocess.PIPE,
                                check=True, timeout=30)
    answers = result.stdout.splitlines()
    if len(answers) != len(lines) or any(row not in ("0 0", "0 1", "1 0", "1 1") for row in answers):
        raise AssertionError(f"Unexpected condition probe output for {len(lines)} rows: {answers!r}")
    return [(row[0] == "1", row[2] == "1") for row in answers]


def _parameter(slot, flags, low, high):
    return struct.pack("<I16sIff", 0x11, _guid(slot + 1), flags, low, high)


def _and(left, right):
    return struct.pack("<I", 2) + left + struct.pack("<II", 0x30, 0x1002) + right + struct.pack("<I", 0x30)


def _ranges(radius, step=1):
    # Choose members on an integer grid before scaling to exact fractional boundaries.
    grid = range(-2, 3)
    closed = set(range(-radius, radius + 1))
    half_open = range(-radius, radius)
    # In Studio 2.01.09, 0x5320 passes even at the lower bound and in the interior.
    for flags, members in ((0x5020, closed), (0x5120, set(grid) - closed),
                           (0x5220, half_open), (0x5320, grid)):
        raw = _parameter(0, flags, -radius * step, radius * step)
        for x in grid:
            yield raw, x * step, x in members


def _grouped_ranges(neutral_first):
    # Only the other operand controls the group, regardless of operand order.
    neutral = _parameter(1, 0x5320, 0, 2)
    for raw, x, passes in _ranges(1):
        pair = _and(neutral, raw) if neutral_first else _and(raw, neutral)
        for y in (-1, 0, 1, 2):
            yield pair, (x, y), False, False, passes


def _cases():
    # Parameter type must not override either explicitly encoded upper bound.
    for radius in (0, 1):
        for raw, x, passes in _ranges(radius):
            for discrete in (False, True):
                yield raw, (x, 0), discrete, False, passes
    for raw, x, passes in _ranges(1, step=0.25):
        yield raw, (x, 0), False, False, passes

    yield from _grouped_ranges(neutral_first=False)

    closed = _parameter(0, 0x5020, 0, 2)
    direct = closed + struct.pack("<I", 0x1003)
    grouped = _and(closed, struct.pack("<I", 3))
    for stopping in (False, True):
        yield b"", (0, 0), False, stopping, True
        for raw in (direct, grouped):
            for x in (1, 3):
                yield raw, (x, 0), False, stopping, stopping and x in range(3)
        for word, required in ((3, True), (0x103, False)):
            stop = struct.pack("<I", word)
            yield stop, (0, 0), False, stopping, stopping == required
            pair = _and(stop, _parameter(1, 0x5220, 0, 2))
            for y in (1, 2):
                yield pair, (0, y), True, stopping, stopping == required and y in range(2)

    yield from _grouped_ranges(neutral_first=True)

    # Exercise all four truth combinations with two independently active predicates.
    pair = _and(_parameter(0, 0x5120, -1, 1), _parameter(1, 0x5220, 0, 2))
    for x in (0, 2):
        for y in (0, 2):
            yield pair, (x, y), False, False, x not in range(-1, 2) and y in range(2)


def _export(builder, raw, values, discrete, version=fb.FORMAT_VERSION_201):
    condition = fb.read_condition(fb.Reader(struct.pack("<I", len(raw)) + raw), version)
    gate = builder.conditions(condition, {_guid(1): 0, _guid(2): 1})
    return {
        "parameters": [{"minimum": -3, "maximum": 3, "defaultValue": value, "discrete": discrete}
                       for value in values],
        "events": [{"path": "event:/Probe", "snapshot": -1, "parameters": [0, 1],
                    "transitions": [gate], "placements": [gate]}],
    }


class ConditionTests(unittest.TestCase):
    def test_grouped_operand_scope(self):
        builder = fr.Builder(fb.Project([], {}, {kind: {} for kind in fb.KINDS}))
        neutral = _parameter(0, 0x5320, -1, 1)
        inverted = _parameter(1, 0x5120, -1, 1)
        for raw in (_and(neutral, inverted), _and(inverted, neutral)):
            for version in (fb.FORMAT_VERSION_201, fb.FORMAT_VERSION_203):
                with self.subTest(raw=raw.hex(), version=version):
                    data = _export(builder, raw, (0, 0), False, version)
                    gate = data["events"][0]["transitions"][0]
                    if version == fb.FORMAT_VERSION_201:
                        self.assertEqual(gate["parameters"], [1])
                        self.assertEqual(gate["invert"], [True])
                        self.assertEqual(gate["exclusiveMaximum"], [False])
                    else:
                        # No native 2.03 measurement. Preserve the previous export.
                        self.assertCountEqual(gate["parameters"], [0, 1])
                        self.assertEqual(gate["invert"], [True, True])
                        self.assertEqual(gate["exclusiveMaximum"], [i == 0 for i in gate["parameters"]])

    def test_transition_and_placement_predicates(self):
        builder = fr.Builder(fb.Project([], {}, {kind: {} for kind in fb.KINDS}))
        cases = list(_cases())
        results = probe_conditions((stop, _export(builder, raw, values, discrete))
                                   for raw, values, discrete, stop, _ in cases)
        self.assertFalse(builder.notes)
        for (raw, values, discrete, stop, expected), result in zip(cases, results, strict=True):
            with self.subTest(condition=raw.hex(), values=values, discrete=discrete, stopping=stop):
                self.assertEqual(result, (expected, expected))
