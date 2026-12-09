#!/usr/bin/env python3
"""One-command survey runner and comparator for Radical game ports.

    python -I tools/orch/survey.py --config <survey-config.json> --ref <reference dir> --out <output dir> \\
        [--prev <previous survey.json>] [--worst 10] [--dry-run]

Runs every scene in the port's survey config sequentially (one radical.exe at a time, hidden window, null audio,
always passing --frames and a fresh --work per scene), computes per-shot 240x135 box-filter mean absolute RGB
distances against the reference folder, prints per-scene deltas against a previous survey JSON, and writes a
worst-N side-by-side contact sheet PNG and a JSON result.
"""

from __future__ import annotations

import argparse
import datetime as dt
import importlib.util
import json
import os
import re
import shlex
import shutil
import statistics
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Sequence

BOX_SIZE = (240, 135)
TILE_HALF = (480, 270)
TILE_CAPTION_H = 30
RADICAL_ROOT = Path(__file__).resolve().parents[2]
FORBIDDEN_EXTRA_ARGS = ("--frames", "--work", "--schemas")


def _validate_extra_args(args: Sequence[str], context: str) -> None:
    for arg in args:
        if arg in FORBIDDEN_EXTRA_ARGS or any(arg.startswith(f"{flag}=") for flag in FORBIDDEN_EXTRA_ARGS):
            raise SurveyError(
                f"{context}: extra_args must not contain managed flag '{arg}' "
                f"({', '.join(FORBIDDEN_EXTRA_ARGS)} are controlled by survey.py)"
            )


class SurveyError(RuntimeError):
    """Expected survey configuration or runtime failure."""


@dataclass
class ShotSpec:
    frame: int
    ref: str | None = None
    label: str = ""


@dataclass
class SceneSpec:
    name: str
    frames: int
    shots: list[ShotSpec] = field(default_factory=list)
    script: Path | None = None
    calls: Path | None = None
    timing_window: tuple[int, int] | None = None
    env: dict[str, str] = field(default_factory=dict)
    extra_args: list[str] = field(default_factory=list)
    timeout_s: int | None = None


@dataclass
class SurveyConfig:
    config_path: Path
    base_dir: Path
    game: Path | None
    game_assembly: Path | None
    il2cpp_data: Path | None
    schemas: Path | None
    fixed_dt: int | None
    env: dict[str, str]
    ignore_missing_scripts: set[str]
    scenes: list[SceneSpec]


def _load_frames_module() -> Any | None:
    frames_py = RADICAL_ROOT / "tools" / "frames.py"
    if not frames_py.is_file():
        return None
    spec = importlib.util.spec_from_file_location("radical_frames", frames_py)
    if spec is None or spec.loader is None:
        return None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _import_pil() -> tuple[Any, Any, Any, Any]:
    try:
        from PIL import Image, ImageChops, ImageDraw, ImageStat
    except ImportError as exc:
        raise SurveyError("Pillow (PIL) is required for image distance and contact sheets") from exc
    return Image, ImageChops, ImageDraw, ImageStat


def _resolve_path(raw: str | None, base_dir: Path) -> Path | None:
    if not raw:
        return None
    p = Path(raw)
    return p if p.is_absolute() else (base_dir / p).resolve()


def _parse_window(raw: Any) -> tuple[int, int] | None:
    if raw is None:
        return None
    if isinstance(raw, str):
        parts = raw.split("-")
        if len(parts) != 2:
            raise SurveyError(f"invalid timing_window '{raw}': expected 'start-end'")
        return int(parts[0]), int(parts[1])
    if isinstance(raw, (list, tuple)) and len(raw) == 2:
        return int(raw[0]), int(raw[1])
    raise SurveyError(f"invalid timing_window {raw!r}: expected [start, end] or 'start-end'")


