# The run harness

Unattended execution, diagnostics, state hashing, and first-use preloading for `radical.exe` (API `run_harness: 3` in `tools/api.json`).

## Running `radical.exe` from a script

Unattended runs must be hidden, silent, and bounded (`AGENTS.md`): `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null` (or `wav:<file>`), and `--frames N`.
- `RADICAL_FIXED_DT=1` (or `=<fps>`) makes time, null-mixer audio (`RADICAL_AUDIO_CLOCK=realtime` restores wall clock), RNG, and Windows D3D11 (`PREVENT_INTERNAL_THREADING_OPTIMIZATIONS`) deterministic. Particle auto-seeds are deterministic via hierarchy hash + play counter even without `RADICAL_FIXED_DT`.
- Reaching `--frames` sends `OnApplicationQuit` once before saving `PlayerPrefs` (`--ignore-quit` continues past `Application.Quit()`).

`tools/coverage/common.py` (put `tools/coverage` on `sys.path` after checking `run_harness` in `tools/api.json`):
- `set_work(path)`, `output_dir(path)` (must stay strictly under work), `fresh_dir(path)` (only removes `.radical-coverage-output`-marked dirs).
- `child_env(**extra)`: strips inherited `RADICAL_*`, sets `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null`, `RADICAL_FIXED_DT=1`, `RADICAL_SYSTEM_LANGUAGE=English`, refuses visible window / speaker audio.
- `run_radical(exe, game, work, schemas, frames, env, timeout=1800, ...)` runs bounded frames and writes `<work>/stdout.txt`. Supply both `game_assembly` and `il2cpp_data` for recovered IL2CPP builds.
- `EXE` / `SCHEMAS`: `build/radical.exe` and `work/typetrees`.

### Verified Windows dn2cpp packages

Pass the game pack and package directory together. The harness checks the install against the pack, then checks the pack digest, game build, backend, replacements and DLL SHA-256 in `build-info.json`. A failed check stops the run, including when `--recovered` skipped a pack replacement. The command includes `--game-assembly` and omits `--il2cpp-data`.

```python
common.run_radical(exe, game, work, schemas, 120, common.child_env(),
                   pack=PACK, dn2cpp_package=PACKAGE)
```

Automated runs require 1 to 2147483647 frames. They run hidden with null audio unless you pass an absolute `wav:` path to a WAV file under the harness work root. Call `common.set_work(WORK)` for a port's own root.

Ports that manage their own run and play sessions can keep their environment, working directory and output handling. Only `dn2cpp_command` accepts zero for interactive play. It omits `--frames` because the host rejects `--frames 0`. Use absolute paths when changing directories.

```python
def launch(exe, game, work, schemas, frames, env):
    cmd = common.dn2cpp_command(exe, game, work, schemas, frames, pack=PACK, package=PACKAGE)
    work.mkdir(parents=True, exist_ok=True)
    return subprocess.call(cmd, env=env, cwd=work)
```

For checks without a launch, `common.verified_dn2cpp_assembly(game, PACK, PACKAGE)` returns the DLL path. All three calls accept `pack_env=` to resolve pack inputs separately from the child environment.

## Environment variables

