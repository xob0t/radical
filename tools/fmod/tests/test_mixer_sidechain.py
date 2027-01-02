"""Terminal pre/post-fader sidechains using synthetic bus metadata and managed mixer commands."""

import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from test_fmod_bank import FMOD_DIR, TESTS_DIR, _find_csc, _guid, fb, fr


ROOT, FEED, PRE, WET, RETURN, BED, FX, SEND, A, B, C, X, Y, Z, LEVEL, LAYOUT, CTRL, CURVE = map(_guid, range(1, 19))


def project():
    bank = fb.Bank("Synthetic", _guid(19), [], 15)
    for guid, path, parent, effects, split in (
        (ROOT, "Group", fb.ZERO, [], 0),
        (FEED, "Group/Feed", ROOT, [FX, A], 1),
        (PRE, "Group/Pre", ROOT, [B], 1),
        (WET, "Group/Wet", ROOT, [SEND, C], 1),
        (RETURN, "Return", fb.ZERO, [], 0),
        (BED, "Bed", fb.ZERO, [X, Y, Z], 3),
    ):
        bank.strings[guid] = "bus:/" + path
        bank.buses[guid] = fb.Bus(guid, "GBSB", parent, 2, effects, split, 0, 0, [], 0)
    bank.effects[FX] = fb.Effect(FX, "dsp", fb.DSP_COMPRESSOR, [0, 1, 20, 100, 0, bytes(4), True])
    bank.effects[SEND] = fb.Effect(SEND, "send", -1, [], send_to=RETURN)
    for tap, target in ((A, X), (B, Y), (C, Z)):
        bank.effects[tap] = fb.Effect(tap, "sidechain", -2, [], sidechain_targets=[target])
        bank.effects[target] = fb.Effect(target, "dsp", fb.DSP_COMPRESSOR,
                                         [-39, 23, 6.6, 460, 0, b"\1\0\0\0", True])
    bank.parameters[LEVEL] = fb.Parameter(LEVEL, "Level", fb.PARAM_GLOBAL, 0, 0, 3, 3, 0, [])
    bank.layouts[LAYOUT] = fb.Layout(LAYOUT, LEVEL, [], [CTRL], 0)
    bank.controllers[CTRL] = fb.Controller(CTRL, FEED, CURVE, fb.PROP_VOLUME, LAYOUT)
    bank.curves[CURVE] = [(0, x, y, 0, 0) for x, y in enumerate((-80, -20, -6, 0))]
    return fb.Project([bank], bank.strings, {k: getattr(bank, k) for k in fb.KINDS})


def fixture(mode, headroom):
    p = project()
    p.effects[FX].bypass = mode == "bypass"
    builder = fr.Builder(p)
    data = builder.build()
    if mode == "legacy":
        for bus in data["buses"]:
            bus.pop("sidechainTap", None)
    if mode == "inactive":
        # A port may disable a compressor after export, leaving sender metadata intact.
        data["buses"][builder.bus_index[BED]]["dynamics"][1]["bypass"] = True
    if mode == "full":
        for i in range(58):
            data["buses"].append(dict(path="bus:/Used" + str(i), parent=-1, sidechainSender=True))
    data["clips"] = [dict(bank="Synthetic", samples=96000, rate=48000, channels=2)]
    data["instruments"] = [dict(kind=0, clip=0, probability=100)]
    for i, bus in enumerate((FEED, WET, PRE)):
        data["events"].append(dict(path="event:/" + str(i), guid=[100 + i, 0, 0, 0], snapshot=-1,
                                   bus=builder.bus_index[bus], length=96000,
                                   volume=17 if i == 1 and headroom == 8 else 0,
                                   placements=[dict(instrument=0, length=96000)]))
    return data


class MixerSidechainTests(unittest.TestCase):
    def test_terminal_taps_only(self):
        def sender(p):
            builder = fr.Builder(p)
            return builder.build()["buses"][builder.bus_index[FEED]]

        p = project()
        self.assertEqual(sender(p)["sidechainTap"], 2)
        p.buses[FEED].prefader = 2
        self.assertEqual(sender(p)["sidechainTap"], 1)
        p.buses[FEED].effects.reverse()
        self.assertNotIn("sidechainTap", sender(p))
        p = project()
        p.effects[X].bypass = True
        self.assertFalse(sender(p)["sidechainSender"])
        p.effects[X].bypass = False
        p.effects[A].bypass = True
        self.assertFalse(sender(p)["sidechainSender"])
        p = project()
        p.buses[FEED].effects.insert(0, B)
        p.buses[FEED].prefader = 2
        self.assertNotIn("sidechainTap", sender(p))
        p = project()
        p.effects[B].sidechain_targets.append(X)
        builder = fr.Builder(p)
        self.assertNotIn("sidechainTap", builder.build()["buses"][builder.bus_index[PRE]])

    def test_managed_detector_routing(self):
        csc = _find_csc()
        if csc is None:
            self.skipTest("C# compiler unavailable")
        with tempfile.TemporaryDirectory() as tmp:
            exe, path = Path(tmp) / "Sidechain.exe", Path(tmp) / "events.json"
            # The CLR resolves every external call in ApplyDynamicsToBus even for unused branches.
            runtime = Path(tmp) / "FmodRuntime.cs"
            src = (FMOD_DIR / "compat/FmodRuntime.cs").read_text(encoding="utf-8")
            for name, body in (
                ("string Target", 'return Environment.GetEnvironmentVariable("TEST_TARGET");'),
                ("void AddBusCompressor", "Fmod.Sidechain.Compressor(busId, thresholdDb, ratio, useSidechain, sidechainBusId);"),
                ("void AddBusLimiter", "throw new NotSupportedException();"),
                ("void AddBusDistortion", "throw new NotSupportedException();"),
            ):
                src, count = re.subn(r"\[MethodImpl\(MethodImplOptions.InternalCall\)\]\s*public static extern ("
                                     + name + r"\([^)]*\));", r"public static \1 { " + body + " }", src)
                self.assertEqual(count, 1)
            runtime.write_text(src, encoding="utf-8")
            sources = [FMOD_DIR / "compat" / f"Fmod{x}.cs" for x in ("Config", "Json", "Native", "Instance")]
            cmd = [str(csc), "-nologo", "-langversion:5", "-unsafe+", "-warnaserror+", f"-out:{exe}",
                   "-main:Radical.Fmod.Sidechain", str(runtime), *map(str, sources),
                   str(TESTS_DIR / "Fmod201Features.cs"), str(TESTS_DIR / "Sidechain.cs")]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            for mode, headroom in (("pc", 1), ("pc", 8), ("vita", 8), ("vita-full", 8),
                                   ("bypass", 8), ("inactive", 8), ("legacy", 8), ("full", 8)):
                with self.subTest(mode=mode, headroom=headroom):
                    path.write_text(json.dumps(fixture(mode, headroom)), encoding="utf-8")
                    env = dict(os.environ, TEST_TARGET="vita" if mode.startswith("vita") else "pc",
                               RADICAL_GAME_FMOD_LEAN="1", RADICAL_GAME_FMOD_GAIN="1",
                               RADICAL_AUDIO_REVERB="full" if mode == "vita-full" else "")
                    run = [str(exe), str(path), mode, str(headroom)]
                    result = subprocess.run(run if os.name == "nt" else ["mono", *run],
                                            env=env, capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("SIDECHAIN_OK", result.stdout)
