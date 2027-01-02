"""Synthetic global mixer layouts, filter snapshots and live source routing."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_fmod_bank import FMOD_DIR, TESTS_DIR, _find_csc, _guid, fb, fr


LEVEL, DEPTH, FADER, GROUP, BED, ROOM, LOW, OPEN, HIGH, OVERLAY, SNAP = map(_guid, range(1, 12))


def project():
    bank = fb.Bank("Synthetic", _guid(12), [], 15)
    bank.strings = {FADER: "bus:/Feed", GROUP: "bus:/Group", BED: "bus:/Bed",
                    ROOM: "bus:/Bed/Room", OVERLAY: "snapshot:/Overlay"}
    for bus, parent, effects in ((FADER, fb.ZERO, []), (GROUP, fb.ZERO, [LOW]),
                                 (BED, fb.ZERO, [OPEN]), (ROOM, BED, [HIGH])):
        volume = -9 if bus == FADER else 0  # Automation replaces the static fader.
        bank.buses[bus] = fb.Bus(bus, "GBSB", parent, 2, effects, len(effects), volume, 0, [], 0)
    bank.effects[LOW] = fb.Effect(LOW, "dsp", 3, [22000, 1])
    bank.effects[OPEN] = fb.Effect(OPEN, "dsp", 3, [22000, 1])
    bank.effects[HIGH] = fb.Effect(HIGH, "dsp", 5, [80, 2])
    bank.snapshots[SNAP] = fb.Snapshot(SNAP, 1, [(OPEN, fb.PROP_EFFECT, 512, 0)], 100, b"")
    bank.events[OVERLAY] = fb.Event(OVERLAY, SNAP, fb.ZERO, fb.ZERO, fb.ZERO, 0, [], 0, 0, [], [], 0, 0, {})

    def control(index, param, target, prop, points, mapping):
        layout, ctrl, curve, value_map = map(_guid, range(index, index + 4))
        bank.layouts[layout] = fb.Layout(layout, param, [], [ctrl], 0)
        bank.controllers[ctrl] = fb.Controller(ctrl, target, curve, prop, layout)
        bank.curves[curve] = [(0, x, y, 0, 0) for x, y in points]
        bank.maps[value_map] = mapping
        bank.props[target] = {prop: fb.Prop(prop, 0, False, value_map, [ctrl], [])}

    bank.parameters[DEPTH] = fb.Parameter(DEPTH, "Depth", fb.PARAM_GLOBAL, 0, 0, 100, 100, 0, [])
    bank.parameters[LEVEL] = fb.Parameter(LEVEL, "Level", fb.PARAM_GLOBAL, 0, 0, 1, 0, 0, [])
    control(20, LEVEL, FADER, fb.PROP_VOLUME, [(0, -42), (1, 0)],
            [(-42, -80), (-39, -60), (-36, -50), (-32, -40), (-27, -30), (-20, -20), (-10, -10), (0, 0)])
    control(30, DEPTH, LOW, fb.PROP_EFFECT, [(0, 3.5), (20, 10)],
            [(3.5, 1000), (4, 1250), (5, 2000), (6, 3200), (7, 5500), (8, 10000), (9, 18000), (10, 22000)])
    return fb.Project([bank], bank.strings, {k: getattr(bank, k) for k in fb.KINDS})


class MixerAutomationTests(unittest.TestCase):
    def test_global_layouts_and_snapshot(self):
        builder = fr.Builder(project())
        data = builder.build()
        fader, = data["buses"][builder.bus_index[FADER]]["automation"]
        cutoff, = data["buses"][builder.bus_index[GROUP]]["automation"]
        self.assertEqual(data["parameters"][fader["parameter"]]["name"], "Level")
        self.assertEqual(data["parameters"][cutoff["parameter"]]["name"], "Depth")
        self.assertEqual(fader["y"], [-80, -60, -50, -40, -30, -20, -10, 0])
        self.assertEqual(cutoff["y"], [1000, 1250, 2000, 3200, 5500, 10000, 18000, 22000])
        self.assertEqual(data["snapshots"][0]["buses"], [builder.bus_index[BED]])
        self.assertEqual(data["snapshots"][0]["properties"], [cutoff["property"]])
        self.assertEqual(data["snapshots"][0]["values"], [512])

    def test_snapshot_can_introduce_an_unnamed_bus(self):
        p = project()
        del p.strings[BED], p.strings[ROOM]
        builder = fr.Builder(p)
        data = builder.build()
        self.assertEqual(data["snapshots"][0]["buses"], [builder.bus_index[BED]])

    def test_skip_bypassed_effects_and_non_global_parameters(self):
        p = project()
        p.effects[OPEN].bypass = True
        p.parameters[LEVEL].flags = 0
        builder = fr.Builder(p)
        data = builder.build()
        self.assertNotIn("automation", data["buses"][builder.bus_index[FADER]])
        self.assertNotIn("lowPass", data["buses"][builder.bus_index[BED]])
        self.assertEqual(data["snapshots"][0]["buses"], [])

    def test_live_mixer_csharp5(self):
        csc = _find_csc()
        if csc is None:
            self.skipTest("C# compiler (csc/mcs) not available")
        builder = fr.Builder(project())
        data = builder.build()
        data["clips"] = [dict(bank="Synthetic", samples=96000, rate=48000, channels=2)]
        data["instruments"] = [dict(kind=0, clip=0, probability=100)]
        for i, (name, bus) in enumerate((("Feed", FADER), ("Group", GROUP), ("Room", ROOM), ("Bed", BED))):
            data["events"].append(dict(path="event:/" + name, guid=[100 + i, 0, 0, 0], snapshot=-1,
                                       bus=builder.bus_index[bus], length=96000,
                                       placements=[dict(instrument=0, length=96000)]))
        data["events"][-1]["lowPass"] = dict(cutoff=3500, resonance=3)
        # A child routes through its parent even when its own mixer bus is different.
        data["instruments"].append(dict(kind=3, event=len(data["events"]), probability=100))
        data["events"].append(dict(path="event:/Child", guid=[104, 0, 0, 0], snapshot=-1,
                                   bus=builder.bus_index[GROUP], length=96000,
                                   placements=[dict(instrument=0, length=96000)]))
        data["events"].append(dict(path="event:/Parent", guid=[105, 0, 0, 0], snapshot=-1,
                                   bus=builder.bus_index[ROOM], length=96000,
                                   placements=[dict(instrument=1, length=96000)]))
        with tempfile.TemporaryDirectory() as tmp:
            exe, path = Path(tmp) / "MixerAutomation.exe", Path(tmp) / "events.json"
            path.write_text(json.dumps(data), encoding="utf-8")
            sources = [FMOD_DIR / "compat" / f"Fmod{x}.cs" for x in ("Config", "Json", "Runtime", "Native", "Instance")]
            cmd = [str(csc), "-nologo", "-langversion:5", "-unsafe+", "-warnaserror+", f"-out:{exe}",
                   "-main:Radical.Fmod.MixerAutomation", *map(str, sources),
                   str(TESTS_DIR / "Fmod201Features.cs"), str(TESTS_DIR / "MixerAutomation.cs")]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = [str(exe), str(path)]
            result = subprocess.run(run if os.name == "nt" else ["mono", *run], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("MIXER_AUTOMATION_OK", result.stdout)
