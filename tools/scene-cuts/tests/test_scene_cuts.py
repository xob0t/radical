"""Unit tests of tools/scene-cuts/scene_cuts.py: the PPtr search, the rules file, the scan check, and the proof on
small in-memory scenes (each review finding of radical#574 has a case here). Cutting and reading back a real level
file needs a game's own data, which no test may hold.

With RADICAL_SCENE_CUTS_UNITY=<folder holding UnityEngine*.dll> (a port's work/recovered/il), the IL scan
(Walkers.cs) also runs on a small C# fixture."""

import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import scene_cuts as sc  # noqa: E402


def ids(*xs):
    import numpy as np

    return np.array(sorted(xs), dtype=np.int64)


def write_file(folder, name, text):
    p = Path(folder) / name
    p.write_text(text, encoding="utf-8")
    return p


def scan_of(*lines):
    with tempfile.TemporaryDirectory() as folder:
        return sc.Scan(write_file(folder, "w.tsv", "".join("\t".join(l) + "\n" for l in lines)))


def rules_of(**kw):
    obj = {"format": sc.RULES_FORMAT, "adds_animators": False}
    obj.update(kw)
    with tempfile.TemporaryDirectory() as folder:
        return sc.load_rules(write_file(folder, "rules.json", json.dumps(obj)))


class FakeLevel(sc.Level):
    """A scene from a spec: {"path/of/go": {"active": bool, "scripts": [class], "animator": clip hashes or None,
    "refs": ["path/of/go"]}}, parents before children."""

    def __init__(self, spec, file="level7"):
        self.file = Path(file)
        self.cls, self.owner, self.refs, self.script, self.raw = {}, {}, {}, {}, {}
        self.name, self.active, self.components = {}, {}, {}
        self.father, self.children, self.transform_of, self.go_of = {}, {}, {}, {}
        self.objs = {}
        self.animator_hashes = {}
        by_path, n = {}, [0]

        def new(cls):
            n[0] += 1
            self.cls[n[0]] = cls
            return n[0]
        for path, d in spec.items():
            go, t = new(sc.GAME_OBJECT), new(sc.TRANSFORM)
            by_path[path] = go
            self.name[go] = path.rsplit("/", 1)[-1]
            self.active[go] = d.get("active", True)
            self.transform_of[go], self.go_of[t] = t, go
            self.components[go] = [t]
            self.owner[t] = go
            parent = by_path.get(path.rsplit("/", 1)[0]) if "/" in path else None
            self.father[t] = self.transform_of[parent] if parent else 0
            self.children[t] = []
            if parent:
                self.children[self.transform_of[parent]].append(t)
            for cls in d.get("scripts", []):
                c = new(sc.MONO_BEHAVIOUR)
                self.script[c], self.owner[c] = cls, go
                self.components[go].append(c)
            if d.get("animator") is not None:
                c = new(sc.ANIMATOR)
                self.owner[c], self.raw[c] = go, b"anim%d" % c
                self.animator_hashes[self.raw[c]] = set(d["animator"])
                self.components[go].append(c)
        for path, d in spec.items():
            for target in d.get("refs", []):
                src = next(c for c in self.components[by_path[path]] if self.cls[c] == sc.MONO_BEHAVIOUR)
                self.refs.setdefault(src, set()).add(by_path[target])
        self.incoming = defaultdict(set)
        for pid, targets in self.refs.items():
            for t in targets:
                self.incoming[t].add(self.owner.get(pid, 0))
        self.by_path = by_path


class FakeFiles:
    def __init__(self, level, everything=()):
        self.level, self.everything = level, frozenset(everything)

    def clip_closure(self, name, raw, start):
        return self.level.animator_hashes.get(raw, set())

    def all_active_hashes(self):
        return self.everything


def crc(path):
    return zlib.crc32(path.encode("utf-8"))


def cut_paths(level, rules, scan, everything=()):
    tops, _ = sc.removable(level, FakeFiles(level, everything), rules, scan)
    return sorted(level.path(g) for g in tops)