def load_config(
    config_path: Path,
    *,
    game_override: str | None = None,
    game_assembly_override: str | None = None,
    il2cpp_data_override: str | None = None,
    schemas_override: str | None = None,
    env_lookup: dict[str, str] | None = None,
) -> SurveyConfig:
    config_path = config_path.resolve()
    if not config_path.is_file():
        raise SurveyError(f"survey config not found: {config_path}")
    try:
        raw = json.loads(config_path.read_text(encoding="utf-8"))
    except ValueError as exc:
        raise SurveyError(f"{config_path}: invalid JSON: {exc}") from exc
    if not isinstance(raw, dict):
        raise SurveyError(f"{config_path}: root must be a JSON object")

    env_map = os.environ if env_lookup is None else env_lookup
    base_raw = raw.get("base_dir")
    base_dir = _resolve_path(base_raw, config_path.parent) if base_raw else config_path.parent

    game_raw = game_override
    if not game_raw and raw.get("game_env"):
        game_raw = env_map.get(str(raw["game_env"]))
    if not game_raw:
        game_raw = raw.get("game")
    game = _resolve_path(game_raw, base_dir) if game_raw else None

    asm_raw = game_assembly_override or raw.get("game_assembly")
    game_assembly = _resolve_path(asm_raw, base_dir) if asm_raw else None

    il2cpp_raw = il2cpp_data_override or raw.get("il2cpp_data")
    il2cpp_data = _resolve_path(il2cpp_raw, base_dir) if il2cpp_raw else None

    schemas_raw = schemas_override or raw.get("schemas")
    schemas = _resolve_path(schemas_raw, base_dir) if schemas_raw else None

    fixed_dt = int(raw["fixed_dt"]) if raw.get("fixed_dt") is not None else None
    top_env = {str(k): str(v) for k, v in (raw.get("env") or {}).items()}
    ignore_missing = {str(x) for x in (raw.get("ignore_missing_scripts") or [])}

    defaults = raw.get("defaults") or {}
    default_frames = defaults.get("frames")
    default_script = defaults.get("script")
    default_window = _parse_window(defaults.get("timing_window"))
    default_extra_args = [str(a) for a in (defaults.get("extra_args") or [])]
    _validate_extra_args(default_extra_args, f"{config_path}: defaults")
    default_timeout = int(defaults["timeout_s"]) if defaults.get("timeout_s") is not None else None

    raw_scenes = raw.get("scenes")
    if not isinstance(raw_scenes, list) or not raw_scenes:
        raise SurveyError(f"{config_path}: 'scenes' must be a non-empty list")

    scenes: list[SceneSpec] = []
    seen_names: set[str] = set()
    for idx, entry in enumerate(raw_scenes):
        if not isinstance(entry, dict) or not entry.get("name"):
            raise SurveyError(f"{config_path}: scenes[{idx}] must be an object with 'name'")
        name = str(entry["name"])
        if name in seen_names:
            raise SurveyError(f"{config_path}: duplicate scene name '{name}'")
        seen_names.add(name)

        frames_val = entry.get("frames", default_frames)
        if frames_val is None or int(frames_val) <= 0:
            raise SurveyError(f"{config_path}: scene '{name}' must set a positive integer 'frames'")
        frames = int(frames_val)

        script_raw = entry.get("script", default_script)
        script = _resolve_path(script_raw, base_dir) if script_raw else None
        calls = _resolve_path(entry.get("calls"), base_dir) if entry.get("calls") else None
        window = (
            _parse_window(entry["timing_window"])
            if "timing_window" in entry
            else default_window
        )
        scene_env = {str(k): str(v) for k, v in (entry.get("env") or {}).items()}
        scene_extra_args = [str(a) for a in (entry.get("extra_args") or [])]
        _validate_extra_args(scene_extra_args, f"{config_path}: scene '{name}'")
        extra_args = [
            *default_extra_args,
            *scene_extra_args,
        ]
        timeout_s = (
            int(entry["timeout_s"])
            if entry.get("timeout_s") is not None
            else default_timeout
        )

        shots: list[ShotSpec] = []
        for s_idx, s_raw in enumerate(entry.get("shots") or []):
            if isinstance(s_raw, int):
                shots.append(ShotSpec(frame=s_raw))
            elif isinstance(s_raw, dict) and s_raw.get("frame") is not None:
                shots.append(
                    ShotSpec(
                        frame=int(s_raw["frame"]),
                        ref=str(s_raw["ref"]) if s_raw.get("ref") else None,
                        label=str(s_raw.get("label", "")),
                    )
                )
            else:
                raise SurveyError(
                    f"{config_path}: scene '{name}' shots[{s_idx}] must be an integer frame or {{'frame': N, ...}}"
                )

        scenes.append(
            SceneSpec(
                name=name,
                frames=frames,
                shots=shots,
                script=script,
                calls=calls,
                timing_window=window,
                env=scene_env,
                extra_args=extra_args,
                timeout_s=timeout_s,
            )
        )

    return SurveyConfig(
        config_path=config_path,
        base_dir=base_dir,
        game=game,
        game_assembly=game_assembly,
        il2cpp_data=il2cpp_data,
        schemas=schemas,
        fixed_dt=fixed_dt,
        env=top_env,
        ignore_missing_scripts=ignore_missing,
        scenes=scenes,
    )


def load_ref_index(ref_dir: Path) -> dict[tuple[str, int], str]:
    """Optional fallback lookup from <ref_dir>/index.json: (scene, radical_frame) -> relative file path."""
    index_path = ref_dir / "index.json"
    if not index_path.is_file():
        return {}
    try:
        data = json.loads(index_path.read_text(encoding="utf-8"))
    except ValueError:
        return {}
    shots = data.get("shots") if isinstance(data, dict) else None
    if not isinstance(shots, dict):
        return {}
    lookup: dict[tuple[str, int], str] = {}
    for rel, meta in shots.items():
        if not isinstance(meta, dict):
            continue
        scene = meta.get("scene")
        rframe = meta.get("radical_frame")
        if isinstance(scene, str) and isinstance(rframe, int):
            lookup.setdefault((scene, rframe), str(meta.get("file") or rel))
    return lookup


