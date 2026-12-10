"""tools/spikes.py on a small record and log: a GPU wait, a FixedUpdate catch-up with its profile, a first-use load,
and a missed vblank traced back to its frame.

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
_tools = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(_tools))
_spec = importlib.util.spec_from_file_location("spikes", _tools / "spikes.py")
spikes = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(spikes)

COLS = ["frame", "work_ms", "frame_ms", "fixed_steps", "instantiated", "objects_loaded", "gpu_wait_ms",
        "tp_main_load_ms", "disp_missed"]

LOG = """I stats    slow frame 30: 72.5 ms; GC used 40.0 to 40.1 MiB
I profile  frame 30: 72.5 ms of work; 72.1 ms in timed scopes, 0.4 ms outside them (...); 9 counters, by self time:
I profile       15.60 ms self    15.60 ms total      30 calls  physics2d: trigger_pairs
I profile        7.11 ms self    60.00 ms total      30 calls  physics2d: fixed_update
I profile        5.00 ms self    62.00 ms total       1 calls  player: FixedUpdate
I profile       30.00 ms self    30.00 ms total     630 calls  script: [Assembly-CSharp] Boss.FixedUpdate
I profile        1.00 ms self     1.00 ms total       1 calls  render: overlay_canvases
I profile        2.00 ms self                         40 calls  (4 more counters)
I Debug    next line
I profile  frame 40: 60.0 ms of work; 59.0 ms in timed scopes, 1.0 ms outside them (...); 3 counters, by self time:
I profile       30.00 ms self    30.00 ms total      12 calls  io: read
I profile       14.00 ms self    44.00 ms total      40 calls  load MonoBehaviour
I profile        1.00 ms self     1.00 ms total       1 calls  render: present
"""


def row(frame, work=16.0, steps=1, gpu=0.0, load=0.0, missed=0, loaded=0):
    return [frame, work, 16.7, steps, 0, loaded, gpu, load, missed]


class SpikesTest(unittest.TestCase):
    def run_main(self, rows, *args):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d)
            (p / "frames.tsv").write_text("\t".join(COLS) + "\n" + "".join(
                "\t".join(str(v) for v in r) + "\n" for r in rows), encoding="utf-8")
            (p / "radical.log").write_text(LOG, encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = spikes.main([str(p), "--window", "10-90", "--frames", *args])
        return rc, out.getvalue()

    def test_classes(self):
        rows = [row(f) for f in range(10, 91)]
        rows[20 - 10] = row(20, work=34.0, gpu=18.0)                       # a present that waited for the display
        rows[30 - 10] = row(30, work=72.5, steps=30)                       # 30 steps: the catch-up
        rows[40 - 10] = row(40, work=60.0, loaded=300)                     # first-use loads
        rows[50 - 10] = row(50, work=26.0)                                 # under the threshold, but the
        rows[52 - 10] = row(52, missed=2)                                  # display repeated a picture after it
        rc, out = self.run_main(rows)
        self.assertEqual(rc, 0)
        self.assertIn("4 spikes", out)
        self.assertRegex(out, r"f20: .*: gpu-wait;")
        self.assertRegex(out, r"f30: .*: catch-up;")
        self.assertRegex(out, r"f40: .*: io;")
        self.assertRegex(out, r"f50: .*: over-budget; .*\[no profile\]")  # the slowest of f50-f52, under --ms
        self.assertNotIn("f52:", out)
        table = out.split("spikes by class")[1]
        self.assertLess(table.index("catch-up"), table.index("gpu-wait"))  # ranked by time over the median

    def test_screenshot_frames_left_out(self):
        # A screenshot's read-back (excluded_ms) holds the display: its repeats and the frames after aren't spikes.
        cols = COLS + ["excluded_ms"]
        rows = [row(f) + [0.0] for f in range(10, 91)]
        rows[60 - 10] = row(60) + [1100.0]
        rows[62 - 10] = row(62, missed=66) + [0.0]
        with tempfile.TemporaryDirectory() as d:
            p = Path(d)
            (p / "frames.tsv").write_text("\t".join(cols) + "\n" + "".join(
                "\t".join(str(v) for v in r) + "\n" for r in rows), encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                spikes.main([str(p), "--window", "10-90"])
        self.assertIn("0 spikes", out.getvalue())
        self.assertIn("0 dropped frames (display)", out.getvalue())

    def test_profiles(self):
        p = spikes.read_profiles(LOG)
        self.assertEqual(sorted(p), [30, 40])
        self.assertEqual(p[30]["counters"]["script: Boss.FixedUpdate"], (30.0, 30.0, 630))
        self.assertAlmostEqual(p[30]["rest_ms"], 2.0)
        self.assertNotIn("Debug", " ".join(p[30]["counters"]))


if __name__ == "__main__":
    unittest.main()
