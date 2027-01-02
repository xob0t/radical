"""Synthetic FMOD parameter automation and nested VCA assignments."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_fmod_bank import FMOD_DIR, TESTS_DIR, _find_csc, _guid, fb, fr


def _project():
    bank = fb.Bank("Synthetic", _guid(1), [], 15)
    return fb.Project([bank], bank.strings, {k: getattr(bank, k) for k in fb.KINDS})


def _driven_project():
    p = _project()
    event, driver, target, a, b, ctrl, curve, table = map(_guid, range(2, 10))
    p.strings[event] = "event:/Linked"
    p.parameters[driver] = fb.Parameter(driver, "Driver", fb.PARAM_GLOBAL, 0, 0, 2, 0, 0, [])
    p.parameters[target] = fb.Parameter(target, "Local", fb.PARAM_DISCRETE, 0, 0, 4, 0, 0, [])
    p.layouts[a] = fb.Layout(a, driver, [], [ctrl], 0)
    p.layouts[b] = fb.Layout(b, target, [], [], 0)
    p.controllers[ctrl] = fb.Controller(ctrl, target, curve, fb.PROP_PARAMETER, a)
    p.props[target] = {fb.PROP_PARAMETER: fb.Prop(fb.PROP_PARAMETER, 3, False, table, [ctrl], [])}
    p.maps[table] = [(0, 0), (0.5, 1), (1, 4)]
    p.curves[curve] = [(0, 0, 0, 0, 3), (0, 1, 0, 0, 0), (0, 2, 1, 0, 0)]
    p.events[event] = fb.Event(event, fb.ZERO, fb.ZERO, fb.ZERO, fb.ZERO, 0, [b, a], 0, 0, [], [], 0, 0, {})
    return p


class FmodRoutingTests(unittest.TestCase):
    def test_link_uses_event_slots_and_maps_step_and_linear_segments(self):
        p = _driven_project()
        e = next(iter(p.events.values()))
        for source in (1, 0):
            builder = fr.Builder(p)
            # Do not let indices in the parameter table accidentally match local slots.
            for guid in p.parameters:
                builder.parameter(guid)
            result = builder.build()["events"][0]
            self.assertEqual(result["parameterLinks"], [{
                "source": source, "target": 1 - source,
                "x": [0, 1, 1.5, 2], "y": [0, 0, 1, 4], "step": [True, False, False, False],
            }])
            self.assertEqual(result["automation"], [])
            self.assertNotIn("automation of property 2 left out", builder.notes)
            e.layouts.reverse()

    def test_parameter_link_rejects_duplicate_drivers_cycles_and_excessive_depth(self):
        p = _driven_project()
        driver, target = p.layouts.values()
        driver.controllers.append(driver.controllers[0])
        with self.assertRaisesRegex(ValueError, "Multiple drivers"):
            fr.Builder(p).build()
        driver.controllers.pop()
        p.parameters[driver.parameter].flags = 0
        reverse = _guid(40)
        target.controllers.append(reverse)
        curve = p.controllers[driver.controllers[0]].curve
        p.controllers[reverse] = fb.Controller(reverse, driver.parameter, curve, fb.PROP_PARAMETER, target.guid)
        with self.assertRaisesRegex(ValueError, "Cyclic"):
            fr.Builder(p).build()
        links = {i: {"source": i + 1} for i in range(32)}
        fr.Builder.validate_parameter_links(links)
        links[32] = {"source": 33}
        with self.assertRaisesRegex(ValueError, "32 links"):
            fr.Builder.validate_parameter_links(links)

    def test_nested_vcas_keep_independent_direct_routes_and_apply_parent_once(self):
        p = _project()
        root, group, leaf, other, main, child, sibling, grand = map(_guid, range(2, 10))
        for g, parent, path in [(root, fb.ZERO, ""), (group, root, "One"), (leaf, group, "One/Leaf"), (other, root, "Two")]:
            p.strings[g] = "bus:/" + path
            p.buses[g] = fb.Bus(g, "GBSB", parent, 2, [], 0, 0, 0, [], 0)
        # Overlap across sibling and transitive assignments must not compound parent gain.
        p.vcas[main] = fb.Vca(main, [leaf, child, sibling, child], -1)
        p.vcas[child] = fb.Vca(child, [group, leaf, leaf], -2)
        p.vcas[sibling] = fb.Vca(sibling, [other, grand], 0)
        p.vcas[grand] = fb.Vca(grand, [child], 0)
        builder = fr.Builder(p)
        data = builder.build()
        rows = data["vcas"]
        self.assertEqual([r["volume"] for r in rows], [-1, -2, 0, 0])
        self.assertEqual([r["buses"] for r in rows], [[1, 3], [1, 2], [3, 1], [1]])
        self.assertEqual(data["buses"][2]["parent"], 1)
        p.vcas[grand].buses.append(main)
        with self.assertRaisesRegex(ValueError, "Cyclic"):
            fr.Builder(p).build()

    def test_parameter_links_read_and_instance_access_csharp5(self):
        csc = _find_csc()
        if csc is None:
            self.skipTest("C# compiler unavailable")
        p = _driven_project()
        p.parameters[next(iter(p.parameters))].flags |= fb.PARAM_DISCRETE
        writable = _guid(50)
        p.strings[writable] = "event:/Writable"
        local_layout = next(iter(p.events.values())).layouts[0]
        p.events[writable] = fb.Event(writable, fb.ZERO, fb.ZERO, fb.ZERO, fb.ZERO, 0, [local_layout], 0, 0, [], [], 0, 0, {})
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "Routing.exe"
            path = Path(tmp) / "events.json"
            path.write_text(json.dumps(fr.Builder(p).build()), encoding="utf-8")
            sources = [FMOD_DIR / "compat" / f"Fmod{name}.cs" for name in ("Config", "Json", "Runtime", "Native", "Instance")]
            cmd = [str(csc), "-nologo", "-langversion:5", "-unsafe+", "-warnaserror+", f"-out:{exe}",
                   "-main:Radical.Fmod.ParameterRouting", *map(str, sources),
                   str(TESTS_DIR / "Fmod201Features.cs"), str(TESTS_DIR / "ParameterRouting.cs")]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = [str(exe), str(path)]
            result = subprocess.run(run if os.name == "nt" else ["mono", *run], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PARAMETER_ROUTING_OK", result.stdout)
