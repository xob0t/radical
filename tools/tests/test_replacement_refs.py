"""tools/recovered/build.py: a replacement's references (resolve_replacement_references).

The repair stage builds referenced pack assemblies before their consumers. A replacement can use
earlier replacements and repaired dependencies, including assemblies opted out with --recovered.
Preflight must validate these references without reading stale files. Later stages must resolve
the same bytes as the compiler.

    python -I -m unittest discover -s tools/tests
"""

import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

sys.dont_write_bytecode = True
_root = Path(__file__).resolve().parents[1] / "recovered"
sys.path.insert(0, str(_root))
_spec = importlib.util.spec_from_file_location("recovered_build", _root / "build.py")
build = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(build)


def asm(name, refs=None, new=False):
    rep = SimpleNamespace(references=refs, new_assembly=new) if refs is not None else None
    return SimpleNamespace(name=name, replacement=rep)


class ReplacementReferences(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.shipped = root / "rewind" / "assemblies"
        self.il = root / "il"
        self.out = root / "out"
        for d in (self.shipped, self.il, self.out):
            d.mkdir(parents=True)
        for name in ("mscorlib.dll", "Middleware.dll", "Game.dll"):
            (self.shipped / name).write_bytes(b"shipped " + name.encode())
        # Pack order: Middleware (replaced), Addon (pack-added, no shipped copy), Compat (uses both), Game.
        self.middleware = asm("Middleware", ["mscorlib.dll"])
        self.addon = asm("Addon", ["mscorlib.dll"], new=True)
        self.compat = asm("Compat", ["mscorlib.dll", "Middleware.dll", "Addon.dll", "Game.dll"], new=True)
        self.pack = [self.middleware, self.addon, self.compat, asm("Game")]
        self.selected = ["Addon", "Compat", "Middleware"]

    def tearDown(self):
        self.tmp.cleanup()

    def paths(self):
        pack = SimpleNamespace(is_mono=True, assemblies=self.pack)
        return SimpleNamespace(try_tool=lambda name: None, pack=pack, rewind_out=self.shipped.parent, il=self.il)

    def produce(self, *names):
        produced = {}
        for n in names:
            f = self.out / f"{n}.dll"
            f.write_bytes(b"built " + n.encode())
            produced[n] = f
        return produced

    def resolve(self, a, selected=None, produced=None):
        return build.resolve_replacement_references(self.paths(), a, self.selected if selected is None else selected,
                                                    produced)

    def test_compiling_uses_repaired_dependencies_and_earlier_replacements(self):
        got = self.resolve(self.compat, produced=self.produce("Game", "Middleware", "Addon"))
        self.assertEqual([f.read_bytes() for f in got],
                         [b"shipped mscorlib.dll", b"built Middleware", b"built Addon", b"built Game"])

    def test_preflight_ignores_stale_pack_outputs(self):
        (self.il / "Middleware.dll").write_bytes(b"stale")
        (self.il / "Game.dll").write_bytes(b"stale")
        got = self.resolve(self.compat)
        self.assertEqual(got[1:], [None, None, None])
        self.assertEqual(got[0].read_bytes(), b"shipped mscorlib.dll")

    def test_a_pack_added_dependency_must_have_been_built_by_this_run(self):
        with self.assertRaises(build.Refused):
            self.resolve(self.compat, produced=self.produce("Game", "Middleware"))  # no Addon output yet

    def test_recovered_uses_the_repaired_dependency(self):
        selected = ["Addon", "Compat"]  # --recovered Middleware
        produced = self.produce("Middleware", "Game", "Addon")
        produced["Middleware"].write_bytes(b"repaired original")
        compiled = self.resolve(self.compat, selected, produced)
        self.assertEqual(compiled[1].read_bytes(), b"repaired original")
        for f in produced.values():
            (self.il / f.name).write_bytes(f.read_bytes())
        checked = self.resolve(self.compat, selected, build.repair_outputs(self.paths(), selected))
        self.assertEqual(build.replacement_reference_record(compiled), build.replacement_reference_record(checked))

    def test_a_replacement_cannot_reference_itself(self):
        selfref = asm("Compat", ["Compat.dll"], new=True)
        self.pack[2] = selfref
        with self.assertRaises(build.Refused):
            self.resolve(selfref)

    def test_record_and_check_agree(self):
        # The finished repair has outputs for every pack assembly, including
        # Game, whose repaired bytes can differ from the shipped copy.
        produced = self.produce("Middleware", "Addon", "Game")
        record = build.replacement_reference_record(self.resolve(self.compat, produced=produced))
        # A later stage checks against the repair stage's outputs in il.
        for n, f in produced.items():
            (self.il / f.name).write_bytes(f.read_bytes())
        check = build.replacement_reference_record(
            self.resolve(self.compat, produced=build.repair_outputs(self.paths(), self.selected)))
        self.assertEqual(record, check)
        self.assertEqual(record["Game.dll"], build.sha256(produced["Game"]))
        for name in ("Addon.dll", "Game.dll"):
            with self.subTest(name=name):
                path = self.il / name
                original = path.read_bytes()
                path.write_bytes(b"rebuilt differently")
                changed = build.replacement_reference_record(
                    self.resolve(self.compat, produced=build.repair_outputs(self.paths(), self.selected)))
                self.assertNotEqual(record[name], changed[name])
                path.write_bytes(original)


if __name__ == "__main__":
    unittest.main()
