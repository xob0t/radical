# The run harness

What a script needs to run `radical.exe` unattended and read what happened, for any game. Game ports build their coverage runs, save tests and menu-path scripts on it, and keep those in their own repos.

## Running radical.exe from a script

Every run is hidden, silent and bounded (AGENTS.md): `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null` or `RADICAL_AUDIO=wav:<file>`, and always `--frames N`. `RADICAL_FIXED_DT=1` makes a run deterministic: every frame advances the clock by the same step. In such a run the null mixer follows the frames too, as a WAV output does (`runtime/audio/audio.h`), so a sound ends on the same frame every run and what the game does when it ends replays; `RADICAL_AUDIO_CLOCK=realtime` puts it back on the wall clock. On Windows the D3D11 device of such a run is made with `D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS`, so the driver works on no threads of its own. With them, the same frame from byte-identical draws came out one or two levels different in a few pixels whenever the CPU and the GPU were paced differently (another GameAssembly build, `RADICAL_GPU_COST`'s queries), and the gate saw a screenshot DIFF with an identical state hash (`runtime/gfx/d3d11/device_d3d11.cpp`).

[Particle seeds](../runtime/particles/simulate.cpp) are deterministic even without `RADICAL_FIXED_DT`. Replaying the same particles also requires matching simulation steps and inputs. With `useAutoRandomSeed` on, Radical combines a fixed run seed with a hierarchy hash and a counter for that hash. On first use it caches the hash of GameObject names up the hierarchy and ranks among same-named siblings. Systems with the same hash, including same-named roots, take seeds in playback order. Other systems leave that sequence alone. With automatic seeding off, fresh playback uses `randomSeed`. Resuming preserves the generator state. Sub-emission schedules use the parent particle's seed and the sub-emitter entry index.

On PC, reaching `--frames` ends the player just like closing the window or accepting `Application.Quit()`.
After the final frame and before saving PlayerPrefs, Radical sends `OnApplicationQuit` once to scripts on active
GameObjects, including disabled behaviours. A bounded run can therefore write saves in its sandbox.
`--ignore-quit` lets the loop continue past a request. The message waits until the run actually ends.

`tools/coverage/common.py` gives scripts the same rules:

- `output_dir(path)`: `path` resolved. It exits unless the path is inside the work folder, and not the work folder itself.
- `fresh_dir(path)`: empties and recreates a folder, but only one these tools made. Each carries the `.radical-coverage-output` marker, so a mistyped `--out` can't remove anything else.
- `set_work(path)`: the work folder those two allow. It is Radical's `work/` by default. A port's script passes its own `work/`.
- `child_env(**extra)`: a clean environment. Every inherited `RADICAL_*` variable is dropped. Then `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null`, `RADICAL_FIXED_DT=1` and `RADICAL_SYSTEM_LANGUAGE=English` are set, plus only the `RADICAL_*` variables the caller names (passing `None` drops a default). It refuses a visible window or speaker audio.
- `run_radical(exe, game, work, schemas, frames, env, timeout=1800, game_assembly=None, il2cpp_data=None, steam_appid=None)` runs a positive number of frames and saves standard output in `<work>/stdout.txt`. The helper requires `game_assembly` and `il2cpp_data` together for [recovered Windows IL2CPP builds](recovered.md). For a dn2cpp build, invoke the host directly with `--game-assembly` and omit `--il2cpp-data`. The optional `steam_appid` maps to `--steam-appid`. Use a port build with store calls stubbed for unattended runs.
- `EXE` and `SCHEMAS`: Radical's `build/radical.exe` and `work/typetrees`.

A port's script puts Radical's `tools/coverage` on `sys.path` and imports `common`. Before that it checks `run_harness` in Radical's `tools/api.json` (game-pack.md, "Versions"); this page describes version 3.

## What a run can be given

| Variable | What it does | Where |
| --- | --- | --- |
| `RADICAL_INPUT_SCRIPT=<file>` | scripted keys, pads, mouse, rear touch (`backtouch <id> down\|move <x> <y>` / `up [x y]`, normalized `0..1`, bottom-left origin; enables `Radical.Input.BackTouchSupported()` on PC), text, focus and close, by frame | `runtime/input/script.cpp` (format at the top) |
| `RADICAL_SYSTEM_LANGUAGE=<name>` | pins `Application.systemLanguage` to a Unity `SystemLanguage` enum name (case-insensitive, e.g. `English`, `Japanese`, `Russian`) so automated test runs and before/after screenshots do not vary by host/console UI language; unset or empty uses the platform language (stored player choices such as `PlayerPrefs` still win over it, as in Unity) | `runtime/core/language.h`, `runtime/bindings/application.cpp` |
| `RADICAL_FIXED_DISPLAY=<w>x<h>` | the screen is a fixed display of that size, as on a console: the window is that size and `Screen.SetResolution` is clamped to it (the PS Vita's `960x544`), so a PC run shows what a game lays out and draws at a console's resolution | `runtime/player/screen.cpp` |
| `RADICAL_VSYNC=<0..4>` | overrides `QualitySettings.vSyncCount` for frame pacing (clamped to `0..4`; still controls software pacing in hidden-window runs; bypassed only in `RADICAL_FIXED_DT` deterministic runs) | `runtime/player/timing.cpp` |
| `RADICAL_RENDER_SCALE=<0.25..1.0>` | scales eligible perspective cameras rendering to the screen (excluding orthographic cameras and explicit target textures); positive values clamp to `[0.25, 1.0]`, while non-positive, invalid, or `>= 0.999` values use `1.0` | `runtime/render/renderer.cpp` |
| `RADICAL_SKIN_POSE_EPS=<float>` | opt-in bone-pose change tolerance for `SkinnedMeshRenderer` CPU skinning cache reuse (default `0.0` = exact `memcmp`) | `runtime/render/skinning.cpp` |
| `RADICAL_AUDIO_RATE=<hz>` | overrides the mixer sample rate (`8000..192000` Hz) where the output does not impose one; on PS Vita, rates `<= 24000` mix at 24 kHz and 2× linear-upsample into the 48 kHz `sceAudioOut` main port | `runtime/audio/audio.cpp`, `runtime/audio/output_vita.cpp` |
| `RADICAL_AUDIO_REAL_VOICES=<n>` | overrides the `AudioManager` real voice limit (`1..512`; PS Vita caps the default to `min(m_RealVoiceCount, 16)`, running excess voices virtually) | `runtime/audio/audio.cpp` |
| `RADICAL_RUN_IN_BACKGROUND=0\|1` | overrides `PlayerSettings.runInBackground` for tests | `runtime/player/player.cpp` |
| `RADICAL_XINPUT=0\|1` | Windows XInput gamepad polling override (`0` disables everywhere; `1` reads physical pads even with a hidden window or an active `RADICAL_INPUT_SCRIPT`, which otherwise skip them) | `runtime/input/xinput_win32.cpp` |
| `RADICAL_RENDER_SHOT=<a,b,..>` with `RADICAL_RENDER_PROBE_DIR=<dir>` | back-buffer and camera-target PNGs at those frames: `shot-<frame>-backbuffer.png` and, per camera with a target texture, `shot-<frame>-rt-<camera GameObject>.png` | `runtime/render/probe.cpp` |
| `RADICAL_ANIM_TRACE=1` | logs each Animator's binding to the scene (clips, bindings bound, properties, root motion); bindings it can't animate are logged once per kind either way | `runtime/animation/animator_binding.cpp`, `runtime/animation/animator_timeline.cpp` |
| `RADICAL_LOG_FIELDS=1` | per-MonoBehaviour field dumps (`fields` lines) and the "is not a MonoBehaviour" notes while a scene loads; off by default, since a big scene writes tens of MB | `runtime/assets/scene.cpp` |
| `RADICAL_LOG_SCENE_DUMP=1` | one `scene` line per GameObject of a loaded scene (instance id, active, layer, tag, local position, parent, components); off by default | `runtime/assets/scene.cpp` |
| `RADICAL_LOG_SYNC=1` | writes log lines synchronously instead of through the background writer thread; only needed when chasing an unhandled crash (not needed for normal Vita runs after #332) | `runtime/core/log.cpp` |
| `RADICAL_MEM_LOG=1` | runs the full per-subsystem and per-class `I mem` object walk every 300 frames instead of the O(1) light summary (the full walk always runs at end of run) | `runtime/player/stats.cpp` |
| `RADICAL_GPU_PROFILE=gpu` or `gpu-split` | On PS Vita, `gpu` logs hardware scene times (`gxm-gpu-profile`). Limit the interval with `RADICAL_GPU_PROFILE_WINDOW=<first>-<last>`. The `gpu-split` mode inserts extra scene boundaries to isolate passes. Measure normal frame times separately with profiling off. | `runtime/gfx/gxm/device_gxm.cpp` |
| `RADICAL_GPU_PROFILE=1` | enables per-frame GPU/submit profiling and writes `gpu-profile.tsv` beside `frames.tsv`: D3D11 GPU timestamp queries + state/RT counters on PC (#224), and GXM CPU-submit stage/draw counters on PS Vita (#277). On the Vita, `RADICAL_GPU_PROFILE_WINDOW=<first>-<last>` limits the log's CPU-submit summary (per-draw stage times, what draws change, `sceGxmBeginScene`/`sceGxmEndScene` per scene) to those frames | `runtime/gfx/d3d11/device_d3d11.cpp`, `runtime/gfx/gxm/device_gxm.cpp`, `runtime/player/stats.cpp` |
| `RADICAL_GPU_COST=1` | estimates every frame's PS Vita GPU time from what it draws and writes `gpu-cost.tsv` beside `frames.tsv` (D3D11); `RADICAL_CG_PROGRAMS`, `RADICAL_GPU_COST_SHADERS`, `RADICAL_GPU_COST_TARGET_SCALE` and `RADICAL_GPU_COST_DUMP` refine it ([gpu-cost.md](gpu-cost.md)). Changes nothing else in the run | `runtime/gfx/gpu_cost.h`, `runtime/gfx/d3d11/device_d3d11.cpp` |
| `RADICAL_THREAD_CPU_EVERY=<n>` | PS Vita: every n frames, a `frame <f>: CPU by thread ...` line in the log with each thread's CPU time since the last such line (or slow frame's), so a window's CPU per thread is the sum of the lines that end in it (a decoder thread's share of a core in a fight phase). Elsewhere nothing | `runtime/player/stats.cpp`, `runtime/core/native_thread.cpp` |
| `RADICAL_STATE_HASH=1` or `=fixed` | a checksum of the simulated state after every frame (`=fixed`: after every FixedUpdate step too) in `run/state.tsv` ("State hash" below); off by default | `runtime/player/state_hash.h` |
| `RADICAL_DRAW_LOG=1` or `=<file>` | what the run drew: one row per renderer and material a camera drew, with the frames it was drawn in, in `run/draw-log.tsv` (or that file), written at the end of the run ("Draw log" below); off by default | `runtime/render/draw_log.h` |
| `RADICAL_DATA_OVERLAY=<dir>` | files in `<dir>` stand in for the data folder's files of the same name (a port's scene cuts, [scene-cuts.md](scene-cuts.md)); the log names each one | `runtime/serialize/asset_db.h` |
| `RADICAL_READ_ORDER_TRACE=<file>` | main-thread serialized ranges and loader file requests for [packing in read order](serialized-order.md), desktop builds configured with `-DRADICAL_READ_ORDER_TRACE=ON` only | `hosts/common/host_common.cpp` |
| `RADICAL_STATE_HASH_KEY=path` | the state hash keyed by GameObject path instead of instance id ("State hash" below) | `runtime/player/state_hash.h` |
| `RADICAL_STATE_HASH_DETAIL=<frame>[,<frame>...]` | on those frames, every value the hash covers, by object, in `state.tsv` too | `runtime/player/state_hash.h` |
| `RADICAL_PHYSICS2D_LOG=1` | every Physics2D trigger and collision event (Stay too) in the log; without it, the first 64 Enter/Exit events | `runtime/physics2d/world.cpp` |
| `RADICAL_PHYSICS2D_QUERY_LAYERS=0` | Physics2D queries walk Box2D's tree without its layer bits (every fixture in the box reached, then filtered), for A/B against the layer-pruned walk (`physics2d.cmake`, "Layer-pruned queries") | `runtime/physics2d/query.cpp` |
| `RADICAL_ICALL_COUNT=0\|1` | wraps implemented icalls in counting thunks for `icall-report.txt` (default `1` on PC; default `0` on PS Vita where implemented icalls are bound directly; `RADICAL_ICALL_TRACE` forces counting on; stubbed icalls are always counted) | `runtime/scripting/icalls.cpp` |
| `RADICAL_ICALL_TRACE=<file>` | the icall trace (recovered.md, "Comparison tooling") | `runtime/scripting/trace.cpp` |
| `RADICAL_FIRST_USE_TRACE=<file>` | the first-use trace: what the game loads, the texels it reads, the shader variants it makes and the audio banks it opens after a scene's own objects are in ("First-use lists" below) | `runtime/player/first_use.cpp` |
| `RADICAL_FIRST_USE=<file>` or `=none` | the first-use list to load with each listed scene; unset, `<data>/radical-first-use.txt` when the data folder has one; `none` or `0` turns it off | `runtime/player/first_use.cpp` |
| `RADICAL_TEST_CALLS=<file>` | TEST-ONLY: calls the game's own static methods at given frames, after checking that the save paths resolve inside `<work>/sandbox`; a `frame <n> load-scene <build index>` line loads a build scene through the engine's loader (no game method, so no allowlist entry); a `frame <n> gc-collect` line runs a full collection of the managed heap (no allowlist entry either). On the PS Vita the harness works only in a VPK built with `--vita-test-controls` (docs/vita-game.md, the host); there a run with `RADICAL_TEST_CALLS` saves in `<out>/sandbox/<product>`, the harness's sandbox, so its calls never touch the player's saves | `runtime/player/test_calls.h` |
| `RADICAL_TEST_CALLS_ALLOW=<entries>` or `=@<file>` | the methods `RADICAL_TEST_CALLS` may call, each by its exact signature (`Namespace.Class.method(iib)`: `i` int32, `b` bool; entries split by `;`, `,` or white space). Unset or empty, every call is refused: the engine allows nothing by itself, the port names what its run needs | `runtime/player/test_calls.h` |

The PC host resolves command-line paths against the launch directory. It also resolves `RADICAL_INPUT_SCRIPT`, `RADICAL_RENDER_PROBE_DIR`, the path after `wav:` in `RADICAL_AUDIO`, `RADICAL_TEST_CALLS`, the path after `@` in `RADICAL_TEST_CALLS_ALLOW` and `RADICAL_ICALL_TRACE` there.

The host then changes directory to `<work>/run`. Relative paths in `RADICAL_DATA_OVERLAY`, `RADICAL_DRAW_LOG`, `RADICAL_FIRST_USE`, `RADICAL_FIRST_USE_TRACE`, `RADICAL_READ_ORDER_TRACE` and `RADICAL_GPU_COST_SHADERS` resolve there. Use absolute paths in scripts that change working directories.

The switches that turn off an engine cache, fast path or prewarm for an A/B run (`RADICAL_BATCHING`, `RADICAL_CULL_CACHE`, `RADICAL_PHYSICS2D_SUBSTEP_CACHE` and others) are in [engine-switches.md](engine-switches.md), with their defaults, how each is parsed and when it is read.

## What a run leaves

Under `--work`: `run/radical.log` (warnings `W`, errors `E`, managed exceptions, `I mem` and `I progress` lines), `run/icall-report.txt` (every icall bound and, in first-call order, each one called, implemented or `STUB`), `run/frames.tsv` (per-frame times), `run/state.tsv` with `RADICAL_STATE_HASH`, `run/draw-log.tsv` with `RADICAL_DRAW_LOG=1`, the sandbox the game saved into (`sandbox/`), and the screenshots.

`I mem` heap bytes are an estimate of tracked native allocations (`runtime/core/heap_bytes.h`), modeled after the Windows 11 x64 LFH process heap's 8-byte header and 16-byte granules (measured within 2 to 7% of Windows private bytes across 200,000 blocks per size from 16 to 1024 bytes; unhandled object classes default to `sizeof(Object)`). Unlike OS private bytes — which can swing by about ±50 MiB between runs of the same PC build due to D3D11 driver allocations — accounted heap bytes stay reproducible. At the end of each run (and every 300 frames with `RADICAL_MEM_LOG=1`; otherwise periodic lines print an O(1) light summary), `I mem` logs a per-subsystem breakdown, the top 12 classes by estimated cost, and a `tables:` line for non-object engine tables (the first-use list, `GameObject.Find`'s name index, script and tick lists, physics step caches, particle seed counts, open audio bank header tables, and bus reverb delay lines).