class PPtrs(unittest.TestCase):
    def test_finds_aligned_local_and_external(self):
        raw = struct.pack("<iq", 0, 7) + struct.pack("<f", 1.5) + struct.pack("<iq", 2, 1 << 40) + b"\0" * 4
        self.assertEqual(sc.pptrs(raw, 0, {0: ids(7), 2: ids(1 << 40)}), {(0, 7), (2, 1 << 40)})

    def test_only_existing_targets(self):
        raw = struct.pack("<iq", 0, 8) + struct.pack("<iq", 0, 9)
        self.assertEqual(sc.pptrs(raw, 0, {0: ids(9)}), {(0, 9)})

    def test_unaligned_ignored_and_start_skips(self):
        raw = b"\0\0" + struct.pack("<iq", 0, 7) + b"\0\0"
        self.assertEqual(sc.pptrs(raw, 0, {0: ids(7)}), set())
        raw = struct.pack("<iq", 0, 7) + struct.pack("<iq", 0, 5)
        self.assertEqual(sc.pptrs(raw, 12, {0: ids(5, 7)}), {(0, 5)})


class Rules(unittest.TestCase):
    def test_refuses_bad_files(self):
        for bad in ({"format": 1}, {"format": 2, "extra": 1}, {"format": 2, "ref_walkers": ["A"]},
                    {"format": 2, "ref_walkers": {"A": 0}}, {"format": 2, "reviewed": {"A": "why"}},
                    {"format": 2, "reviewed": {"walk A": ""}}, {"format": 2, "self_walkers": "A"},
                    {"format": 2, "animator_swappers": ["A"]}, {"format": 2, "animator_swappers": {"A": "mine"}}):
            with tempfile.TemporaryDirectory() as folder, self.assertRaises(sc.CutError, msg=bad):
                sc.load_rules(write_file(folder, "r.json", json.dumps(bad)))

    def test_bad_scan_line(self):
        with tempfile.TemporaryDirectory() as folder, self.assertRaises(sc.CutError):
            sc.Scan(write_file(folder, "w.tsv", "bogus\tA\n"))

    def test_check_covers_by_kind(self):
        r = rules_of(self_walkers=["A"], ref_walkers={"B": 2}, reviewed={"global C": "only reads"})
        s = scan_of(("walk", "x", "A", "m", "Transform.GetChild", "self"),
                    ("walk", "x", "B", "m", "Transform.Find", "field:x"),
                    ("global", "x", "C", "m", "Resources.FindObjectsOfTypeAll", "-"),
                    ("sibling", "x", "A", "m", "Transform.GetSiblingIndex", "self"))
        self.assertEqual([(k, c) for k, c, _, _ in sc.check(r, s)], [("sibling", "A")])