def resolve_ref_path(
    ref_dir: Path,
    scene: str,
    shot: ShotSpec,
    ref_index: dict[tuple[str, int], str],
) -> tuple[str, Path]:
    if shot.ref:
        rel = shot.ref
    elif (scene, shot.frame) in ref_index:
        rel = ref_index[(scene, shot.frame)]
    else:
        rel = f"{scene}/shot-{shot.frame}.png"
    p = Path(rel)
    full = p if p.is_absolute() else (ref_dir / rel)
    return rel, full


def image_distance(
    path_a: Path,
    path_b: Path,
    size: tuple[int, int] = BOX_SIZE,
) -> float:
    """Mean absolute RGB difference (0..255 scale) after box-filter downscaling to `size` (240x135)."""
    Image, ImageChops, _, ImageStat = _import_pil()
    resample_box = getattr(getattr(Image, "Resampling", Image), "BOX")
    with Image.open(path_a) as im_a, Image.open(path_b) as im_b:
        a = im_a.convert("RGB").resize(size, resample_box)
        b = im_b.convert("RGB").resize(size, resample_box)
    diff = ImageChops.difference(a, b)
    means = ImageStat.Stat(diff).mean
    return float(sum(means) / 3.0)


def _section(lines: list[str], title_prefix: str) -> tuple[str | None, list[str]]:
    for i, line in enumerate(lines):
        if line.startswith(title_prefix):
            body: list[str] = []
            for m in lines[i + 2 :]:
                if not m.strip():
                    break
                body.append(m)
            return line, body
    return None, []


def parse_run_logs(
    work_dir: Path,
    scene_name: str,
    *,
    timing_window: tuple[int, int] | None = None,
    ignore_missing_scripts: set[str] | None = None,
    frames_mod: Any | None = None,
) -> dict[str, Any]:
    """Generic log/report/frames.tsv parser for a single Radical --work folder."""
    run_dir = work_dir / "run"
    log_path = run_dir / "radical.log"
    rep_path = run_dir / "icall-report.txt"
    tsv_path = run_dir / "frames.tsv"
    ignored = ignore_missing_scripts or set()

    result: dict[str, Any] = {
        "loaded_frame": None,
        "end_scene": None,
        "frames_completed": 0,
        "exceptions": 0,
        "missing_scripts": 0,
        "stubbed_icalls": 0,
        "total_icalls": 0,
        "threw_count": 0,
        "timing_ms": None,
    }

    if log_path.is_file():
        text = log_path.read_text(encoding="utf-8", errors="replace")
        m = re.search(
            r"LoadScene\(\d+ '" + re.escape(scene_name) + r"'.*?\[frame (\d+)\]",
            text,
        )
        if m:
            result["loaded_frame"] = int(m.group(1))
        missing = [
            m.group(1)
            for m in re.finditer(r"MonoBehaviour with a missing script \(([^)]*)\)", text)
            if m.group(1) not in ignored
        ]
        result["missing_scripts"] = len(missing)

    if rep_path.is_file():
        rep_text = rep_path.read_text(encoding="utf-8", errors="replace")
        rl = rep_text.splitlines()
        m = re.search(r"end of run: active scene '([^']*)'", rep_text)
        if m:
            result["end_scene"] = m.group(1)
        m = re.search(r"Frames completed: (\d+)", rep_text)
        if m:
            result["frames_completed"] = int(m.group(1))
        head, _ = _section(rl, "Managed exceptions")
        m = re.search(r"\((\d+) distinct\)", head or "")
        if m:
            result["exceptions"] = int(m.group(1))
        head, _ = _section(rl, "Icalls called")
        m = re.search(r"\((\d+): (\d+) implemented, (\d+) stubbed\)", head or "")
        if m:
            direct_bound = "implemented icalls were bound directly" in rep_text
            result["total_icalls"] = None if direct_bound else int(m.group(1))
            result["stubbed_icalls"] = int(m.group(3))
        _, body = _section(rl, "Script messages run")
        threw = 0
        for line in body:
            toks = line.split()
            if len(toks) >= 3 and toks[-1].isdigit() and toks[-2].isdigit() and int(toks[-1]) > 0:
                threw += int(toks[-1])
        result["threw_count"] = threw

    if tsv_path.is_file() and frames_mod is not None:
        try:
            rows = frames_mod.read(tsv_path)
            if rows:
                lo, hi = (
                    timing_window
                    if timing_window is not None
                    else (int(rows[0]["frame"]), int(rows[-1]["frame"]))
                )
                summary = frames_mod.summarize(rows, lo, hi)
                if summary and summary.get("count", 0) > 0:
                    result["timing_ms"] = {
                        "window": [lo, hi],
                        "p50": round(float(summary["work_p50"]), 2),
                        "p99": round(float(summary["work_p99"]), 2),
                        "max": round(float(summary["work_max"]), 2),
                    }
        except Exception:
            pass

    return result