## First-use lists

A port's routes make the same first uses on every run: the first `Resources.Load` of a menu's data, an attack's sprites, a prefab's first spawn. A first-use list names them so the engine loads them during the scene's own load, not on a visible frame. The whole mechanism is in [first-use.md](first-use.md); a port's cycle is:

1. **Record.** Run each route with `RADICAL_FIRST_USE_TRACE=<file>`, one trace per run, on a device that draws (Windows' D3D11, hidden). A null-renderer run reads no texels, so its trace has no texture rows. Add traces from the device the list is for (a console's runs with the same variable), since what only that device does is only in its traces.
2. **Merge.** `python -I tools/first_use.py make <trace>... -o radical-first-use.txt` merges them into one list in first-use order. The same traces always give the same list. `make` refuses traces that load objects but read no texels unless `--allow-no-textures`.
3. **Ship.** The port keeps the list with its data and stages it as `<data>/radical-first-use.txt`, which the engine reads by default. `RADICAL_FIRST_USE=<file>` points at another, and `=none` runs without one.
4. **Check.** Run a route with the list and its trace on, then `python -I tools/first_use.py lazy <trace> --fail`: it prints the storage reads still left to the game's frames and exits 1 if there are any. `audit <trace> --min-ms 5` ranks what each scene's first uses cost.
5. **Retrace** when the routes, the game's data or the port's passes and compat change. The engine uses a line only while the data still has an object of the recorded class and serialized size at that file and path ID, so a stale list degrades to the game's own lazy loads rather than loading the wrong object.

