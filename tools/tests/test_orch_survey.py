"""Tests for tools/orch/survey.py: 240x135 box distance, sequential execution, deltas, contact sheet, dry-run.

    python -I -m unittest discover -s tools/tests
"""

import importlib.util
import io
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from PIL import Image

sys.dont_write_bytecode = True
_spec = importlib.util.spec_from_file_location(
    "orch_survey", Path(__file__).resolve().parents[1] / "orch" / "survey.py"
)
survey = importlib.util.module_from_spec(_spec)
sys.modules["orch_survey"] = survey
_spec.loader.exec_module(survey)


def _save_solid(path: Path, rgb: tuple[int, int, int], size: tuple[int, int] = (480, 270)) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.new("RGB", size, rgb).save(path)
    return path


def _write_fake_logs(scene_work: Path, scene_name: str, *, frames: int, exceptions: int = 0) -> None:
    run_dir = scene_work / "run"
    run_dir.mkdir(parents=True, exist_ok=True)
    (run_dir / "radical.log").write_text(
        f"I scene: LoadScene(5 '{scene_name}') [frame 928]\n"
        "W assets: MonoBehaviour with a missing script (KnownMissing)\n"
        "W assets: MonoBehaviour with a missing script (RealMissing)\n",
        encoding="utf-8",
    )
    (run_dir / "icall-report.txt").write_text(
        f"Frames completed: {frames}\n"
        f"end of run: active scene '{scene_name}'\n\n"
        f"Managed exceptions ({exceptions} distinct)\n"
        "----------------------------------------\n\n"
        "Icalls called (120: 112 implemented, 8 stubbed)\n"
        "-----------------------------------------------\n\n",
        encoding="utf-8",
    )
    rows = ["frame\twork_ms\ttrim_ms"]
    for f in range(100, 120):
        rows.append(f"{f}\t{5.0 + (f % 4)}\t0.1")
    (run_dir / "frames.tsv").write_text("\n".join(rows) + "\n", encoding="utf-8")