def build_radical_invocation(
    *,
    radical_exe: Path,
    cfg: SurveyConfig,
    scene: SceneSpec,
    scene_work: Path,
    schemas_dir: Path,
    ref_dir: Path,
) -> tuple[list[str], dict[str, str]]:
    """Build (argv, env_overrides) for one hidden, null-audio Radical run."""
    if cfg.game is None:
        raise SurveyError("no game folder specified: set 'game' / 'game_env' in config or pass --game")
    argv = [
        str(radical_exe),
        "--game",
        str(cfg.game),
        "--work",
        str(scene_work),
        "--schemas",
        str(schemas_dir),
        "--frames",
        str(scene.frames),
    ]
    if cfg.game_assembly is not None:
        argv.extend(["--game-assembly", str(cfg.game_assembly)])
    if cfg.il2cpp_data is not None:
        argv.extend(["--il2cpp-data", str(cfg.il2cpp_data)])
    _validate_extra_args(scene.extra_args, f"scene '{scene.name}'")
    argv.extend(scene.extra_args)

    subst = {
        "base": str(cfg.base_dir),
        "work": str(scene_work),
        "ref": str(ref_dir),
        "scene": scene.name,
    }

    def expand(val: str) -> str:
        for k, v in subst.items():
            val = val.replace("{" + k + "}", v)
        return val

    env_overrides: dict[str, str] = {}
    for k, v in cfg.env.items():
        env_overrides[k] = expand(v)
    for k, v in scene.env.items():
        env_overrides[k] = expand(v)
    if cfg.fixed_dt is not None:
        env_overrides["RADICAL_FIXED_DT"] = str(cfg.fixed_dt)
    if scene.script is not None:
        env_overrides["RADICAL_INPUT_SCRIPT"] = str(scene.script)
    if scene.calls is not None:
        env_overrides["RADICAL_TEST_CALLS"] = str(scene.calls)
    if scene.shots:
        shot_frames = sorted({s.frame for s in scene.shots})
        env_overrides["RADICAL_RENDER_SHOT"] = ",".join(str(f) for f in shot_frames)

    # Always enforce headless hidden window and null audio regardless of config env.
    env_overrides["RADICAL_WINDOW"] = "hidden"
    env_overrides["RADICAL_AUDIO"] = "null"
    env_overrides.setdefault("RADICAL_SYSTEM_LANGUAGE", "English")
    return argv, env_overrides


def _find_shot_png(scene_work: Path, frame: int) -> Path | None:
    for subdir in ("render", "run"):
        cand = scene_work / subdir / f"shot-{frame}-backbuffer.png"
        if cand.is_file():
            return cand
    return None


def _run_process(
    argv: Sequence[str],
    env_overrides: dict[str, str],
    *,
    timeout_s: int | None,
    idle: bool,
) -> int:
    # Strip inherited RADICAL_* env vars so ambient shell settings cannot leak into survey runs.
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("RADICAL_")}
    env.update(env_overrides)
    kwargs: dict[str, Any] = {}
    if idle:
        if os.name == "nt":
            kwargs["creationflags"] = getattr(subprocess, "IDLE_PRIORITY_CLASS", 0x00000040)
        else:
            kwargs["preexec_fn"] = lambda: os.nice(19)
    try:
        proc = subprocess.run(
            argv,
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout_s,
            **kwargs,
        )
        return proc.returncode
    except subprocess.TimeoutExpired:
        return 124