First-use traces are not icall traces or state hashes: they measure loads and reads, not behaviour.

## State hash

A game-agnostic gate for behaviour changes: run the same route twice (two builds, or the same build twice) under `RADICAL_FIXED_DT` and compare the state of the game frame by frame, with no trace code in the game or its port.

With `RADICAL_STATE_HASH=1`, the engine hashes the simulated state after each frame's update (after LateUpdate and the frame's pending destroys, before rendering) and writes one line to `run/state.tsv`:

```
STATE f=<frame> h=<64-bit hash, 16 hex digits> n=<entries hashed>
```

`RADICAL_STATE_HASH=fixed` also writes one line after every FixedUpdate step (after its physics and `WaitForFixedUpdate` coroutines), before that frame's `STATE` line; `s` counts the frame's steps from 0:

```
FIXED f=<frame> s=<step> h=<hash> n=<entries>
```

The hash covers, sorted by kind and then instance id (never by pointer or table slot, so the same run gives the same order), with every value as its exact float bits:

- the globals: `Time.frameCount`, `time`, `fixedTime`, and `UnityEngine.Random`'s state;
- every active GameObject of a scene or made at run time (not a prefab's objects loaded as an asset): its world position, rotation and scale (composed from the local values root first; the scale is the product of the local scales);
- every simulated Rigidbody2D on an active GameObject: position, angle, velocity and angular velocity, as the physics world has them;
- every enabled Animator on an active GameObject: per layer, the current state's full path hash and normalized time.

Compare hashes made on one platform with one renderer: the D3D11 path makes runtime objects the null renderer doesn't, so instance ids (and the hash) differ between a Windows run and a Colab run of the same route even when they play the same ([gate.md](gate.md), "Why Linux and Windows play the same"); compare their traces instead.

Reading this state changes nothing a game can see: no managed code runs, and no Animator or physics state is made or advanced. A game that keeps its state in its own managed objects (a GameMaker-style runner drawing from scripts, say) shows little of it here; such a port still needs its own trace.

`RADICAL_STATE_HASH_KEY=path` identifies each entry by a hash of its GameObject's path from the root (names joined
by `/`) instead of its instance id, and orders entries with the same path by their values. Two runs whose objects were
created in another order, or one of which never loaded objects that stay inactive, then hash the same when the same
objects are in the same places with the same values: a run on a port's scene cuts against one on the game's own level
files ([scene-cuts.md](scene-cuts.md)). It can't tell two same-named siblings that swap their values apart. `=id`
(the default) is the instance-id keying above.

