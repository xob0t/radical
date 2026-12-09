# The run harness

What a script needs to run `radical.exe` unattended and read what happened, for any game. Game ports build their coverage runs, save tests and menu-path scripts on it, and keep those in their own repos.

## Running radical.exe from a script

Every run is hidden, silent and bounded (AGENTS.md): `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null` or `RADICAL_AUDIO=wav:<file>`, and always `--frames N`. `RADICAL_FIXED_DT=1` makes a run deterministic: every frame advances the clock by the same step.

`tools/coverage/common.py` gives scripts the same rules:

- `output_dir(path)`: `path` resolved. It exits unless the path is inside the work folder, and not the work folder itself.
- `fresh_dir(path)`: empties and recreates a folder, but only one these tools made. Each carries the `.radical-coverage-output` marker, so a mistyped `--out` can't remove anything else.
- `set_work(path)`: the work folder those two allow. It is Radical's `work/` by default. A port's script passes its own `work/`.
- `child_env(**extra)`: a clean environment. Every inherited `RADICAL_*` variable is dropped. Then `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null`, `RADICAL_FIXED_DT=1` and `RADICAL_SYSTEM_LANGUAGE=English` are set, plus only the `RADICAL_*` variables the caller names (passing `None` drops a default). It refuses a visible window or speaker audio.
- `run_radical(exe, game, work, schemas, frames, env, game_assembly=None, il2cpp_data=None, steam_appid=None)`: one run with an explicit positive `--frames`, and stdout in `<work>/stdout.txt`. With `game_assembly` and `il2cpp_data` (together), it runs a recovered build (recovered.md). `steam_appid`, if given, is passed as `--steam-appid` for an un-stubbed Steam binary.
- `EXE` and `SCHEMAS`: Radical's `build/radical.exe` and `work/typetrees`.

A port's script puts Radical's `tools/coverage` on `sys.path` and imports `common`. Before that it checks `run_harness` in Radical's `tools/api.json` (game-pack.md, "Versions"); this page describes version 3.

## What a run can be given