class Findings(unittest.TestCase):
    # 1. Runtime rebinding is a site of its own kind that only a review covers.
    def test_binding_needs_a_review(self):
        s = scan_of(("binding", "x", "Cut", "m", "PlayableDirector.SetGenericBinding", "sfield:d value=UnityEngine.Object"))
        self.assertEqual(len(sc.check(rules_of(animator_swappers={"Cut": "own"}), s)), 1)
        self.assertEqual(sc.check(rules_of(reviewed={"binding Cut": "binds its own brain"}), s), [])

    # 2. A swapper's Animators: its own hierarchy (an active child Animator) gets every clip.
    def test_swapper_reaches_child_animator(self):
        lv = FakeLevel({"S": {"scripts": ["Swapper"]}, "S/A": {"animator": []}, "S/A/C": {"active": False}})
        s = scan_of(("animation", "x", "Swapper", "m", "Animator.set_runtimeAnimatorController", "getcomp:self"))
        self.assertEqual(cut_paths(lv, rules_of(), s, {crc("C")}), ["S/A/C"])
        self.assertEqual(cut_paths(lv, rules_of(animator_swappers={"Swapper": "own"}), s, {crc("C")}), [])

    def test_swapper_scope(self):
        s = scan_of(("animation", "x", "Swapper", "m", "Animator.set_runtimeAnimatorController", "arg"))
        self.assertEqual(len(sc.check(rules_of(animator_swappers={"Swapper": "own"}), s)), 1)
        self.assertEqual(sc.check(rules_of(animator_swappers={"Swapper": "scene"}), s), [])
        # "scene": any Animator anywhere in any level, the swapper's object not even in this one.
        lv = FakeLevel({"P": {"animator": []}, "P/C": {"active": False}})
        self.assertEqual(cut_paths(lv, rules_of(animator_swappers={"Swapper": "scene"}), s, {crc("C")}), [])

    # 3. Rules cover derived classes, and "via <Helper>" the MonoBehaviours calling a helper.
    def test_rules_cover_derived_classes(self):
        lv = FakeLevel({"P": {"scripts": ["Derived"]}, "P/C": {"active": False}})
        s = scan_of(("type", "x", "Derived", "-", "Base;UnityEngine.MonoBehaviour", "-"),
                    ("walk", "x", "Derived", "m", "Transform.GetChild", "self"))
        self.assertEqual(sc.check(rules_of(self_walkers=["Base"]), s), [])
        self.assertEqual(cut_paths(lv, rules_of(self_walkers=["Base"]), s), [])
        self.assertEqual(cut_paths(lv, rules_of(), s), ["P/C"])

    def test_helper_walker_maps_to_its_callers(self):
        lv = FakeLevel({"P": {"scripts": ["I2.Loc.Localize"]}, "P/C": {"active": False}})
        s = scan_of(("walk", "x", "I2.Loc.Localize", "-", "via I2.Loc.LocalizeTarget_Child:Transform.GetChild", "via made"))
        # A rule naming the helper itself (a ScriptableObject) protects nothing and leaves the site uncovered.
        self.assertEqual(len(sc.check(rules_of(self_walkers=["I2.Loc.LocalizeTarget_Child"]), s)), 1)
        self.assertEqual(cut_paths(lv, rules_of(self_walkers=["I2.Loc.LocalizeTarget_Child"]), s), ["P/C"])
        for rule in (["I2.Loc.Localize"], ["via I2.Loc.LocalizeTarget_Child"]):
            self.assertEqual(sc.check(rules_of(self_walkers=rule), s), [])
            self.assertEqual(cut_paths(lv, rules_of(self_walkers=rule), s), [])

    def test_unowned_helper_needs_a_review(self):
        s = scan_of(("walk", "x", "Helper", "m", "Transform.GetChild", "arg|unowned"))
        self.assertEqual(len(sc.check(rules_of(self_walkers=["Helper"]), s)), 1)
        self.assertEqual(sc.check(rules_of(reviewed={"walk Helper": "called by nothing"}), s), [])

    # 4. Load effects (constructors, nested serialized objects) are sites keep_classes or a review must cover.
    def test_load_sites(self):
        s = scan_of(("load", "x", "Comp", "-", "via Node: stores Registry.all", "-"))
        self.assertEqual(len(sc.check(rules_of(), s)), 1)
        self.assertEqual(sc.check(rules_of(keep_classes=["Comp"]), s), [])
        lv = FakeLevel({"R": {}, "R/D": {"active": False}, "R/D/X": {"scripts": ["Comp"]}})
        self.assertEqual(cut_paths(lv, rules_of(keep_classes=["Comp"]), s), [])
        # A script no MonoScript names is unknown: kept.
        lv = FakeLevel({"R": {}, "R/D": {"active": False}, "R/D/X": {"scripts": [None]}})
        self.assertEqual(cut_paths(lv, rules_of(), s), [])

    # 5. A keep path keeps every ancestor subtree holding it.
    def test_keep_path_keeps_ancestors(self):
        lv = FakeLevel({"Root": {}, "Root/Dormant": {"active": False}, "Root/Dormant/MustKeep": {}})
        s = scan_of()
        self.assertEqual(cut_paths(lv, rules_of(), s), ["Root/Dormant"])
        self.assertEqual(cut_paths(lv, rules_of(keep_paths=["level7:Root/Dormant/MustKeep"]), s), [])
        self.assertEqual(cut_paths(lv, rules_of(keep_paths=["level8:Root/Dormant/MustKeep"]), s), ["Root/Dormant"])

    # 6. write starts from an empty output: a scene with no cuts any more leaves no file behind.
    def test_reset_output(self):
        out = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, out)
        (out / "files").mkdir()
        (out / "files" / "level3").write_bytes(b"stale")
        (out / "scene-cuts.json").write_text("{}", encoding="utf-8")
        sc.reset_output(out)
        self.assertFalse((out / "files").exists())
        self.assertFalse((out / "scene-cuts.json").exists())

    # 7. The manifest's proof inputs, against the current ones.
    def test_stale_inputs(self):
        doc = {"inputs": {"rules": "a", "data/level1": "b", "il/X.dll": "c"}}
        self.assertEqual(sc.stale_inputs(doc, dict(doc["inputs"])), [])
        self.assertEqual(sc.stale_inputs(doc, {"rules": "a", "data/level1": "B", "il/X.dll": "c", "new": "d"}),
                         ["data/level1", "new"])
        self.assertEqual(sc.stale_inputs({}, {"rules": "a"}), ["rules"])

    def test_input_digests(self):
        root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, root)
        data = root / "data"
        data.mkdir()
        (data / "level0").write_bytes(b"L0")
        (data / "sharedassets0.assets").write_bytes(b"S0")
        (data / "level0.resS").write_bytes(b"big")
        rules = write_file(root, "r.json", "{}")
        walkers = write_file(root, "w.tsv", "")
        d = sc.input_digests(data, rules, walkers, {"il/A.dll": "x"})
        self.assertIn("data/level0", d)
        self.assertIn("data/sharedassets0.assets", d)
        self.assertNotIn("data/level0.resS", d)
        self.assertEqual(d["il/A.dll"], "x")
        (data / "level0").write_bytes(b"L0 changed")
        self.assertEqual(sc.stale_inputs({"inputs": d}, sc.input_digests(data, rules, walkers, {"il/A.dll": "x"})),
                         ["data/level0"])

    # 8. The read-back check sees references to the cut objects' original ids.
    def test_dangling(self):
        raws = {1: struct.pack("<iq", 0, 5) + b"\0" * 4, 2: struct.pack("<iq", 0, 6), 3: struct.pack("<iq", 1, 5)}
        self.assertEqual(sc.dangling(raws, {5}), [(1, 5)])
        self.assertEqual(sc.dangling(raws, {9}), [])