`RADICAL_STATE_HASH_DETAIL=<frame>[,<frame>...]` adds, on those frames, one line per entry after its record's `STATE` or `FIXED` line, with the values that went into the hash; the GameObject's path (names from the root, joined by `/`) goes last, since names may hold spaces:

```
DETAIL f=<frame> s=<step or -> <kind> id=<instance id> sub=<layer> <field>=<value> ... path=<path>
```

Kinds and fields: `globals` (`frame_count time fixed_time rng0 rng1 rng2 rng3`), `go` (`px py pz rx ry rz rw sx sy sz`), `rb2d` (`x y angle vx vy av`; the angle in radians, `av` in degrees per second), `anim` (`state t`, `sub` the layer). Floats print with 9 significant digits, doubles with 17: both exact.

`tools/state_diff.py A B` compares two runs (each a `state.tsv`, a `--work` folder or its `run/` folder). It prints the first frame or FixedUpdate step whose hash differs, or where one run stops. If both runs dumped that record, it names the first differing object (and, when that is the globals, the first differing GameObject, Rigidbody2D or Animator too), its path and its fields; otherwise it uses the first later record both dumped, and says which `RADICAL_STATE_HASH_DETAIL` frame to run again with. Exit status 0 when the runs match, 1 when they differ, 2 on bad input.