class SurveyToolTest(unittest.TestCase):
    def test_image_distance_240x135_box_filter(self):
        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            black = _save_solid(tmp / "black.png", (0, 0, 0), (1920, 1080))
            white = _save_solid(tmp / "white.png", (255, 255, 255), (1920, 1080))
            tinted = _save_solid(tmp / "tinted.png", (10, 20, 30), (960, 540))

            self.assertEqual(survey.image_distance(black, black), 0.0)
            self.assertAlmostEqual(survey.image_distance(black, white), 255.0, places=5)
            self.assertAlmostEqual(survey.image_distance(black, tinted), 20.0, places=5)

            # 480x270 checkerboard of 0 and 200 -> 240x135 2x2 box average is uniform 100.
            checker_path = tmp / "checker.png"
            im = Image.new("RGB", (480, 270))
            px = im.load()
            for y in range(270):
                for x in range(480):
                    v = 200 if ((x + y) & 1) else 0
                    px[x, y] = (v, v, v)
            im.save(checker_path)
            mid = _save_solid(tmp / "mid100.png", (100, 100, 100), (480, 270))
            self.assertAlmostEqual(survey.image_distance(checker_path, mid), 0.0, places=3)

    def test_end_to_end_deltas_contact_sheet_and_analyze_only(self):
        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            game_dir = tmp / "game"
            game_dir.mkdir()
            asm = tmp / "GameAssembly.dll"
            asm.write_bytes(b"fake")
            schemas = tmp / "typetrees"
            schemas.mkdir()
            fake_exe = tmp / "radical.exe"
            fake_exe.write_bytes(b"fake")

            ref_dir = tmp / "ref"
            _save_solid(ref_dir / "SceneAlpha" / "s-1000.png", (100, 100, 100))
            _save_solid(ref_dir / "SceneAlpha" / "s-1500.png", (100, 100, 100))
            _save_solid(ref_dir / "SceneBeta" / "landmark-load+500.png", (50, 50, 50))
            _save_solid(ref_dir / "SceneGamma" / "shot-1200.png", (200, 200, 200))
            # Provide index.json so SceneBeta resolves its ref automatically without explicit "ref" in config.
            (ref_dir / "index.json").write_text(
                json.dumps(
                    {
                        "shots": {
                            "SceneBeta/landmark-load+500.png": {
                                "scene": "SceneBeta",
                                "radical_frame": 1428,
                                "file": "SceneBeta/landmark-load+500.png",
                            }
                        }
                    }
                ),
                encoding="utf-8",
            )

            cfg_path = tmp / "survey-config.json"
            cfg_path.write_text(
                json.dumps(
                    {
                        "game": str(game_dir),
                        "game_assembly": str(asm),
                        "schemas": str(schemas),
                        "fixed_dt": 50,
                        "env": {"PORT_DATA": "{base}/data"},
                        "ignore_missing_scripts": ["KnownMissing"],
                        "defaults": {"frames": 1600, "timing_window": [100, 119]},
                        "scenes": [
                            {
                                "name": "SceneAlpha",
                                "shots": [
                                    {"frame": 1000, "ref": "SceneAlpha/s-1000.png"},
                                    {"frame": 1500, "ref": "SceneAlpha/s-1500.png"},
                                ],
                            },
                            {
                                "name": "SceneBeta",
                                "frames": 1800,
                                "shots": [1428],
                            },
                            {
                                "name": "SceneGamma",
                                "shots": [1200],
                            },
                        ],
                    }
                ),
                encoding="utf-8",
            )

            prev_path = tmp / "prev.json"
            prev_path.write_text(
                json.dumps(
                    {
                        "schema_version": 1,
                        "scenes": {
                            "SceneAlpha": {"worst_distance": 15.0, "shots": [{"frame": 1000, "distance": 5.0}, {"frame": 1500, "distance": 15.0}]},
                            "SceneBeta": {"worst_distance": 2.0, "shots": [{"frame": 1428, "distance": 2.0}]},
                        },
                    }
                ),
                encoding="utf-8",
            )

            # Synthetic Radical RGB outputs per (scene, frame):
            # SceneAlpha: f=1000 dist 2.0, f=1500 dist 10.0 (improved by -5.0 vs prev 15.0)
            # SceneBeta:  f=1428 dist 30.0 (regressed by +28.0 vs prev 2.0)
            # SceneGamma: f=1200 dist 0.0 (new)
            fake_colors = {
                ("SceneAlpha", 1000): (102, 102, 102),
                ("SceneAlpha", 1500): (110, 110, 110),
                ("SceneBeta", 1428): (80, 80, 80),
                ("SceneGamma", 1200): (200, 200, 200),
            }
            calls: list[tuple[list[str], dict[str, str]]] = []

            def fake_runner(argv, env_ov, *, timeout_s, idle):
                calls.append((list(argv), dict(env_ov)))
                self.assertEqual(env_ov["RADICAL_WINDOW"], "hidden")
                self.assertEqual(env_ov["RADICAL_AUDIO"], "null")
                self.assertEqual(env_ov["RADICAL_FIXED_DT"], "50")
                self.assertEqual(env_ov["RADICAL_SYSTEM_LANGUAGE"], "English")
                self.assertTrue(env_ov["PORT_DATA"].endswith("data"))
                self.assertIn("--frames", argv)
                self.assertIn("--schemas", argv)
                self.assertIn("--game-assembly", argv)
                work_dir = Path(argv[argv.index("--work") + 1])
                scene_name = work_dir.name
                frames = int(argv[argv.index("--frames") + 1])
                _write_fake_logs(work_dir, scene_name, frames=frames, exceptions=1 if scene_name == "SceneBeta" else 0)
                for f_str in env_ov["RADICAL_RENDER_SHOT"].split(","):
                    f = int(f_str)
                    _save_solid(work_dir / "render" / f"shot-{f}-backbuffer.png", fake_colors[(scene_name, f)])
                return 0

            out_dir = tmp / "out"
            out_buf = io.StringIO()
            result = survey.run_survey(
                config_path=cfg_path,
                ref_dir=ref_dir,
                out_dir=out_dir,
                radical_exe=fake_exe,
                prev_json=prev_path,
                worst_n=2,
                process_runner=fake_runner,
                out=out_buf,
            )

            self.assertEqual(len(calls), 3)
            self.assertEqual(result["summary"]["scenes_total"], 3)
            self.assertEqual(result["summary"]["scenes_ok"], 3)
            self.assertEqual(result["summary"]["shots_compared"], 4)

            self.assertAlmostEqual(result["scenes"]["SceneAlpha"]["worst_distance"], 10.0, places=2)
            self.assertAlmostEqual(result["scenes"]["SceneAlpha"]["delta"], -5.0, places=2)
            self.assertEqual(result["scenes"]["SceneAlpha"]["missing_scripts"], 1)  # KnownMissing filtered out
            self.assertIsNotNone(result["scenes"]["SceneAlpha"]["timing_ms"])

            self.assertAlmostEqual(result["scenes"]["SceneBeta"]["worst_distance"], 30.0, places=2)
            self.assertAlmostEqual(result["scenes"]["SceneBeta"]["delta"], 28.0, places=2)
            self.assertEqual(result["scenes"]["SceneBeta"]["exceptions"], 1)

            self.assertAlmostEqual(result["scenes"]["SceneGamma"]["worst_distance"], 0.0, places=2)
            self.assertIsNone(result["scenes"]["SceneGamma"]["delta"])

            # Worst-2 ranking: #1 SceneBeta (30.0), #2 SceneAlpha (10.0)
            self.assertEqual([w["scene"] for w in result["worst"]], ["SceneBeta", "SceneAlpha"])
            sheet = out_dir / "worst-2.png"
            self.assertTrue(sheet.is_file())
            with Image.open(sheet) as im:
                self.assertEqual(im.size, (survey.TILE_HALF[0] * 2, (survey.TILE_HALF[1] + survey.TILE_CAPTION_H) * 2))

            self.assertTrue((out_dir / "survey.json").is_file())
            text = out_buf.getvalue()
            self.assertIn("Improved:", text)
            self.assertIn("Regressed:", text)
            self.assertIn("SceneBeta", text)

            # Analyze-only mode re-scores without spawning radical.exe again.
            calls.clear()
            res2 = survey.run_survey(
                config_path=cfg_path,
                ref_dir=ref_dir,
                out_dir=out_dir,
                radical_exe=fake_exe,
                prev_json=prev_path,
                worst_n=2,
                analyze_only=True,
                process_runner=fake_runner,
                out=io.StringIO(),
            )
            self.assertEqual(calls, [])
            self.assertEqual(res2["worst"], result["worst"])

    def test_refuses_missing_game_assembly_and_supports_dry_run(self):
        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            cfg_path = tmp / "cfg.json"
            cfg_path.write_text(
                json.dumps({"game": str(tmp), "scenes": [{"name": "S1", "frames": 100, "shots": [50]}]}),
                encoding="utf-8",
            )
            with self.assertRaises(survey.SurveyError) as ctx:
                survey.run_survey(config_path=cfg_path, ref_dir=tmp, out_dir=tmp / "out", dry_run=True)
            self.assertIn("game_assembly", str(ctx.exception))

            called = []
            buf = io.StringIO()
            res = survey.run_survey(
                config_path=cfg_path,
                ref_dir=tmp,
                out_dir=tmp / "out",
                allow_shipped_assembly=True,
                dry_run=True,
                process_runner=lambda *a, **kw: called.append(a) or 0,
                out=buf,
            )
            self.assertTrue(res["dry_run"])
            self.assertEqual(res["scenes_planned"], ["S1"])
            self.assertEqual(res["missing_refs"], 1)
            self.assertEqual(called, [])
            self.assertIn("RADICAL_WINDOW=hidden", buf.getvalue())
            self.assertIn("RADICAL_AUDIO=null", buf.getvalue())
            self.assertIn("--frames 100", buf.getvalue())
            self.assertFalse((tmp / "out").exists())

    def test_rejects_forbidden_extra_args(self):
        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            for bad in (
                ["--frames", "50"],
                ["--frames=50"],
                ["--work", "alt"],
                ["--work=alt"],
                ["--schemas", "alt"],
                ["--schemas=alt"],
            ):
                # Forbidden in scene extra_args
                cfg_path = tmp / "cfg_scene.json"
                cfg_path.write_text(
                    json.dumps(
                        {
                            "game": str(tmp),
                            "scenes": [{"name": "S1", "frames": 100, "extra_args": bad}],
                        }
                    ),
                    encoding="utf-8",
                )
                with self.assertRaises(survey.SurveyError) as ctx:
                    survey.load_config(cfg_path)
                self.assertIn("extra_args", str(ctx.exception))

                # Forbidden in defaults.extra_args
                cfg_def = tmp / "cfg_def.json"
                cfg_def.write_text(
                    json.dumps(
                        {
                            "game": str(tmp),
                            "defaults": {"frames": 100, "extra_args": bad},
                            "scenes": [{"name": "S1"}],
                        }
                    ),
                    encoding="utf-8",
                )
                with self.assertRaises(survey.SurveyError) as ctx2:
                    survey.load_config(cfg_def)
                self.assertIn("extra_args", str(ctx2.exception))

    def test_run_process_strips_inherited_radical_env_vars(self):
        with tempfile.TemporaryDirectory() as d:
            out_file = Path(d) / "env.json"
            probe_code = (
                "import json, os; "
                f"open({str(out_file)!r}, 'w').write(json.dumps({{"
                "'leak': os.environ.get('RADICAL_LEAKED_VAR'), "
                "'window': os.environ.get('RADICAL_WINDOW'), "
                "'audio': os.environ.get('RADICAL_AUDIO'), "
                "'keep': os.environ.get('SURVEY_UNRELATED_KEEP')"
                "}))"
            )
            fake_env = {
                "RADICAL_LEAKED_VAR": "should-be-stripped",
                "RADICAL_WINDOW": "visible",
                "SURVEY_UNRELATED_KEEP": "kept",
            }
            with mock.patch.dict(os.environ, fake_env, clear=False):
                rc = survey._run_process(
                    [sys.executable, "-I", "-c", probe_code],
                    {"RADICAL_WINDOW": "hidden", "RADICAL_AUDIO": "null"},
                    timeout_s=30,
                    idle=False,
                )
            self.assertEqual(rc, 0)
            seen = json.loads(out_file.read_text(encoding="utf-8"))
            self.assertIsNone(seen["leak"])
            self.assertEqual(seen["window"], "hidden")
            self.assertEqual(seen["audio"], "null")
            self.assertEqual(seen["keep"], "kept")

    def test_parse_run_logs_direct_bound_icalls_not_reported_as_total(self):
        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            counted_work = tmp / "counted"
            _write_fake_logs(counted_work, "TitleMenu", frames=100)
            counted = survey.parse_run_logs(counted_work, "TitleMenu")
            self.assertEqual(counted["total_icalls"], 120)
            self.assertEqual(counted["stubbed_icalls"], 8)

            direct_work = tmp / "direct"
            run_dir = direct_work / "run"
            run_dir.mkdir(parents=True)
            (run_dir / "icall-report.txt").write_text(
                "Frames completed: 100\n"
                "end of run: active scene 'TitleMenu'\n\n"
                "Managed exceptions (0 distinct)\n"
                "----------------------------------------\n\n"
                "Icalls called, in first-call order (13: 0 implemented, 13 stubbed)\n"
                "  (implemented icalls were bound directly; set RADICAL_ICALL_COUNT=1 to count them)\n"
                "-----------------------------------------------------------------\n",
                encoding="utf-8",
            )
            direct = survey.parse_run_logs(direct_work, "TitleMenu")
            self.assertIsNone(direct["total_icalls"])
            self.assertEqual(direct["stubbed_icalls"], 13)


if __name__ == "__main__":
    unittest.main()
