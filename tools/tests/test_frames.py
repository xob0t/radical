"""tools/frames.py on records a run can leave: complete, empty (no header), a header alone, and a last row cut short by
a crash.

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
_spec = importlib.util.spec_from_file_location("frames", Path(__file__).resolve().parents[1] / "frames.py")
frames = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(frames)

HEADER = ("frame\twork_ms\ttrim_ms\tdraw_mesh\tdevice_draws\ttp_resident_mib\ttp_in_flight_mib\ttp_drawn\ttp_loads\t"
          "tp_evictions\ttp_waits\ttp_load_ms\ttp_wait_ms\ttp_redirected\ttp_from_source\thost_ms\tcdram_used_mib\n")


def row(frame, work, loads=0):
    return "\t".join(str(v) for v in (frame, work, 0.1, 10, 5, 3.5, 0, 2, loads, 0, 0, 1.5 * loads, 0, 8, 0, 0.02,
                                      40 + frame % 3)) + "\n"


class FramesTest(unittest.TestCase):
    def run_main(self, text, *args):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "frames.tsv"
            p.write_text(text, encoding="utf-8", newline="\n")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = frames.main([str(p), *args])
        return rc, out.getvalue()

    def test_complete(self):
        rc, out = self.run_main(HEADER + "".join(row(i, 10 + i % 5, loads=3 if i == 20 else 0) for i in range(40)))
        self.assertEqual(rc, 0)
        self.assertIn("frames 10-39 (30)", out)
        self.assertIn("3 loads in 1 frames", out)
        self.assertIn("cdram_used_mib 42.0", out)

    def test_empty(self):
        rc, out = self.run_main("")
        self.assertEqual(rc, 1)
        self.assertIn("empty, no header", out)

    def test_header_only(self):
        rc, out = self.run_main(HEADER)
        self.assertEqual(rc, 0)
        self.assertIn("a header and no frames", out)

    def test_cut_short(self):
        text = HEADER + "".join(row(i, 12) for i in range(15)) + "15\t12.5\t0.1\t10"  # the crash cut the last row
        rc, out = self.run_main(text)
        self.assertEqual(rc, 0)
        self.assertIn("1 row(s) cut short", out)
        self.assertIn("frames 10-14 (5)", out)

    def test_range_without_frames(self):
        rc, out = self.run_main(HEADER + row(0, 5), "100-200")
        self.assertEqual(rc, 0)
        self.assertIn("100-200: no frames", out)


if __name__ == "__main__":
    unittest.main()