| Variable | What it does | Where |
| --- | --- | --- |
| `RADICAL_INPUT_SCRIPT=<file>` | scripted keys, pads, mouse, touch, text, focus and close, by frame | `runtime/input/script.cpp` (format at the top) |
| `RADICAL_SYSTEM_LANGUAGE=<name>` | pins `Application.systemLanguage` to a Unity `SystemLanguage` enum name (case-insensitive, e.g. `English`, `Japanese`, `Russian`) so automated test runs and before/after screenshots do not vary by host/console UI language; unset or empty uses the platform language (stored player choices such as `PlayerPrefs` still win over it, as in Unity) | `runtime/core/language.h`, `runtime/bindings/application.cpp` |
| `RADICAL_RENDER_SHOT=<a,b,..>` with `RADICAL_RENDER_PROBE_DIR=<dir>` | back-buffer and camera-target PNGs at those frames: `shot-<frame>-backbuffer.png` and, per camera with a target texture, `shot-<frame>-rt-<camera GameObject>.png` | `runtime/render/probe.cpp` |
| `RADICAL_ANIM_TRACE=1` | logs each Animator's binding to the scene (clips, bindings bound, properties, root motion); bindings it can't animate are logged once per kind either way | `runtime/animation/animator.cpp` |
| `RADICAL_ANIM_PRESERVE_PULSES=off\|entry\|always` | how the Animator treats an `m_IsActive` / `m_Enabled` pulse shorter than the frame step: `off` samples only the step's end; `entry` (PC default) replays pulses that start at a freshly entered state's entry time, as entry-time AnimationEvents fire; `always` (Vita default) also replays mid-clip pulses a long step jumps over, so OnEnable side effects authored for 60 Hz still fire below 60 fps. Only emitters are replayed, so gameplay is what sampling the step's end gives: every component the pulse enables (the GameObject's whole subtree) must be a Transform, renderer, ParticleSystem, AudioSource or a script `RADICAL_ANIM_PULSE_SCRIPTS` names; anything else (a collider, an Animator, any other script) or a subtree of bare Transforms keeps the pulse skipped | `runtime/animation/animator.cpp` |
| `RADICAL_ANIM_PULSE_SCRIPTS=<Ns.Class,...>` | managed classes (full names, comma-separated) whose enabling a game declares presentation-only, such as its sound emitters, so a skipped activation pulse on them is replayed (`RADICAL_ANIM_PRESERVE_PULSES`); a port sets it, unset replays no script | `runtime/animation/animator.cpp` |
| `RADICAL_LOG_FIELDS=1` | per-MonoBehaviour field dumps (`fields` lines) and the "is not a MonoBehaviour" notes while a scene loads; off by default, since a big scene writes tens of MB | `runtime/assets/scene.cpp` |
| `RADICAL_LOG_SCENE_DUMP=1` | one `scene` line per GameObject of a loaded scene (instance id, active, layer, tag, local position, parent, components); off by default | `runtime/assets/scene.cpp` |
| `RADICAL_LOG_SYNC=1` | writes log lines synchronously instead of through the background writer thread; only needed when chasing an unhandled crash (not needed for normal Vita runs after #332) | `runtime/core/log.cpp` |
| `RADICAL_MEM_LOG=1` | runs the full per-subsystem and per-class `I mem` object walk every 300 frames instead of the O(1) light summary (the full walk always runs at end of run) | `runtime/player/stats.cpp` |
| `RADICAL_GPU_PROFILE=1` | enables per-frame GPU/submit profiling and writes `gpu-profile.tsv` beside `frames.tsv`: D3D11 GPU timestamp queries + state/RT counters on PC (#224), and GXM CPU-submit stage/draw counters on PS Vita (#277) | `runtime/gfx/d3d11/device_d3d11.cpp`, `runtime/gfx/gxm/device_gxm.cpp`, `runtime/player/stats.cpp` |
| `RADICAL_PHYSICS2D_LOG=1` | every Physics2D trigger and collision event (Stay too) in the log; without it, the first 64 Enter/Exit events | `runtime/physics2d/world.cpp` |
| `RADICAL_ICALL_COUNT=0\|1` | wraps implemented icalls in counting thunks for `icall-report.txt` (default `1` on PC; default `0` on PS Vita where implemented icalls are bound directly; `RADICAL_ICALL_TRACE` forces counting on; stubbed icalls are always counted) | `runtime/scripting/icalls.cpp` |
| `RADICAL_ICALL_TRACE=<file>` | the icall trace (recovered.md, "Comparison tooling") | `runtime/scripting/trace.cpp` |
| `RADICAL_TEST_CALLS=<file>` | TEST-ONLY: calls the game's own static methods at given frames, after checking that the save paths resolve inside `<work>/sandbox`; a `frame <n> load-scene <build index>` line loads a build scene through the engine's loader (no game method, so no allowlist entry); a `frame <n> gc-collect` line runs a full collection of the managed heap (no allowlist entry either). On the PS Vita the harness works only in a VPK built with `--vita-test-controls` (docs/vita-game.md, the host); there a run with `RADICAL_TEST_CALLS` saves in `<out>/sandbox/<product>`, the harness's sandbox, so its calls never touch the player's saves | `runtime/player/test_calls.h` |
| `RADICAL_TEST_CALLS_ALLOW=<entries>` or `=@<file>` | the methods `RADICAL_TEST_CALLS` may call, each by its exact signature (`Namespace.Class.method(iib)`: `i` int32, `b` bool; entries split by `;`, `,` or white space). Unset or empty, every call is refused: the engine allows nothing by itself, the port names what its run needs | `runtime/player/test_calls.h` |

Relative paths in these are resolved against the folder radical.exe is started from (AGENTS.md).

## What a run leaves

Under `--work`: `run/radical.log` (warnings `W`, errors `E`, managed exceptions, `I mem` and `I progress` lines), `run/icall-report.txt` (every icall bound and, in first-call order, each one called, implemented or `STUB`), the sandbox the game saved into (`sandbox/`), and the screenshots.

## Reading saves

`tools/coverage/nrbf.py` is a read-only reader for .NET BinaryFormatter files (MS-NRBF), which Unity games often use for saves:

```
python -I tools/coverage/nrbf.py <file.dat> [member ...]     # prints the members, or all
python -I tools/coverage/nrbf.py --self-test                 # the reference resolver's checks
```

It refuses cyclic object graphs, and resolves an object referenced twice only once.
