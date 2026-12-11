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

    def rows(self, text):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "frames.tsv"
            p.write_text(text, encoding="utf-8", newline="\n")
            return frames.read(str(p))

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

    def test_preload_columns(self):
        # The loading-ahead columns (Radical's player/stats.h); a record without them reads as before.
        cols = ["tp_main_loads", "tp_preload_hits", "tp_preload_waits", "tp_main_load_ms", "tp_preload_wait_ms",
                "tp_preload_queued", "tp_preloaded", "tp_preload_wasted", "tp_preload_cancelled", "tp_worker_ms",
                "tp_prepared_mib"]
        header = HEADER.replace("tp_from_source\t", "tp_from_source\t" + "\t".join(cols) + "\t")
        rows = []
        for i in range(30):
            main, hits = (1, 4) if i == 20 else (0, 0)
            extra = [main, hits, 1 if hits else 0, 2.5 * main, 0, 3 if i == 12 else 0, 3 if i == 13 else 0,
                     1 if i == 25 else 0, 0, 6.0 if i == 13 else 0, 1.5]
            base = row(i, 10, loads=main + hits).rstrip("\n").split("\t")
            rows.append("\t".join(base[:15] + [str(v) for v in extra] + base[15:]) + "\n")
        rc, out = self.run_main(header + "".join(rows))
        self.assertEqual(rc, 0)
        self.assertIn("5 loads in 1 frames", out)
        self.assertIn("loading ahead: 1 loads on the main thread (in 1 frames, at most 2.50 ms in one), 4 from pages "
                      "prepared ahead (1 waited for); the worker prepared 3 (6 ms), 1 wasted, at most 1.5 MiB prepared", out)
        rc, out = self.run_main(header + "".join(rows), "--markdown")
        self.assertIn("| 1 / 4 (2.5 ms) | 3 (1 wasted) |", out)
        rc, out = self.run_main(HEADER + row(10, 5))
        self.assertNotIn("loading ahead", out)
        self.assertNotIn("decoding", self.run_main(header + "".join(rows))[1])

    def test_split_columns(self):
        # Where the loads' time went (Radical's player/stats.h): reading, SHA-256 and decoding, per thread.
        cols = ["tp_main_loads", "tp_preload_hits", "tp_preload_waits", "tp_main_load_ms", "tp_preload_wait_ms",
                "tp_preload_queued", "tp_preloaded", "tp_preload_wasted", "tp_preload_cancelled", "tp_worker_ms",
                "tp_prepared_mib", "tp_main_read_ms", "tp_main_hash_ms", "tp_main_decode_ms", "tp_worker_read_ms",
                "tp_worker_hash_ms", "tp_worker_decode_ms"]
        header = HEADER.replace("tp_from_source\t", "tp_from_source\t" + "\t".join(cols) + "\t")
        rows = []
        for i in range(20):
            extra = [0] * 11 + ([1.0, 2.0, 3.0, 4.0, 5.0, 6.0] if i in (12, 13) else [0] * 6)
            base = row(i, 10).rstrip("\n").split("\t")
            rows.append("\t".join(base[:15] + [str(v) for v in extra] + base[15:]) + "\n")
        rc, out = self.run_main(header + "".join(rows))
        self.assertEqual(rc, 0)
        # A record from before texture pack manifest format 7 has no open or held-back columns: they read 0.
        self.assertIn("main thread 0 ms opening files, 2 ms reading, 4 ms SHA-256, 6 ms decoding; worker 0 ms opening "
                      "files, 8 ms reading, 10 ms SHA-256, 12 ms decoding, 0 ms held back", out)
        # And with them.
        more = ["tp_main_open_ms", "tp_worker_open_ms", "tp_worker_gated_ms"]
        header2 = header.replace("tp_worker_decode_ms\t", "tp_worker_decode_ms\t" + "\t".join(more) + "\t")
        rows2 = []
        for r in rows:
            v = r.rstrip("\n").split("\t")
            k = 15 + len(cols)
            i = int(v[0])
            rows2.append("\t".join(v[:k] + (["0.5", "1.5", "2.5"] if i in (12, 13) else ["0", "0", "0"]) + v[k:]) + "\n")
        rc, out = self.run_main(header2 + "".join(rows2))
        self.assertEqual(rc, 0)
        self.assertIn("main thread 1 ms opening files, 2 ms reading, 4 ms SHA-256, 6 ms decoding; worker 3 ms opening "
                      "files, 8 ms reading, 10 ms SHA-256, 12 ms decoding, 5 ms held back", out)

    def test_stutter_from_frame_interval(self):
        # A record with frame_ms and no display columns: the dropped frames are estimated from the frame interval.
        header = "frame\twork_ms\tframe_ms\n"
        rows = "".join(f"{i}\t{12.0}\t{16.68 if i != 50 else 70.0}\n" for i in range(10, 210))
        st = frames.stutter(self.rows(header + rows))
        self.assertEqual(st['interval_col'], 'frame_ms')
        self.assertEqual(st['dropped_source'], 'estimated')
        self.assertEqual(st['dropped'], 3)  # 70 ms is four vblanks: three past the first
        self.assertEqual(st['over_33'], 1)
        self.assertAlmostEqual(st['frame_max'], 70.0)
        self.assertAlmostEqual(st['low1_fps'], 1000.0 / ((70.0 + 16.68) / 2), places=3)  # the slowest 2 of 200
        rc, out = self.run_main(header + rows)
        self.assertIn("stutter: frame interval (frame_ms) p50 16.68", out)
        self.assertIn("3 dropped frames (estimated)", out)

    def test_stutter_from_display(self):
        # The Vita's display columns: the repeats the display counted, and the longest picture on screen.
        header = "frame\twork_ms\tframe_ms\tdisp_flips\tdisp_vblanks\tdisp_missed\tdisp_max_ms\n"
        rows = []
        for i in range(10, 3610):  # 3600 frames, one a vblank: a minute
            missed = 2 if i in (100, 2000) else 0
            rows.append(f"{i}\t15\t16.68\t1\t1\t{missed}\t{16.68 * (1 + missed):.2f}\n")
        rc, out = self.run_main(header + "".join(rows))
        self.assertEqual(rc, 0)
        self.assertIn("4 dropped frames (display), 4.0 a minute, the longest on screen 50.0 ms", out)
        # The on-screen 1% low: the 36 slowest of 3600 pictures, the two at 50 ms and 34 at 16.68.
        self.assertIn(f"(on screen {1000.0 * 36 / (2 * 50.04 + 34 * 16.68):.1f})", out)
        self.assertNotIn("disp_missed", out)  # not listed among the peaks

    def test_stutter_leaves_out_screenshots(self):
        # RADICAL_RENDER_SHOT's read-back holds the display; from run.txt's shots when the record has no excluded_ms.
        header = "frame\twork_ms\tframe_ms\tdisp_flips\tdisp_vblanks\tdisp_missed\tdisp_max_ms\n"
        rows = "".join(f"{i}\t15\t16.68\t1\t{67 if i == 602 else 1}\t{66 if i == 602 else 0}\t"
                       f"{1117.0 if i == 602 else 16.68}\n" for i in range(10, 1010))
        st = frames.stutter(self.rows(header + rows), shots=(600,))
        self.assertEqual(st['dropped'], 0)
        self.assertAlmostEqual(st['shown_max_ms'], 16.68)
        self.assertEqual(frames.stutter(self.rows(header + rows))['dropped'], 66)

    def test_stutter_old_record(self):
        # A record from before frame_ms: the work time stands in for the interval.
        rc, out = self.run_main(HEADER + "".join(row(i, 10 + i % 5) for i in range(40)))
        self.assertIn("stutter: frame interval (work_ms)", out)

    def test_range_without_frames(self):
        rc, out = self.run_main(HEADER + row(0, 5), "100-200")
        self.assertEqual(rc, 0)
        self.assertIn("100-200: no frames", out)

    def test_short_run_default_range(self):
        rc, out = self.run_main(HEADER + "".join(row(i, 10 + i) for i in range(5)))
        self.assertEqual(rc, 0)
        self.assertIn("frames 0-4 (5)", out)
        self.assertNotIn("no frames", out)

    def test_hints_and_audio_primes(self):
        cols = ["frame", "work_ms", "tp_preload_hits", "tp_main_loads", "tp_preload_waits", "tp_main_load_ms",
                "tp_preloaded", "tp_preload_wasted", "tp_worker_ms", "tp_prepared_mib", "tp_hints",
                "tp_preload_promoted", "au_plays", "au_main_ms", "au_clip_reads", "au_read_ms", "au_opens",
                "au_open_ms", "au_file_ms", "au_start_ms", "au_worker_reads", "au_worker_opens", "au_worker_ms",
                "au_starts", "au_start_delay_ms", "au_waiting", "au_primes"]
        rows = ""
        for i in range(15):
            v = {c: 0 for c in cols}
            v["frame"], v["work_ms"] = i, 12.0
            if i == 12:
                v["tp_hints"], v["tp_preload_promoted"], v["au_primes"] = 3, 2, 4
            rows += "\t".join(str(v[c]) for c in cols) + "\n"
        rc, out = self.run_main("\t".join(cols) + "\n" + rows)
        self.assertEqual(rc, 0)
        self.assertIn("3 hints (2 promoted)", out)
        self.assertIn("4 primed", out)