| Variable | Behavior | Reader |
|---|---|---|
| `RADICAL_INPUT_SCRIPT=<file>` | Scripted keys, pads, mouse, rear touch (`backtouch <id> down\|move <x> <y>` / `up [x y]`, bottom-left `0..1`), text, focus, close by frame | `runtime/input/script.cpp` |
| `RADICAL_SYSTEM_LANGUAGE=<name>` | Pins `Application.systemLanguage` (case-insensitive, e.g. `English`) | `runtime/core/language.h`, `runtime/bindings/application.cpp` |
| `RADICAL_FIXED_DISPLAY=<w>x<h>` | Clamps window and `Screen.SetResolution` to fixed size (e.g. `960x544`) | `runtime/player/screen.cpp` |
| `RADICAL_FIXED_DT_AFTER_UPDATE=1` | With `RADICAL_FIXED_DT`, keep the first frame at time zero with the startup delta. Use for captures that set `Time.captureFramerate` inside the first Update. Frame numbering stays the same. | `runtime/player/timing.cpp` |
| `RADICAL_UNSCALED_TRACE=<file>` | With `RADICAL_FIXED_DT`, replay the unscaled frame clock from one ASCII row per Update, including startup and any tail frames. Each row contains the one-based Update number, unscaled delta in seconds (`0..60`) and unscaled timestamp in seconds, separated by spaces or tabs. Use finite nonnegative values (with delta `<= 60` seconds) and nondecreasing timestamps. The timestamp also drives deterministic `realtimeSinceStartup`. Scaled time and physics cadence still follow the fixed rate. Missing files and missing or malformed rows exit with code 2. Real-time runs ignore this option. | `runtime/player/timing.cpp` |
| `RADICAL_INITIAL_RANDOM_STATE` | With `RADICAL_FIXED_DT`, restore the initial `UnityEngine.Random` state in `rng0` through `rng3` order. Supply exactly four comma-separated eight-digit hex words, e.g. `00000001,00000002,00000003,00000004`. Invalid or all-zero input exits with code 2 on first RNG access. Unset keeps the fixed seed `0x5eed`. Real-time runs ignore this setting. Later game reseeding still applies. | `runtime/bindings/math.cpp` |
| `RADICAL_VSYNC=<0..4>` | Overrides `QualitySettings.vSyncCount` (bypassed in `RADICAL_FIXED_DT` runs) | `runtime/player/timing.cpp` |
| `RADICAL_RENDER_SCALE=<0.25..1.0>` | Scales eligible perspective screen cameras (`>= 0.999` or invalid = `1.0`) | `runtime/render/renderer.cpp` |
| `RADICAL_SKIN_POSE_EPS=<float>` | Opt-in bone-pose tolerance for `SkinnedMeshRenderer` CPU skinning cache (`0.0` = exact `memcmp`) | `runtime/render/skinning.cpp` |
| `RADICAL_AUDIO_RATE=<hz>` | Overrides mixer sample rate (`8000..192000`; Vita `<= 24000` mixes at 24 kHz and 2× upsamples to 48 kHz) | `runtime/audio/audio.cpp`, `runtime/audio/output_vita.cpp` |
| `RADICAL_AUDIO_UNDERRUNS=1` | Logs the first 256 voice underruns and overflow count at shutdown. Each row gives the DSP block start, clip, voice, worker, seek, ring depth and dry target gain through bus and listener faders. `last_resync_dsp` gives the mixer frame of the last completed worker resync after virtual playback on this stream (−1 if none). `missing_delta` and `missing` measure net growth and outstanding missing clip frames, including resampler lookahead. Muted voices can count too. | `runtime/audio/audio.cpp`, `runtime/audio/mixer.cpp` |
| `RADICAL_AUDIO_REAL_VOICES=<n>` | Overrides `AudioManager` real voice cap (`1..512`; Vita default caps at `min(m_RealVoiceCount, 16)`) | `runtime/audio/audio.cpp` |
| `RADICAL_RUN_IN_BACKGROUND=0\|1` | Overrides `PlayerSettings.runInBackground` | `runtime/player/player.cpp` |
| `RADICAL_XINPUT=0\|1` | Windows XInput override (`0` disables; `1` polls physical pads even when hidden/scripted) | `runtime/input/xinput_win32.cpp` |
| `RADICAL_RENDER_SHOT=<a,b,..>` | Writes `shot-<frame>-backbuffer.png` and `shot-<frame>-rt-<camera>.png` into `RADICAL_RENDER_PROBE_DIR` | `runtime/render/renderer.cpp` |
| `RADICAL_RENDER_PROBE=1` | Injects synthetic diagnostic draws/blits and saves `probe*.png` into `RADICAL_RENDER_PROBE_DIR` (`RADICAL_RENDER_PROBE_FRAME`, `RADICAL_RENDER_PROBE_SHADER`) | `runtime/render/probe.cpp` |
| `RADICAL_ANIM_TRACE=1` | Logs Animator clip/property bindings | `runtime/animation/animator_binding.cpp`, `animator_timeline.cpp` |
| `RADICAL_LOG_FIELDS=1`, `RADICAL_LOG_SCENE_DUMP=1` | Per-MonoBehaviour field dumps / per-GameObject scene dumps (verbose, off by default) | `runtime/assets/scene.cpp` |
| `RADICAL_LOG_SYNC=1` | Synchronous log writes (only for chasing unhandled crashes) | `runtime/core/log.cpp` |
| `RADICAL_LOG_COALESCE_MS=<ms>` | Coalesces async `radical.log` Info/Warn writes over `<ms>` ms (default `0` PC, `5000` Vita; `Error`/`RESULT`/`log_flush`/`log_close` still flush immediately) | `runtime/core/log.cpp`, `hosts/vita/game_main.cpp` |
| `RADICAL_GFX=null` | Skip D3D11 device creation for logic-only probes. Omit for graphics tests. | `runtime/gfx/d3d11/device_d3d11.cpp` |
| `RADICAL_FRAMES=0\|1` | Enables/disables writing `frames.tsv` (default `1` on PC and automated Vita runs, `0` on interactive Vita LiveArea launches) | `runtime/player/player.cpp`, `hosts/vita/game_main.cpp` |
| `RADICAL_MEM_LOG=1` | Full `I mem` object walk every 300 frames (default: O(1) periodic summary, full walk at shutdown) | `runtime/player/stats.cpp` |
| `RADICAL_GPU_PROFILE=1\|gpu\|gpu-split` | `1`: writes `gpu-profile.tsv` (D3D11 timestamps on PC, GXM submit counters on Vita). Vita `gpu`/`gpu-split`: hardware scene times (`RADICAL_GPU_PROFILE_WINDOW=<first>-<last>`) | `runtime/gfx/d3d11/device_d3d11.cpp`, `runtime/gfx/gxm/device_gxm.cpp`, `runtime/player/stats.cpp` |
| `RADICAL_GPU_COST=1` | Estimates Vita GPU ms per frame into `gpu-cost.tsv` on D3D11 ([gpu-cost.md](gpu-cost.md)) | `runtime/gfx/gpu_cost.h`, `device_d3d11.cpp` |
| `RADICAL_THREAD_CPU_EVERY=<n>` | Vita: logs per-thread CPU times every `n` frames | `runtime/player/stats.cpp`, `runtime/core/native_thread.cpp` |
| `RADICAL_STATE_HASH=1\|fixed` | Writes per-frame (and per-FixedUpdate) checksums to `run/state.tsv`; `RADICAL_STATE_HASH_KEY=path`, `RADICAL_STATE_HASH_DETAIL=<f,...>` | `runtime/player/state_hash.h` |
| `RADICAL_DRAW_LOG=1\|<file>` | Writes per-renderer/material draw frame ranges to `run/draw-log.tsv` (or `<file>`) | `runtime/render/draw_log.h` |
| `RADICAL_DATA_OVERLAY=<dir>` | Files in `<dir>` override matching files in `<data>` ([scene-cuts.md](scene-cuts.md)) | `runtime/serialize/asset_db.h` |
| `RADICAL_READ_ORDER_TRACE=<file>` | Main-thread serialized range/IO trace for `tools/serialized_order.py` (`-DRADICAL_READ_ORDER_TRACE=ON` desktop builds) | `hosts/common/host_common.cpp` |
| `RADICAL_PHYSICS2D_LOG=1` | Logs all Physics2D trigger/collision events including Stay (default: first 64 Enter/Exit) | `runtime/physics2d/world.cpp` |
| `RADICAL_PHYSICS2D_QUERY_LAYERS=0` | Disables Box2D tree layer-bit pruning for A/B | `runtime/physics2d/query.cpp` |
| `RADICAL_ICALL_COUNT=0\|1` | Wraps implemented icalls in counting thunks (default `1` PC, `0` Vita; stubs always counted) | `runtime/scripting/icalls.cpp` |
| `RADICAL_ICALL_REPORT=0` | Skip writing `icall-report.txt` at shutdown (enabled by default) | `runtime/player/report.cpp` |
| `RADICAL_ICALL_TRACE=<file>` | Win64 main-thread normalized icall trace (`RADICAL_ICALL_TRACE_FRAMES=a-b`, `RADICAL_ICALL_TRACE_MODE=hash`); compared via `tools/recovered/compare.py` | `runtime/scripting/trace.cpp` |
| `RADICAL_FIRST_USE_TRACE=<file>`, `RADICAL_FIRST_USE=<file\|none>` | Records / loads first-use preload list (default `<data>/radical-first-use.txt` if present) | `runtime/player/first_use.cpp` |
| `RADICAL_TEST_CALLS=<file>` | TEST-ONLY: invokes allowlisted static methods (`RADICAL_TEST_CALLS_ALLOW=<sigs\|@file>`), `frame <n> load-scene <idx>`, or `frame <n> gc-collect` after checking sandboxed saves (Vita requires `--vita-test-controls`) | `runtime/player/test_calls.h` |

