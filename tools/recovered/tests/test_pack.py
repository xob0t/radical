"""Tests for the game pack loader (tools/recovered/pack.py, docs/game-pack.md) on synthetic packs.

    python -I -m unittest discover -s tools/recovered/tests -v

A full pack loads with its paths resolved against the pack folder and ${NAME} taken from the environment; the driver
options come out as the driver reads them. Unknown or missing keys, a wrong format, an unset variable, a glob that
matches nothing, a path out of the game install, a bad hash, two assemblies of the same name, two "*" rule sets, a
replacement bound by an assembly the pack doesn't have, passes with no sources: each is refused.

Everything is written under work/tests/recovered/pack.
"""

import copy
import json
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from helpers import fresh  # noqa: E402

import pack as packs  # noqa: E402

H = "a" * 64
FULL = {
    "format": 1,
    "name": "demo",
    "game": {
        "install": "${DEMO_GAME}",
        "binary": "GameAssembly.dll",
        "metadata": "Demo_Data/il2cpp_data/Metadata/global-metadata.dat",
        "steam_api": "Demo_Data/Plugins/x86_64/steam_api64.dll",
        "builds": [{"name": "v1", "binary": H, "metadata": "b" * 64}],
    },
    "toolchain": {"engine": "${DEMO_TOOLS}/engine", "cecil": "${DEMO_TOOLS}/Mono.Cecil.dll"},
    "rules": ["${DEMO_TOOLS}/rules/*.cs", "rules/*.cs"],
    "pass_sources": ["passes/*.cs"],
    "gate": "gate.txt",
    "assemblies": [
        {"name": "Game", "rules": "*", "passes": ["Cut"], "forbid": ["Store"], "forbid_native": ["store_api"]},
        {"name": "Lib", "rules": "Lib_", "replacement": {"sources": ["lib/*.cs"], "references": ["mscorlib.dll"],
                                                          "bound_by": ["Game"]}},
        {"name": "Plain"},
    ],
}


class PackLoad(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = fresh("pack")
        cls.tools = cls.root / "tools"
        for d, names in ((cls.tools / "rules", ["B.cs", "A.cs"]), (cls.root / "p" / "rules", ["Own.cs"]),
                         (cls.root / "p" / "passes", ["Cut.cs"]), (cls.root / "p" / "lib", ["Lib.cs", "Keys.cs"])):
            d.mkdir(parents=True)
            for n in names:
                (d / n).write_text("// synthetic\n", encoding="utf-8")
        (cls.root / "p" / "gate.txt").write_text("", encoding="utf-8")
        cls.env = {"DEMO_GAME": str(cls.root / "game"), "DEMO_TOOLS": str(cls.tools)}

    def write(self, data, name="p"):
        d = self.root / name
        d.mkdir(exist_ok=True)
        (d / "game-pack.json").write_text(json.dumps(data), encoding="utf-8")
        return d

    def refused(self, change, text):
        data = copy.deepcopy(FULL)
        change(data)
        with self.assertRaises(packs.PackError) as e:
            packs.load(self.write(data), self.env)
        self.assertIn(text, str(e.exception))

    def test_full(self):
        p = packs.load(self.write(FULL), self.env)
        self.assertEqual(p.name, "demo")
        self.assertEqual(p.install, self.root / "game")
        self.assertEqual(p.metadata, Path("Demo_Data/il2cpp_data/Metadata/global-metadata.dat"))
        self.assertEqual(p.builds, {(H, "b" * 64): "v1"})
        self.assertEqual(p.toolchain["engine"], (self.tools / "engine").resolve())
        self.assertEqual([f.name for f in p.rules], ["A.cs", "B.cs", "Own.cs"])  # each pattern sorted, in list order
        self.assertEqual([f.name for f in p.pass_sources], ["Cut.cs"])
        self.assertEqual(p.names(), ["Game", "Lib", "Plain"])
        self.assertEqual([f.name for f in p.assembly("Lib").replacement.sources], ["Keys.cs", "Lib.cs"])
        self.assertEqual(p.driver_args(p.assembly("Game")),
                         ["--rules", "*", "--rules-except", "Lib_", "--pass", "Cut", "--forbid", "Store",
                          "--forbid-native", "store_api"])
        self.assertEqual(p.driver_args(p.assembly("Lib")), ["--rules", "Lib_"])
        self.assertEqual(p.driver_args(p.assembly("Plain")), ["--rules", "-"])

    def test_manifest_path_or_folder(self):
        d = self.write(FULL)
        self.assertEqual(packs.load(d / "game-pack.json", self.env).dir, packs.load(d, self.env).dir)

    def test_no_manifest(self):
        with self.assertRaises(packs.PackError):
            packs.load(self.root / "nothing-here", self.env)

    def test_unknown_key(self):
        self.refused(lambda d: d.update(extra=1), "unknown key extra")
        self.refused(lambda d: d["assemblies"][0].update(rule="*"), "unknown key rule")

    def test_missing_key(self):
        self.refused(lambda d: d["game"].pop("metadata"), "missing metadata")

    def test_format(self):
        self.refused(lambda d: d.update(format=2), "format")

    def test_unset_variable(self):
        self.refused(lambda d: d["rules"].append("${NOT_SET_ANYWHERE}/x.cs"), "${NOT_SET_ANYWHERE} is not set")

    def test_glob_matches_nothing(self):
        self.refused(lambda d: d["rules"].append("rules/*.txt"), "matches no file")

    def test_outside_install(self):
        self.refused(lambda d: d["game"].update(binary="../GameAssembly.dll"), "inside the game install")
        self.refused(lambda d: d["game"].update(steam_api="C:/x/steam_api64.dll"), "inside the game install")

    def test_bad_hash(self):
        self.refused(lambda d: d["game"]["builds"][0].update(binary="A" * 64), "SHA-256")

    def test_duplicate_assembly(self):
        self.refused(lambda d: d["assemblies"].append({"name": "Game"}), "listed twice")

    def test_two_catch_alls(self):
        self.refused(lambda d: d["assemblies"][2].update(rules="*"), "only one")

    def test_bound_by_unknown(self):
        self.refused(lambda d: d["assemblies"][1]["replacement"].update(bound_by=["Nope"]), "not another assembly")

    def test_passes_without_sources(self):
        self.refused(lambda d: d.pop("pass_sources"), "pass_sources lists no file")

    def test_forbids_itself(self):
        self.refused(lambda d: d["assemblies"][0].update(forbid=["Game"]), "forbids itself")


if __name__ == "__main__":
    unittest.main()
