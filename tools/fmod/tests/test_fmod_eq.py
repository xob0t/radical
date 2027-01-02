"""Synthetic track EQ export and placement-to-pooled-source round trip."""

import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from test_fmod_bank import FMOD_DIR, TESTS_DIR, _find_csc, _guid, fb, fr


EVENT, TIMELINE, MASTER, GROUP, WET, DRY, EQ, WAVE, FIRST, LATER = map(_guid, range(1, 11))


def project():
    bank = fb.Bank("Synthetic", _guid(11), [fb.Subsound(0, "tone", 48000, 2, 96000)], 15)
    bank.strings = {EVENT: "event:/Layers"}
    for bus, parent in ((MASTER, fb.ZERO), (GROUP, MASTER), (WET, GROUP), (DRY, MASTER)):
        effects = [EQ] if bus == GROUP else []
        bank.buses[bus] = fb.Bus(bus, "GBSB", parent, 2, effects, len(effects), 0, 0, [], 0)
    # PMEF has five float parameters and one integer slope.
    payload = struct.pack("<I", 6) + b"".join(struct.pack("<If", 0, v) for v in (4.5, -1, -22, 400, 4000))
    bank.effects[EQ] = fb.Effect(EQ, "dsp", 28, fb.read_params(payload + struct.pack("<Ii", 1, 1)))
    bank.waveforms[WAVE] = fb.Waveform(WAVE, bank.name, 0, 0, 0)
    for inst, track in ((FIRST, WET), (LATER, DRY)):
        bank.instruments[inst] = fb.Instrument(
            inst, "single", EVENT, 3, 0, 0, 100, (0, 0), 0, track, 2, 0, 0, fb.Condition([]), {}, waveform=WAVE,
        )
    # Deliberately in reverse time order. Both tracks play the very same clip.
    placements = [fb.Placement(LATER, 379200, 96000, False), fb.Placement(FIRST, 0, 96000, True)]
    bank.timelines[TIMELINE] = fb.Timeline(TIMELINE, placements, [], [], [], [], [])
    bank.events[EVENT] = fb.Event(EVENT, fb.ZERO, TIMELINE, fb.ZERO, MASTER, 0, [], 0, 0,
                                  [GROUP, WET, DRY], [], 0, 0, {}, [bank.name])
    return fb.Project([bank], bank.strings, {k: getattr(bank, k) for k in fb.KINDS})


