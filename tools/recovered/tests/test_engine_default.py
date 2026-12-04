"""Tests for where build.py takes the repair engine from (docs/game-pack.md, "toolchain"): --engine on the command line,
else the pack's toolchain.engine, else Radical's own copy in tools/recovered/engine. No driver is built here.

    python -I -m unittest discover -s tools/recovered/tests -v

- a pack with no toolchain.engine, and no pack at all, gets tools/recovered/engine, through both Paths.engine and
  Paths.try_tool;
- a pack's toolchain.engine still wins over the built-in one, and --engine wins over both;
- a pack whose toolchain.engine names an unset ${NAME} is still an error (try_tool: None), not the built-in engine;
- the built-in engine has every file build.py compiles, and the repair stage's provenance digest of it is the one of
  those files.

Everything is written under work/tests/recovered/engine-default.
"""

import json
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from helpers import build, fresh  # noqa: E402

import pack as packs  # noqa: E402

PACK = {
    "format": 1,
    "name": "engine-default",
    "game": {"binary": "GameAssembly.dll", "metadata": "D_Data/il2cpp_data/Metadata/global-metadata.dat",
             "builds": [{"name": "v1", "binary": "a" * 64, "metadata": "b" * 64}]},
    "assemblies": [{"name": "Game"}],
}


def args(**kw):
    base = {"arch": "x64", "config": "Release", "recovered": [], "game": None, "engine": None, "cecil": None,
            "unity": None, "rewind": None, "signatures": None}
    base.update(kw)
    return type("A", (), base)()


class EngineDefault(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = fresh("engine-default")

    def load(self, name, toolchain=None, env=None):
        d = self.root / name
        d.mkdir(exist_ok=True)
        data = dict(PACK)
        if toolchain is not None:
            data["toolchain"] = toolchain
        (d / "game-pack.json").write_text(json.dumps(data), encoding="utf-8")
        return packs.load(d, env or {})

    def test_builtin_engine_is_complete(self):
        self.assertEqual(build.BUILTIN_ENGINE, (Path(build.__file__).resolve().parent / "engine"))
        for n in build.ENGINE_FILES:
            self.assertTrue((build.BUILTIN_ENGINE / f"{n}.cs").is_file(), n)
        self.assertTrue((build.BUILTIN_ENGINE / "README.md").is_file())

    def test_pack_without_engine(self):
        pack = self.load("omitted", {"cecil": "Mono.Cecil.dll"})
        self.assertIsNone(pack.tool("engine"))  # the pack itself still says nothing
        p = build.Paths(args(), pack)
        self.assertEqual(p.engine, build.BUILTIN_ENGINE)
        self.assertEqual(build.Paths(args(), pack).try_tool("engine"), build.BUILTIN_ENGINE)

    def test_no_toolchain_section(self):
        p = build.Paths(args(), self.load("no-toolchain"))
        self.assertEqual(p.try_tool("engine"), build.BUILTIN_ENGINE)
        self.assertIsNone(p.try_tool("cecil"))  # only the engine has a built-in default

    def test_no_pack(self):
        self.assertEqual(build.Paths(args(), None).engine, build.BUILTIN_ENGINE)
        self.assertEqual(build.Paths(args(), None).try_tool("engine"), build.BUILTIN_ENGINE)

    def test_pack_engine_wins(self):
        own = self.root / "own-engine"
        pack = self.load("explicit", {"engine": "${EXAMPLE_TOOLS}/repairs"}, env={"EXAMPLE_TOOLS": str(own)})
        self.assertEqual(build.Paths(args(), pack).engine, (own / "repairs").resolve())
        self.assertEqual(build.Paths(args(), pack).try_tool("engine"), (own / "repairs").resolve())

    def test_command_line_wins(self):
        given = self.root / "given"
        pack = self.load("explicit-cli", {"engine": "${EXAMPLE_TOOLS}/repairs"}, env={"EXAMPLE_TOOLS": str(self.root)})
        self.assertEqual(build.Paths(args(engine=str(given)), pack).engine, given.resolve())
        self.assertEqual(build.Paths(args(engine=str(given)), None).engine, given.resolve())

    def test_unset_variable_is_not_the_builtin(self):
        pack = self.load("unset", {"engine": "${RADICAL_TEST_UNSET_ENGINE}/repairs"}, env={})
        self.assertIsNone(build.Paths(args(), pack).try_tool("engine"))
        with self.assertRaises(SystemExit) as e:
            build.Paths(args(), pack).engine
        self.assertIn("RADICAL_TEST_UNSET_ENGINE", str(e.exception.code))

    def test_provenance_digest(self):
        p = build.Paths(args(), self.load("digest"))
        want = build.files_digest([build.BUILTIN_ENGINE / f"{n}.cs" for n in build.ENGINE_FILES])
        self.assertEqual(build.toolchain(p, ["engine"]), {"engine": want})


if __name__ == "__main__":
    unittest.main()
