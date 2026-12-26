"""tools/recovered/build.py: a replacement's references (resolve_replacement_references).

A reference to a pack assembly this build replaces, earlier in the pack's order, is to that replacement as this
repair run built it; before anything is built it resolves to None and nothing is read for it (not a stale il file,
not a shipped copy a pack-added assembly doesn't have). An assembly opted out with --recovered, and everything
else, resolves to the shipped bytes. A replacement can't reference itself. The repair stage's record and the later
stages' check resolve the same way.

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

    def test_compiling_takes_earlier_replacements_from_this_run(self):
        got = self.resolve(self.compat, produced=self.produce("Middleware", "Addon"))
        self.assertEqual([f.read_bytes() for f in got],
                         [b"shipped mscorlib.dll", b"built Middleware", b"built Addon", b"shipped Game.dll"])

    def test_preflight_reads_nothing_for_them_even_with_a_stale_il(self):
        (self.il / "Middleware.dll").write_bytes(b"stale")
        got = self.resolve(self.compat)
        self.assertEqual(got[1:3], [None, None])  # Middleware and the pack-added Addon: validated, not read
        self.assertEqual(got[0].read_bytes(), b"shipped mscorlib.dll")

    def test_a_pack_added_dependency_must_have_been_built_by_this_run(self):
        with self.assertRaises(build.Refused):
            self.resolve(self.compat, produced=self.produce("Middleware"))  # no Addon output yet

    def test_a_dependency_opted_out_with_recovered_is_the_shipped_copy(self):
        compat = asm("Compat", ["Middleware.dll"], new=True)
        self.pack[2] = compat
        got = self.resolve(compat, selected=["Compat"], produced={})
        self.assertEqual([f.read_bytes() for f in got], [b"shipped Middleware.dll"])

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
        (self.il / "Addon.dll").write_bytes(b"rebuilt differently")
        changed = build.replacement_reference_record(
            self.resolve(self.compat, produced=build.repair_outputs(self.paths(), self.selected)))
        self.assertNotEqual(record, changed)


if __name__ == "__main__":
    unittest.main()