**Relative path resolution:** CLI paths plus `RADICAL_INPUT_SCRIPT`, `RADICAL_RENDER_PROBE_DIR`, `RADICAL_AUDIO=wav:`, `RADICAL_TEST_CALLS`, `RADICAL_TEST_CALLS_ALLOW=@`, `RADICAL_ICALL_TRACE`, `RADICAL_TEXTURE_PACK`, `RADICAL_TEXTURE_SUBST`, and `RADICAL_CG_PROGRAMS` resolve against the launch directory. After switching cwd to `<work>/run`, `RADICAL_DATA_OVERLAY`, `RADICAL_DRAW_LOG`, `RADICAL_FIRST_USE`, `RADICAL_FIRST_USE_TRACE`, `RADICAL_READ_ORDER_TRACE`, and `RADICAL_GPU_COST_SHADERS` resolve there. For engine cache/fast-path A/B switches, see [engine-switches.md](engine-switches.md).

## Run outputs

Under `--work`: `run/radical.log`, `run/icall-report.txt`, `run/frames.tsv` (`tools/frames.py` / `tools/spikes.py`), optional `run/state.tsv` / `run/draw-log.tsv` / `run/gpu-cost.tsv`, `sandbox/`, and screenshots. `I mem` reports reproducible tracked native heap estimates (`runtime/core/heap_bytes.h`, modeled on Windows LFH 8B header / 16B granules) by subsystem, top 12 classes, and engine tables.