class ActiveBinding(unittest.TestCase):
    def test_active_binding_pattern(self):
        path = 0x12345678
        b = struct.pack("<II", path, sc.ACTIVE_ATTR) + b"\0" * 12 + struct.pack("<i", 1) + b"\0\0\0\0"
        m = sc.ACTIVE_BINDING.search(b"xxxx" + b)
        self.assertIsNotNone(m)
        self.assertEqual(struct.unpack_from("<I", b"xxxx" + b, m.start() - 4)[0], path)


FIXTURE = r"""
using System;
using System.Collections.Generic;
using UnityEngine;
using UnityEngine.Playables;
using UnityEngine.Animations;

public static class Registry { public static int count; }
[Serializable] public class Node { public Node() { Registry.count++; } }
public class Holder : MonoBehaviour { public List<Node> nodes; }
public class MakesObject : MonoBehaviour { GameObject made = new GameObject("x"); }
public class Plain : MonoBehaviour { int[] a = new int[3]; Vector3 v = Vector3.one; }
public abstract class TargetSO : ScriptableObject { public abstract void Run(Transform t); }
public class ChildTarget : TargetSO { public override void Run(Transform t) { t.GetChild(0); } }
public class Loc : MonoBehaviour { public TargetSO target; void OnEnable() { target.Run(transform); } }
public class Swapper : MonoBehaviour {
    public Animator anim; public RuntimeAnimatorController c; public PlayableDirector d; public GameObject bound;
    void A() { anim.runtimeAnimatorController = c; }
    void B(Animator other) { other.runtimeAnimatorController = c; }
    void C(AnimatorOverrideController o, AnimationClip k, AnimationClip v) { o[k] = v; }
    void D(AnimationClip k) { k.SampleAnimation(gameObject, 0f); }
    void E() { d.SetGenericBinding(this, bound); d.SetReferenceValue(new PropertyName("x"), bound); }
    void F(PlayableGraph g, AnimationClip k) { AnimationClipPlayable.Create(g, k); }
    void G() { GetComponentInChildren<Animator>().runtimeAnimatorController = c; }
}
"""


