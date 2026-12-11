"""tools/first_use.py make: a list from traces that read no texels (the null renderer) is refused; shader variants and
unaccounted reads; audio banks; and lazy, the game's frames' storage reads.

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

    def test_variants(self):
        kws = "ps _ALPHAPREMULTIPLY_ON _NORMALMAP EFFECT_BUMP " + " ".join(f"KEYWORD_{i}_ON" for i in range(12))
        run_var = f"4\t600\trun\tGhostLevel\t0\tvar\tresources.assets\t717\t48\t2\t0.3\t0.0\t{kws}\n"
        run_var2 = "5\t600\trun\tGhostLevel\t0\tvar\tresources.assets\t717\t48\t2\t0.3\t0.0\tvs _NORMALMAP EFFECT_BUMP\n"
        load_var = "6\t400\tload\tGhostLevel\t0\tvar\tresources.assets\t769\t48\t0\t5.0\t0.0\tvs FINALPASS\n"
        io_row = "7\t600\trun\tGhostLevel\t0\tio\tresources.assets\t48168960\t0\t4096\t0.1\t0.1\t\n"
        text = self.make(OBJ + TEX + run_var + run_var2 + load_var + io_row)
        # One line per pass, stage and keywords, the name whole; a variant the load itself made isn't listed.
        self.assertIn(f"GhostLevel\tvar\tresources.assets\t717\tL\t48\t2\t{kws}\n", text)
        self.assertIn("GhostLevel\tvar\tresources.assets\t717\tL\t48\t2\tvs _NORMALMAP EFFECT_BUMP\n", text)
        self.assertNotIn("FINALPASS", text)
        self.assertNotIn("\tio\t", text)
        self.assertNotIn("48168960", text)

    def test_banks(self):
        run_bank = "4\t72\trun\tEyesTreeLevel\t0\tbank\tEyesTree.bank\t0\t0\t45\t9.6\t9.5\t\n"
        again = "5\t90\trun\tEyesTreeLevel\t0\tbank\tEyesTree.bank\t0\t0\t45\t9.6\t9.5\t\n"
        load_bank = "6\t40\tload\tEyesTreeLevel\t0\tbank\tMasterMT.bank\t0\t0\t20\t9.0\t9.0\t\n"
        text = self.make(OBJ + TEX + run_bank + again + load_bank)
        # One line per scene and bank, opened ahead (L); a bank the scene's own load opened isn't listed.
        self.assertEqual(text.count("\tbank\t"), 1)
        self.assertIn("EyesTreeLevel\tbank\tEyesTree.bank\t0\tL\t0\t45\t\n", text)
        self.assertNotIn("MasterMT", text)
        with tempfile.TemporaryDirectory() as d:
            trace = Path(d) / "trace.tsv"
            trace.write_text(HEAD + run_bank, encoding="utf-8")
            self.assertEqual([r["seq"] for r in first_use.lazy_reads(first_use.read_trace(trace))], [4])

    def test_lazy(self):
        run_var = "4\t600\trun\tGhostLevel\t0\tvar\tresources.assets\t717\t48\t2\t0.3\t259.0\tvs X\n"
        io_row = "7\t601\trun\tGhostLevel\t0\tio\tresources.assets\t48168960\t0\t4096\t0.1\t0.1\t\n"
        quiet = "8\t602\trun\tGhostLevel\t0\ttex\tresources.assets\t9\t28\t160\t1.0\t0.0\tread ahead\n"
        with tempfile.TemporaryDirectory() as d:
            trace = Path(d) / "trace.tsv"
            trace.write_text(HEAD + TEX + run_var + io_row + quiet, encoding="utf-8")
            rows = first_use.lazy_reads(first_use.read_trace(trace))
            self.assertEqual([r["seq"] for r in rows], [4, 7])
            self.assertEqual(first_use.lazy_reads(first_use.read_trace(trace), after=600), rows[1:])


if __name__ == "__main__":
    unittest.main()
