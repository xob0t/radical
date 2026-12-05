"""tools/recovered/build.py: a replacement's references. A pack assembly built from a replacement earlier in the
pack's order is referenced as built (the repair stage's il folder); any other reference, or one to a later
replacement, resolves to the shipped copy.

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


def asm(name, refs=None):
    rep = SimpleNamespace(references=refs) if refs is not None else None
    return SimpleNamespace(name=name, replacement=rep)


class ReplacementReferences(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.shipped = root / "rewind" / "assemblies"
        self.il = root / "il"
        self.shipped.mkdir(parents=True)
        self.il.mkdir()
        for name in ("mscorlib.dll", "Middleware.dll", "Game.dll", "Later.dll"):
            (self.shipped / name).write_bytes(b"shipped " + name.encode())
        for name in ("Middleware.dll", "Later.dll"):
            (self.il / name).write_bytes(b"built " + name.encode())

    def tearDown(self):
        self.tmp.cleanup()

    def paths(self, assemblies):
        pack = SimpleNamespace(is_mono=True, assemblies=assemblies)
        return SimpleNamespace(unity=None, pack=pack, rewind_out=self.shipped.parent, il=self.il)

    def test_an_earlier_replacement_is_referenced_as_built(self):
        compat = asm("Compat", ["mscorlib.dll", "Middleware.dll", "Game.dll", "Later.dll"])
        p = self.paths([asm("Middleware", ["mscorlib.dll"]), compat, asm("Game"), asm("Later", ["mscorlib.dll"])])
        got = [f.read_bytes() for f in build.resolve_replacement_references(p, compat)]
        self.assertEqual(got, [b"shipped mscorlib.dll", b"built Middleware.dll", b"shipped Game.dll",
                               b"shipped Later.dll"])

    def test_before_the_repair_stage_the_shipped_copy_stands_in(self):
        (self.il / "Middleware.dll").unlink()
        compat = asm("Compat", ["Middleware.dll"])
        p = self.paths([asm("Middleware", ["mscorlib.dll"]), compat])
        got = [f.read_bytes() for f in build.resolve_replacement_references(p, compat)]
        self.assertEqual(got, [b"shipped Middleware.dll"])


if __name__ == "__main__":
    unittest.main()
