"""tools/first_use.py make: a list from traces that read no texels (the null renderer) is refused.

    python -I -m unittest discover -s tools/tests
"""

import contextlib
import importlib.util
import io
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
_spec = importlib.util.spec_from_file_location("first_use", Path(__file__).resolve().parents[1] / "first_use.py")
first_use = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(first_use)

HEAD = ("# radical first-use trace v1\n"
        "# seq\tframe\tphase\tscene\tdepth\tkind\tfile\tpath_id\tclass\tsize\tms\tio_ms\tname\n")
OBJ = "1\t500\trun\tGhostLevel\t0\tobj\tresources.assets\t300\t28\t160\t0.5\t0.1\tBreakFrame_Distortion_ 1\n"
TEX = "2\t500\trun\tGhostLevel\t0\ttex\tresources.assets\t300\t28\t160\t7.0\t0.0\tBreakFrame_Distortion_ 1\n"


class FirstUseMakeTest(unittest.TestCase):
    def make(self, body, *extra):
        with tempfile.TemporaryDirectory() as d:
            trace = Path(d) / "trace.tsv"
            trace.write_text(HEAD + body, encoding="utf-8")
            out = Path(d) / "list.txt"
            argv = sys.argv
            sys.argv = ["first_use.py", "make", str(trace), "-o", str(out), *extra]
            try:
                with contextlib.redirect_stdout(io.StringIO()):
                    first_use.main()
            finally:
                sys.argv = argv
            return out.read_text(encoding="utf-8")

    def test_refuses_traces_without_texels(self):
        with self.assertRaises(SystemExit) as e:
            self.make(OBJ)
        self.assertIn("no texture reads", str(e.exception))

    def test_lists_textures(self):
        text = self.make(OBJ + TEX)
        self.assertIn("GhostLevel\ttex\tresources.assets\t300\tL\t28\t160\tBreakFrame_Distortion_ 1", text)

    def test_allow_no_textures(self):
        text = self.make(OBJ, "--allow-no-textures")
        self.assertNotIn("\ttex\t", text)
        self.assertIn("GhostLevel\tobj\t", text)


if __name__ == "__main__":
    unittest.main()