class TrackEqTests(unittest.TestCase):
    def test_placement_inherits_group_eq_only_inside_its_track_chain(self):
        builder = fr.Builder(project())
        data = builder.build()
        self.assertEqual(len(data["clips"]), 1)
        event = data["events"][0]
        self.assertNotIn("threeBandEq", event)
        dry, wet = event["placements"]
        self.assertEqual((dry["start"], wet["start"]), (379200, 0))
        self.assertNotIn("threeBandEq", dry)
        self.assertEqual(wet["threeBandEq"], dict(lowDb=4.5, midDb=-1, highDb=-22, lowHz=400, highHz=4000, slope=1))
        self.assertEqual(wet["trackDynamics"], -1)
        self.assertEqual(builder.notes["event effect left out: three-band EQ"], 0)

    def test_shared_track_uses_metadata_on_every_retained_placement(self):
        p = project()
        p.instruments[LATER].bus = WET
        p.effects[EQ].params = [0, -21, -2, 460, 2400, 2]
        placements = fr.Builder(p).build()["events"][0]["placements"]
        eq = dict(lowDb=0, midDb=-21, highDb=-2, lowHz=460, highHz=2400, slope=2)
        self.assertEqual([pl["threeBandEq"] for pl in placements], [eq, eq])

    def test_ignore_flat_bypassed_and_master_eq(self):
        p = project()
        p.effects[EQ].bypass = True
        self.assertIsNone(fr.Builder(p).track_eq([GROUP]))
        p.effects[EQ].bypass = False
        p.effects[EQ].params[:3] = [0, 0, 0]
        self.assertIsNone(fr.Builder(p).track_eq([GROUP]))
        p.effects[EQ].params[1] = -21
        p.buses[MASTER].effects = p.buses[GROUP].effects
        p.buses[GROUP].effects = []
        builder = fr.Builder(p)
        self.assertFalse(any("threeBandEq" in pl for pl in builder.build()["events"][0]["placements"]))
        self.assertEqual(builder.notes["event effect left out: three-band EQ"], 1)

    def test_variable_or_stacked_eq_is_not_replaced_by_a_static_setting(self):
        other = _guid(12)
        for source in ("controller", "prop", "modulator", "snapshot", "second"):
            with self.subTest(source=source):
                p = project()
                if source == "controller":
                    p.controllers[other] = fb.Controller(other, EQ, fb.ZERO, fb.PROP_EFFECT)
                elif source == "prop":
                    p.props[EQ] = {0: fb.Prop(0, 0, False, fb.ZERO, [], [other])}
                elif source == "modulator":
                    p.modulators[other] = fb.Modulator(other, EQ, fb.PROP_EFFECT, fb.MOD_RANDOM, {}, b"")
                elif source == "snapshot":
                    p.snapshots[other] = fb.Snapshot(other, 0, [(EQ, fb.PROP_EFFECT, 1, 0)], 100, b"")
                else:
                    p.buses[WET].effects.append(other)
                    p.effects[other] = fb.Effect(other, "dsp", 28, [0, -80, 0, 95, 1400, 0])
                builder = fr.Builder(p)
                self.assertNotIn("threeBandEq", builder.build()["events"][0]["placements"][1])
                reason = "multiple active EQs" if source == "second" else "controlled or modulated"
                self.assertEqual(builder.notes["placement EQ left out: " + reason], 1)

    def test_nested_event_uses_only_the_child_placement_eq(self):
        p = project()
        child, timeline, master, track, inst, eq = map(_guid, range(12, 18))
        p.instruments[FIRST].kind = "event"
        p.instruments[FIRST].event = child
        p.events[child] = fb.Event(child, fb.ZERO, timeline, fb.ZERO, master, 0, [], 0, 0, [track], [], 0, 0, {})
        p.timelines[timeline] = fb.Timeline(timeline, [fb.Placement(inst, 0, 96000, False)], [], [], [], [], [])
        p.instruments[inst] = fb.Instrument(
            inst, "single", child, 0, 0, 0, 100, (0, 0), 0, track, 2, 0, 0, fb.Condition([]), {}, waveform=WAVE,
        )
        p.buses[master] = fb.Bus(master, "GBSB", fb.ZERO, 2, [], 0, 0, 0, [], 0)
        p.buses[track] = fb.Bus(track, "GBSB", master, 2, [eq], 1, 0, 0, [], 0)
        p.effects[eq] = fb.Effect(eq, "dsp", 28, [0, -21, -2, 460, 2400, 1])
        builder = fr.Builder(p)
        parent, nested = builder.build()["events"]
        self.assertNotIn("threeBandEq", parent["placements"][1])
        self.assertEqual(nested["placements"][0]["threeBandEq"]["midDb"], -21)
        self.assertEqual(builder.notes["placement EQ left out: nested event instrument"], 1)

    def test_only_upstream_active_track_dynamics_prevent_source_eq(self):
        other = _guid(12)
        for dsp, params in ((9, [0.5]), (11, [10, 0, 0, True]), (18, [-20, 2, 10, 80, 0, b"", True])):
            for order in ("before", "inner", "after", "bypass"):
                with self.subTest(dsp=dsp, order=order):
                    p = project()
                    p.effects[other] = fb.Effect(other, "dsp", dsp, params, bypass=order == "bypass")
                    bus = p.buses[WET if order == "inner" else GROUP]
                    bus.effects.insert(1 if order == "after" else 0, other)
                    builder = fr.Builder(p)
                    event = builder.build()["events"][0]
                    placement = event["placements"][1]
                    blocked = order in ("before", "inner")
                    self.assertEqual("threeBandEq" not in placement, blocked)
                    self.assertEqual(builder.notes["placement EQ left out: after track dynamics"], int(blocked))
                    self.assertEqual(placement["trackDynamics"], 0)
                    self.assertEqual(event["trackDynamics"][0]["dynamics"][0]["kind"], fr.DYN_KIND[dsp])

    def test_only_upstream_active_track_sends_prevent_source_eq(self):
        send, target, root = _guid(12), _guid(13), _guid(14)
        for order in ("before", "inner", "after", "bypass", "silent", "missing"):
            with self.subTest(order=order):
                p = project()
                if order != "missing":
                    p.buses[root] = fb.Bus(root, "MBSB", fb.ZERO, 2, [], 0, 0, 0, [], 0)
                    p.buses[target] = fb.Bus(target, "RBSB", root, 2, [], 0, 0, 0, [], 0)
                p.effects[send] = fb.Effect(send, "send", -1, [], target, -80 if order == "silent" else -6,
                                            bypass=order == "bypass")
                bus = p.buses[WET if order == "inner" else GROUP]
                bus.effects.insert(1 if order == "after" else 0, send)
                builder = fr.Builder(p)
                event = builder.build()["events"][0]
                blocked = order in ("before", "inner")
                self.assertEqual("threeBandEq" not in event["placements"][1], blocked)
                self.assertEqual(builder.notes["placement EQ left out: after track send"], int(blocked))
                if blocked:
                    self.assertEqual(event["trackDynamics"][0]["sends"], [builder.bus_index[target], -6])

    def test_invalid_eq_is_omitted(self):
        p = project()
        for params in ([], [0, 1, 2, 3, 4], [0, 1, 2, 400, 4000, 3], [0, 1, 2, 400, 100, 1],
                       [0, float("nan"), 2, 400, 4000, 1], [0, 1, 2, b"", 4000, 1]):
            with self.subTest(params=params):
                p.effects[EQ].params = params
                self.assertIsNone(fr.Builder(p).track_eq([GROUP]))

    def test_exported_eq_on_pooled_source_csharp5(self):
        csc = _find_csc()
        if csc is None:
            self.skipTest("C# compiler (csc/mcs) not available")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "TrackEq.exe"
            path = Path(tmp) / "events.json"
            path.write_text(json.dumps(fr.Builder(project()).build()), encoding="utf-8")
            sources = [FMOD_DIR / "compat" / f"Fmod{x}.cs" for x in ("Config", "Json", "Runtime", "Native", "Instance")]
            # Reuse the 2.01 harness's Unity stubs and select our own entry point.
            cmd = [str(csc), "-nologo", "-langversion:5", "-unsafe+", "-warnaserror+", f"-out:{exe}",
                   "-main:Radical.Fmod.TrackEq", *map(str, sources),
                   str(TESTS_DIR / "Fmod201Features.cs"), str(TESTS_DIR / "TrackEq.cs")]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = [str(exe), str(path)]
            result = subprocess.run(run if os.name == "nt" else ["mono", *run], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("TRACK_EQ_OK", result.stdout)