## First-use lists

Ports record deterministic first-use loads (`obj`, `so`, `tex`, `var`, `bank`, `io`) so Radical pre-reads bytes, opens FSB5 bank headers, preloads safe `L`-class assets (no managed code: Material, Texture2D, Mesh, Shader, Sprite, AnimationClip, etc.; `S` roots like prefabs/MonoBehaviours only read bytes ahead), prewarms speculative textures, and warms shader variants during scene load instead of gameplay frames (`runtime/player/first_use.{h,cpp}`, `RADICAL_FIRST_USE_MIB` default 8 MiB, 32 MiB free C-heap guard):

```sh
# 1. Record on a rendering device (D3D11 + optional console traces) with RADICAL_FIRST_USE_TRACE=<file>
# 2. Merge traces into <data>/radical-first-use.txt:
python -I tools/first_use.py make <trace>... -o radical-first-use.txt
# 3. Verify remaining storage reads on gameplay frames (exit 1 if any):
python -I tools/first_use.py lazy <trace> --fail
python -I tools/first_use.py audit <trace> --min-ms 5
```

Stale entries whose file/path ID class or serialized size changed are safely ignored (falling back to lazy loads).

## State hash

`RADICAL_STATE_HASH=1` (or `=fixed` to also hash each FixedUpdate step) writes 64-bit hashes of exact float bits to `run/state.tsv` (`STATE f=<frame> h=<hex> n=<entries>`), covering `Time`/RNG globals, active scene/runtime GameObject world transforms, simulated Rigidbody2Ds, and enabled Animators (read-only, no managed calls). Compare runs on the same platform/renderer; use `RADICAL_STATE_HASH_KEY=path` when instance IDs differ (e.g. [scene cuts](scene-cuts.md)), and `RADICAL_STATE_HASH_DETAIL=<f,...>` to dump per-object values.

```sh
python -I tools/state_diff.py <runA> <runB>   # exit 0 match, 1 diff, 2 bad input
```

## Draw log & reading saves

- `RADICAL_DRAW_LOG=1` writes `run/draw-log.tsv` (`kind object material shader scene first last frames ranges`) for renderers and screen-space canvases drawn in each camera's scene list (`render/sprite.cpp`).
- `tools/coverage/nrbf.py <file.dat> [member ...]` reads .NET BinaryFormatter (MS-NRBF) save files (`--self-test` runs checks).