class GcColumns(unittest.TestCase):
    """The Vita host's GC columns: summed and their worst frame, not shown as peaks."""

    def test_gc_summary(self):
        header = "frame\twork_ms\tgc_heap_mib\tgc_collections\tgc_ms\tgc_pause_ms\n"
        rows = "".join(f"{i}\t{10 + i}\t{20 + i}\t{1 if i in (12, 15) else 0}\t{80.0 if i in (12, 15) else 0}\t"
                       f"{30.0 if i == 12 else 25.0 if i == 15 else 0}\n" for i in range(20))
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "frames.tsv"
            p.write_text(header + rows, encoding="utf-8")
            s = frames.summarize(frames.read(p), 10, 19)
            self.assertEqual((s["gc_collections"], s["gc_frames"], s["gc_ms"], s["gc_pause_ms"], s["gc_pause_ms_max"]),
                             (2, 2, 160.0, 55.0, 30.0))
            self.assertEqual(list(s["peaks"]), ["gc_heap_mib"])
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                frames.main([str(p)])
            self.assertIn("GC: 2 collections in 2 frames, 160.0 ms (at most 80.0 in a frame), the world stopped 55.0 ms",
                          out.getvalue())

    def test_audio_summary(self):
        cols = ["frame", "work_ms", "au_plays", "au_clip_reads", "au_opens", "au_main_ms", "au_start_ms", "au_read_ms",
                "au_open_ms", "au_file_ms", "au_worker_reads", "au_worker_opens", "au_worker_ms", "au_starts",
                "au_start_delay_ms", "au_waiting", "c_heap_used_mib"]
        rows = ""
        for i in range(20):
            first = i == 14
            v = {"frame": i, "work_ms": 16.5, "au_plays": 2 if first else 0, "au_clip_reads": 1 if first else 0,
                 "au_opens": 2 if first else 0, "au_main_ms": 9.5 if first else 0.25, "au_start_ms": 0,
                 "au_read_ms": 4.0 if first else 0, "au_open_ms": 5.0 if first else 0, "au_file_ms": 6.0 if first else 0,
                 "au_worker_reads": 0, "au_worker_opens": 1 if i == 15 else 0, "au_worker_ms": 3.0 if i == 15 else 0,
                 "au_starts": 2 if i == 15 else 0, "au_start_delay_ms": 21.3 if i == 15 else 0,
                 "au_waiting": 1 if first else 0, "c_heap_used_mib": 40}
            rows += "\t".join(str(v[c]) for c in cols) + "\n"
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "frames.tsv"
            p.write_text("\t".join(cols) + "\n" + rows, encoding="utf-8")
            s = frames.summarize(frames.read(p), 10, 19)
            self.assertEqual((s["au_plays"], s["au_main_ms_max"], s["au_main_worst_frame"], s["au_clip_reads"],
                              s["au_worker_opens"], s["au_start_delay_max"], s["au_waiting_max"]),
                             (2, 9.5, 14, 1, 1, 21.3, 1))
            self.assertEqual(list(s["peaks"]), ["c_heap_used_mib"])
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                frames.main([str(p)])
            self.assertIn("audio: 2 plays, the main thread 11.75 ms"[:28], out.getvalue())
            self.assertIn("at most 9.5 in a frame, frame 14", out.getvalue())
            self.assertIn("2 voices started, the longest delay 21.3 ms", out.getvalue())


if __name__ == "__main__":
    unittest.main()