The cost when on is logged at the end of the run (`state hash: <n> records, cost p50 ... ms`); in Rubinite's BeastLevel (about 1,400 entries) the median is about 0.5 ms a record on PC. When off, the frame loop pays one branch.

## Draw log

`RADICAL_DRAW_LOG=1` records what a run drew, for a port's effect coverage: which of a scene's materials, shaders and
particle systems its routes and benches reached, with no trace code in the game. A renderer counts as drawn in a frame
when a camera's culled, sorted scene list holds it (`render/sprite.cpp`, `draw_scene_list`): sprites, meshes, particle
systems, tilemaps, sprite shapes, lines and trails, one row per renderer and material, and screen-space canvases as one
row each. At the end of the run (after `Application.Quit` too) `run/draw-log.tsv` gets

```
kind  object  material  shader  scene  first  last  frames  ranges
```

`object` is the renderer's GameObject name, `scene` the active scene when it was first drawn, `frames` the number of
frames it was drawn in and `ranges` those frames as runs (`120-480,900-911`). A port intersects `ranges` with its
measurement windows to say what a bench drew; Rubinite's `tools/bench_phases.py coverage` lists what a fight's data can
draw and the bench never did. Off, the draw loop pays one load and a branch.

## Reading saves

`tools/coverage/nrbf.py` is a read-only reader for .NET BinaryFormatter files (MS-NRBF), which Unity games often use for saves:

```
python -I tools/coverage/nrbf.py <file.dat> [member ...]     # prints the members, or all
python -I tools/coverage/nrbf.py --self-test                 # the reference resolver's checks
```

It refuses cyclic object graphs, and resolves an object referenced twice only once.