def render_contact_sheet(
    worst_entries: list[dict[str, Any]],
    out_path: Path,
) -> Path | None:
    """Write a side-by-side contact sheet PNG (Radical left, reference right) for the worst-N entries."""
    if not worst_entries:
        return None
    Image, _, ImageDraw, _ = _import_pil()
    resample_lanczos = getattr(getattr(Image, "Resampling", Image), "LANCZOS")

    tile_w = TILE_HALF[0] * 2
    tile_h = TILE_HALF[1] + TILE_CAPTION_H
    cols = 1 if len(worst_entries) <= 4 else 2
    rows = (len(worst_entries) + cols - 1) // cols
    sheet = Image.new("RGB", (tile_w * cols, tile_h * rows), (18, 18, 22))
    draw_sheet = ImageDraw.Draw(sheet)

    for idx, entry in enumerate(worst_entries):
        tile = Image.new("RGB", (tile_w, tile_h), (28, 28, 34))
        d = ImageDraw.Draw(tile)
        rad_path = Path(entry["radical_png"]) if entry.get("radical_png") else None
        ref_path = Path(entry["ref_png"]) if entry.get("ref_png") else None

        for side, path, missing_label in (
            (0, rad_path, "MISSING RADICAL SHOT"),
            (1, ref_path, "MISSING REFERENCE"),
        ):
            x0 = side * TILE_HALF[0]
            if path and path.is_file():
                with Image.open(path) as im:
                    tile.paste(im.convert("RGB").resize(TILE_HALF, resample_lanczos), (x0, TILE_CAPTION_H))
            else:
                d.rectangle([x0, TILE_CAPTION_H, x0 + TILE_HALF[0] - 1, tile_h - 1], fill=(55, 22, 22))
                d.text((x0 + 16, TILE_CAPTION_H + TILE_HALF[1] // 2), missing_label, fill=(240, 200, 200))

        delta_str = ""
        if entry.get("delta") is not None:
            delta_str = f" ({entry['delta']:+.1f})"
        left_caption = (
            f"#{entry['rank']} {entry['scene']} f={entry['frame']}  dist={entry['distance']:.1f}{delta_str}"
        )
        right_caption = f"ref: {entry.get('ref', '')}"
        d.text((8, 8), left_caption[:76], fill=(235, 235, 235))
        d.text((TILE_HALF[0] + 8, 8), right_caption[:76], fill=(210, 210, 220))
        d.line([(TILE_HALF[0], TILE_CAPTION_H), (TILE_HALF[0], tile_h)], fill=(255, 0, 255), width=2)
        d.rectangle([0, 0, tile_w - 1, tile_h - 1], outline=(70, 70, 82), width=1)

        col = idx % cols
        row = idx // cols
        sheet.paste(tile, (col * tile_w, row * tile_h))

    if cols == 2:
        draw_sheet.line([(tile_w, 0), (tile_w, tile_h * rows)], fill=(90, 90, 105), width=2)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    sheet.save(out_path)
    return out_path


def _load_prev_json(path: Path | None) -> dict[str, Any]:
    if path is None:
        return {}
    if not path.is_file():
        raise SurveyError(f"previous survey JSON not found: {path}")
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except ValueError as exc:
        raise SurveyError(f"{path}: invalid JSON: {exc}") from exc
    if not isinstance(data, dict) or not isinstance(data.get("scenes"), dict):
        raise SurveyError(f"{path}: expected a survey JSON with a 'scenes' object")
    return data["scenes"]


def _format_delta(delta: float | None, prev_present: bool) -> str:
    if not prev_present:
        return "new"
    if delta is None:
        return "-"
    if abs(delta) < 0.05:
        return "same"
    return f"{delta:+.1f}"


def _git_short_rev(repo_dir: Path) -> str | None:
    try:
        r = subprocess.run(
            ["git", "-C", str(repo_dir), "rev-parse", "--short=12", "HEAD"],
            capture_output=True,
            text=True,
            timeout=15,
        )
        return r.stdout.strip() or None if r.returncode == 0 else None
    except (OSError, subprocess.TimeoutExpired):
        return None


def print_summary(
    result: dict[str, Any],
    *,
    has_prev: bool,
    delta_threshold: float,
    out: Any,
) -> None:
    scenes: dict[str, Any] = result["scenes"]
    ranked = sorted(
        scenes.items(),
        key=lambda kv: (
            -(kv[1]["worst_distance"] if kv[1]["worst_distance"] is not None else -1.0),
            kv[0],
        ),
    )

    if has_prev:
        improved = []
        regressed = []
        for name, sc in ranked:
            d = sc.get("delta")
            if d is None:
                continue
            if d <= -delta_threshold:
                improved.append((name, sc["prev_worst_distance"], sc["worst_distance"], d))
            elif d >= delta_threshold:
                regressed.append((name, sc["prev_worst_distance"], sc["worst_distance"], d))
        if improved or regressed:
            print("## Changes vs previous run", file=out)
            for label, items in (("Improved", improved), ("Regressed", regressed)):
                if not items:
                    continue
                print(f"\n{label}:", file=out)
                for name, prev_d, cur_d, d in items:
                    print(f"  - {name}: {prev_d:.1f} -> {cur_d:.1f} ({d:+.1f})", file=out)
            print("", file=out)

    if has_prev:
        print("| Scene | Prev | Cur | Delta | Worst frame | Exceptions | Timing | Shots |", file=out)
        print("|---|---:|---:|---:|---:|---:|---|---|", file=out)
    else:
        print("| Scene | Worst | Worst frame | Exceptions | Timing | Shots |", file=out)
        print("|---|---:|---:|---:|---|---|", file=out)

    for name, sc in ranked:
        cur_s = f"{sc['worst_distance']:.1f}" if sc["worst_distance"] is not None else "-"
        wf_s = str(sc["worst_frame"]) if sc["worst_frame"] is not None else "-"
        timing = sc.get("timing_ms")
        timing_s = (
            f"p50 {timing['p50']:.1f} / p99 {timing['p99']:.1f} / max {timing['max']:.1f} ms"
            if timing
            else ""
        )
        shots_s = ", ".join(
            f"{sh['frame']}: {sh['distance']:.1f}" if sh["distance"] is not None else f"{sh['frame']}: {sh['status']}"
            for sh in sc["shots"]
        )
        if has_prev:
            prev_s = (
                f"{sc['prev_worst_distance']:.1f}"
                if sc.get("prev_worst_distance") is not None
                else "-"
            )
            delta_s = _format_delta(sc.get("delta"), sc.get("prev_worst_distance") is not None)
            print(
                f"| {name} | {prev_s} | {cur_s} | {delta_s} | {wf_s} | {sc['exceptions']} | {timing_s} | {shots_s} |",
                file=out,
            )
        else:
            print(
                f"| {name} | {cur_s} | {wf_s} | {sc['exceptions']} | {timing_s} | {shots_s} |",
                file=out,
            )

    summ = result["summary"]
    mean_s = f"{summ['mean_worst_distance']:.2f}" if summ["mean_worst_distance"] is not None else "-"
    med_s = f"{summ['median_worst_distance']:.2f}" if summ["median_worst_distance"] is not None else "-"
    print(
        f"\nSummary: {summ['scenes_ok']}/{summ['scenes_total']} scenes ok, "
        f"{summ['shots_compared']} shots compared, mean worst {mean_s}, median worst {med_s}.",
        file=out,
    )


def run_survey(
    *,
    config_path: Path,
    ref_dir: Path,
    out_dir: Path,
    radical_exe: Path | None = None,
    schemas_dir: Path | None = None,
    game_override: str | None = None,
    game_assembly_override: str | None = None,
    il2cpp_data_override: str | None = None,
    allow_shipped_assembly: bool = False,
    prev_json: Path | None = None,
    worst_n: int = 10,
    worst_mode: str = "scene",
    out_json: Path | None = None,
    contact_sheet: Path | None = None,
    only_scenes: Sequence[str] = (),
    timeout_s: int | None = 600,
    delta_threshold: float = 0.1,
    idle: bool = True,
    dry_run: bool = False,
    analyze_only: bool = False,
    keep_work: bool = False,
    process_runner: Callable[..., int] = _run_process,
    out: Any = None,
) -> dict[str, Any]:
    out = out or sys.stdout
    cfg = load_config(
        config_path,
        game_override=game_override,
        game_assembly_override=game_assembly_override,
        il2cpp_data_override=il2cpp_data_override,
        schemas_override=str(schemas_dir) if schemas_dir else None,
    )
    ref_dir = ref_dir.resolve()
    out_dir = out_dir.resolve()
    exe_path = (radical_exe or (RADICAL_ROOT / "build" / ("radical.exe" if os.name == "nt" else "radical"))).resolve()
    schemas_path = (cfg.schemas or (RADICAL_ROOT / "work" / "typetrees")).resolve()

    if not analyze_only and not allow_shipped_assembly and cfg.game_assembly is None:
        raise SurveyError(
            "no game_assembly configured: pass --game-assembly or set 'game_assembly' in config "
            "(pass --allow-shipped-assembly only for non-Steam builds)"
        )

    scenes = cfg.scenes
    if only_scenes:
        want = set(only_scenes)
        unknown = sorted(want - {s.name for s in scenes})
        if unknown:
            raise SurveyError(f"unknown scene(s) requested: {', '.join(unknown)}")
        scenes = [s for s in scenes if s.name in want]

    ref_index = load_ref_index(ref_dir)
    prev_scenes = _load_prev_json(prev_json)

    if dry_run:
        print(f"[dry-run] config: {cfg.config_path} ({len(scenes)} scene(s))", file=out)
        print(f"[dry-run] radical: {exe_path}", file=out)
        print(f"[dry-run] schemas: {schemas_path}", file=out)
        print(f"[dry-run] ref: {ref_dir}", file=out)
        print(f"[dry-run] out: {out_dir}", file=out)
        missing_refs = 0
        for sc in scenes:
            scene_work = out_dir / "runs" / sc.name
            argv, env_ov = build_radical_invocation(
                radical_exe=exe_path,
                cfg=cfg,
                scene=sc,
                scene_work=scene_work,
                schemas_dir=schemas_path,
                ref_dir=ref_dir,
            )
            env_str = " ".join(f"{k}={shlex.quote(v)}" for k, v in sorted(env_ov.items()))
            cmd_str = " ".join(shlex.quote(a) for a in argv)
            print(f"[dry-run] scene {sc.name}: {env_str} {cmd_str}", file=out)
            for sh in sc.shots:
                rel, full = resolve_ref_path(ref_dir, sc.name, sh, ref_index)
                if not full.is_file():
                    missing_refs += 1
                    print(f"[dry-run]   warning: missing reference {rel} ({full})", file=out)
        if missing_refs:
            print(f"[dry-run] {missing_refs} reference image(s) missing under {ref_dir}", file=out)
        return {
            "dry_run": True,
            "scenes_planned": [s.name for s in scenes],
            "missing_refs": missing_refs,
        }

    if not analyze_only and not exe_path.is_file():
        raise SurveyError(f"radical executable not found: {exe_path}")
    if not ref_dir.is_dir():
        raise SurveyError(f"reference directory not found: {ref_dir}")

    frames_mod = _load_frames_module()
    runs_dir = out_dir / "runs"
    runs_dir.mkdir(parents=True, exist_ok=True)

    scene_results: dict[str, Any] = {}
    all_shot_entries: list[dict[str, Any]] = []
    worst_per_scene: list[dict[str, Any]] = []

    for idx, sc in enumerate(scenes, 1):
        scene_work = runs_dir / sc.name
        exit_code: int | None = None
        if not analyze_only:
            if scene_work.exists() and not keep_work:
                shutil.rmtree(scene_work)
            scene_work.mkdir(parents=True, exist_ok=True)
            argv, env_ov = build_radical_invocation(
                radical_exe=exe_path,
                cfg=cfg,
                scene=sc,
                scene_work=scene_work,
                schemas_dir=schemas_path,
                ref_dir=ref_dir,
            )
            print(
                f"[{idx}/{len(scenes)}] running {sc.name} (--frames {sc.frames})...",
                file=out,
                flush=True,
            )
            eff_timeout = sc.timeout_s if sc.timeout_s is not None else timeout_s
            exit_code = process_runner(argv, env_ov, timeout_s=eff_timeout, idle=idle)
        else:
            exit_code = 0 if (scene_work / "run" / "radical.log").is_file() else None

        log_info = parse_run_logs(
            scene_work,
            sc.name,
            timing_window=sc.timing_window,
            ignore_missing_scripts=cfg.ignore_missing_scripts,
            frames_mod=frames_mod,
        )

        prev_sc = prev_scenes.get(sc.name) if isinstance(prev_scenes, dict) else None
        prev_shots_by_frame = {
            int(s["frame"]): s.get("distance")
            for s in (prev_sc.get("shots") or [])
            if isinstance(s, dict) and s.get("frame") is not None
        } if isinstance(prev_sc, dict) else {}

        shot_records: list[dict[str, Any]] = []
        best_worst_entry: dict[str, Any] | None = None
        for sh in sc.shots:
            rel, ref_png = resolve_ref_path(ref_dir, sc.name, sh, ref_index)
            rad_png = _find_shot_png(scene_work, sh.frame)
            dist: float | None = None
            status = "ok"
            if rad_png is None:
                status = "missing_radical"
            elif not ref_png.is_file():
                status = "missing_ref"
            else:
                dist = round(image_distance(rad_png, ref_png, BOX_SIZE), 3)

            prev_dist = prev_shots_by_frame.get(sh.frame)
            shot_delta = (
                round(dist - float(prev_dist), 3)
                if dist is not None and prev_dist is not None
                else None
            )
            rec = {
                "frame": sh.frame,
                "ref": rel,
                "ref_png": str(ref_png),
                "radical_png": str(rad_png) if rad_png else None,
                "distance": dist,
                "prev_distance": prev_dist,
                "delta": shot_delta,
                "status": status,
            }
            shot_records.append(rec)
            if dist is not None:
                cand = {
                    "scene": sc.name,
                    "frame": sh.frame,
                    "ref": rel,
                    "ref_png": str(ref_png),
                    "radical_png": str(rad_png),
                    "distance": dist,
                    "delta": shot_delta,
                }
                all_shot_entries.append(cand)
                if best_worst_entry is None or dist > best_worst_entry["distance"]:
                    best_worst_entry = cand

        worst_dist = best_worst_entry["distance"] if best_worst_entry else None
        worst_frame = best_worst_entry["frame"] if best_worst_entry else None
        prev_worst = (
            prev_sc.get("worst_distance")
            if isinstance(prev_sc, dict)
            else None
        )
        scene_delta = (
            round(worst_dist - float(prev_worst), 3)
            if worst_dist is not None and prev_worst is not None
            else None
        )
        if best_worst_entry is not None:
            worst_per_scene.append({**best_worst_entry, "delta": scene_delta})

        scene_results[sc.name] = {
            "exit_code": exit_code,
            **log_info,
            "worst_distance": worst_dist,
            "worst_frame": worst_frame,
            "prev_worst_distance": prev_worst,
            "delta": scene_delta,
            "shots": shot_records,
        }

    pool = worst_per_scene if worst_mode == "scene" else all_shot_entries
    pool_sorted = sorted(pool, key=lambda e: (-float(e["distance"]), e["scene"], int(e["frame"])))
    worst_selected = [
        {"rank": i + 1, **entry} for i, entry in enumerate(pool_sorted[: max(0, worst_n)])
    ]

    sheet_path = contact_sheet or (out_dir / f"worst-{worst_n}.png")
    sheet_written = render_contact_sheet(worst_selected, sheet_path) if worst_selected else None

    worst_dists = [
        sc["worst_distance"]
        for sc in scene_results.values()
        if sc["worst_distance"] is not None
    ]
    scenes_ok = sum(
        1
        for sc in scene_results.values()
        if (sc["exit_code"] == 0) and (sc["frames_completed"] > 0 or sc["worst_distance"] is not None)
    )

    result = {
        "schema_version": 1,
        "timestamp": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "radical_git": _git_short_rev(RADICAL_ROOT),
        "config": str(cfg.config_path),
        "ref_dir": str(ref_dir),
        "box_size": list(BOX_SIZE),
        "contact_sheet": str(sheet_written) if sheet_written else None,
        "summary": {
            "scenes_total": len(scene_results),
            "scenes_ok": scenes_ok,
            "scenes_failed": len(scene_results) - scenes_ok,
            "shots_compared": len(all_shot_entries),
            "mean_worst_distance": round(statistics.mean(worst_dists), 3) if worst_dists else None,
            "median_worst_distance": round(statistics.median(worst_dists), 3) if worst_dists else None,
            "max_worst_distance": round(max(worst_dists), 3) if worst_dists else None,
        },
        "scenes": scene_results,
        "worst": [
            {
                "rank": e["rank"],
                "scene": e["scene"],
                "frame": e["frame"],
                "distance": e["distance"],
                "delta": e.get("delta"),
                "ref": e["ref"],
            }
            for e in worst_selected
        ],
    }

    json_path = out_json or (out_dir / "survey.json")
    json_path.parent.mkdir(parents=True, exist_ok=True)
    json_path.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")

    print_summary(result, has_prev=bool(prev_scenes), delta_threshold=delta_threshold, out=out)
    print(f"JSON result: {json_path}", file=out)
    if sheet_written:
        print(f"Contact sheet: {sheet_written}", file=out)
    return result


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description="Run a game port's scene survey sequentially and score against references.")
    ap.add_argument("--config", type=Path, required=True, help="Port-provided survey config JSON")
    ap.add_argument("--ref", type=Path, required=True, help="Reference screenshot directory")
    ap.add_argument("--out", type=Path, required=True, help="Output directory (fresh --work per scene under <out>/runs/)")
    ap.add_argument("--radical", type=Path, help="Path to radical executable (default: <radical>/build/radical.exe)")
    ap.add_argument("--schemas", type=Path, help="Path to typetree schemas directory (default: <radical>/work/typetrees)")
    ap.add_argument("--game", help="Override game install folder from config")
    ap.add_argument("--game-assembly", help="Override GameAssembly.dll path from config")
    ap.add_argument("--il2cpp-data", help="Override il2cpp_data directory from config")
    ap.add_argument(
        "--allow-shipped-assembly",
        action="store_true",
        help="Allow running without --game-assembly (use only for non-Steam builds)",
    )
    ap.add_argument("--prev", type=Path, help="Previous survey.json for per-scene delta reporting")
    ap.add_argument("--worst", type=int, default=10, help="Number of worst scenes/shots on the contact sheet (default: 10)")
    ap.add_argument(
        "--worst-mode",
        choices=("scene", "shot"),
        default="scene",
        help="Rank worst-N by each scene's worst shot ('scene', default) or across all shots ('shot')",
    )
    ap.add_argument("--out-json", type=Path, help="Output JSON path (default: <out>/survey.json)")
    ap.add_argument("--contact-sheet", type=Path, help="Output contact sheet PNG path (default: <out>/worst-<N>.png)")
    ap.add_argument("--scene", action="append", default=[], help="Run only named scene(s) (repeatable)")
    ap.add_argument("--timeout", type=int, default=600, help="Per-scene timeout in seconds (default: 600)")
    ap.add_argument("--delta-threshold", type=float, default=0.1, help="Min absolute delta to list under Improved/Regressed (default: 0.1)")
    ap.add_argument("--no-idle", action="store_true", help="Do not lower radical.exe process priority to idle")
    ap.add_argument("--analyze-only", action="store_true", help="Skip launching radical.exe; score existing <out>/runs/<scene>")
    ap.add_argument("--keep-work", action="store_true", help="Do not delete existing <out>/runs/<scene> before running")
    ap.add_argument("--dry-run", action="store_true", help="Validate config and print planned commands without running")
    return ap


def main(argv: Sequence[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    try:
        run_survey(
            config_path=args.config,
            ref_dir=args.ref,
            out_dir=args.out,
            radical_exe=args.radical,
            schemas_dir=args.schemas,
            game_override=args.game,
            game_assembly_override=args.game_assembly,
            il2cpp_data_override=args.il2cpp_data,
            allow_shipped_assembly=args.allow_shipped_assembly,
            prev_json=args.prev,
            worst_n=args.worst,
            worst_mode=args.worst_mode,
            out_json=args.out_json,
            contact_sheet=args.contact_sheet,
            only_scenes=args.scene,
            timeout_s=args.timeout,
            delta_threshold=args.delta_threshold,
            idle=not args.no_idle,
            dry_run=args.dry_run,
            analyze_only=args.analyze_only,
            keep_work=args.keep_work,
        )
    except SurveyError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