@unittest.skipUnless(os.environ.get("RADICAL_SCENE_CUTS_UNITY"), "RADICAL_SCENE_CUTS_UNITY names no UnityEngine folder")
class WalkersScan(unittest.TestCase):
    def test_fixture(self):
        unity = Path(os.environ["RADICAL_SCENE_CUTS_UNITY"])
        cecil = Path(os.environ.get("RADICAL_SCENE_CUTS_CECIL") or unity.parent / "bin" / "RecoveredRepairs" / "Mono.Cecil.dll")
        csc = Path(os.environ.get("RADICAL_CSC") or r"C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe")
        d = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, d)
        (d / "Fixture.cs").write_text(FIXTURE, encoding="utf-8")
        refs = [f"-r:{unity / n}" for n in ("UnityEngine.CoreModule.dll", "UnityEngine.AnimationModule.dll",
                                            "UnityEngine.DirectorModule.dll", "mscorlib.dll", "netstandard.dll")
                if (unity / n).is_file()]
        subprocess.run([str(csc), "-nologo", "-nostdlib", "-target:library", f"-out:{d / 'Fixture.dll'}", *refs,
                        str(d / "Fixture.cs")], check=True, cwd=d)
        for n in ("UnityEngine.CoreModule.dll", "UnityEngine.AnimationModule.dll", "UnityEngine.DirectorModule.dll"):
            (d / n).write_bytes((unity / n).read_bytes())
        sc.scan(csc, cecil, [d / "Fixture.dll"], d / "w.tsv", d / "bin")
        s = sc.Scan(d / "w.tsv")
        lines = [l for l in s.sites]
        kinds = {(k, c, api.split(":")[-1] if api.startswith("via ") else api, on) for k, _, c, _, api, on in lines}
        self.assertIn(("animation", "Swapper", "Animator.set_runtimeAnimatorController", "sfield:anim"), kinds)
        self.assertIn(("animation", "Swapper", "Animator.set_runtimeAnimatorController", "arg"), kinds)
        self.assertIn(("animation", "Swapper", "Animator.set_runtimeAnimatorController", "getcomp:self"), kinds)
        apis = {api for k, _, c, _, api, _ in lines if c == "Swapper"}
        self.assertTrue({"AnimatorOverrideController.set_Item", "AnimationClip.SampleAnimation",
                         "PlayableDirector.SetGenericBinding", "PlayableDirector.SetReferenceValue",
                         "AnimationClipPlayable.Create"} <= apis, apis)
        self.assertTrue(any(k == "binding" and "value=UnityEngine.GameObject" in on for k, _, c, _, _, on in lines))
        self.assertIn(("walk", "Loc", "Transform.GetChild", "via"), kinds)  # the helper's ScriptableObject: data-made
        loads = {(c, api) for k, _, c, _, api, _ in lines if k == "load"}
        self.assertTrue(any(c == "Holder" and "Node" in a and "Registry" in a for c, a in loads), loads)
        self.assertTrue(any(c == "MakesObject" and "GameObject" in a for c, a in loads), loads)
        self.assertFalse(any(c == "Plain" for c, _ in loads), loads)
        self.assertEqual(s.bases.get("Loc", [])[:1], ["UnityEngine.MonoBehaviour"])


if __name__ == "__main__":
    unittest.main()
