# Unity conformance suite

Small probes check single Unity behaviours, independent of any game. Each probe is run once in Unity's own player,
which records what Unity does (the **golden**, checked in). Radical runs the same probe on every test run and is
compared with the golden line by line. A difference shows up here before it shows up in a game.

```
python -I tools/conformance/conformance.py player     # Unity's editor builds the probes' player (needs Unity)
python -I tools/conformance/conformance.py goldens    # Unity's player records tests/conformance/goldens (needs Unity)
python -I tools/conformance/conformance.py build      # Radical's direct-Mono pipeline + dn2cpp builds the player's code
python -I tools/conformance/conformance.py test       # radical.exe runs every probe and compares (ctest unity_conformance)
python -I tools/conformance/conformance.py check      # the case files, probe docs and goldens agree (ctest conformance_cases)
python -I tools/conformance/conformance.py docs       # prints the probe table and the known differences
```

## Unity 2020 PC comparison

Use the separate Unity 2020.3.49f1 project to compare navigation and 3D physics one tick at a time.
It shares the runner with the Unity 6 suite. The scenes, recorded traces and build
directory are separate. No installed game or game assets are needed.

Build Radical for Windows with `RADICAL_NAVMESH=ON` for the ramp cases and
`RADICAL_PHYSICS3D=ON` for the joint cases. Prepare the player and its
Mono arithmetic build once from the repository root.

```powershell
python -I tools/typetrees/gen_schema.py 2020.3.49f1
python -I tools/conformance/conformance.py player --unity-2020
python -I tools/conformance/conformance.py build --unity-2020
```

Use `--unity <path-to-Unity.exe>` on the player command if several editors are installed.
The generated project is in `work/conformance-2020/unity-project`. The player and
dn2cpp assembly come from the same C# sources and use the same baked scene.
After a C++ change, rebuild Radical and rerun one case or the whole project.

```powershell
python -I tools/conformance/conformance.py test ramp-descent --unity-2020
python -I tools/conformance/conformance.py test joint-lifetime-forward joint-lifetime-reverse --unity-2020
python -I tools/conformance/conformance.py test --unity-2020
```

The [ramp probe](../tests/conformance/2020/probes/ramp.md) compares a descent, a
flat control and the same descent with obstacle avoidance off. The traces start
one update after the destination request. Each tick is 1/120 second. Compare the
first differing tick for each vector and its largest Euclidean error to separate
a steering change from small differences in measured velocity. Raw traces are
under `work/conformance-2020/runs/<case>/out.txt`.

The [edge projection probe](../tests/conformance/2020/probes/edge-projection.md)
compares the exact float bits returned by `NavMesh.SamplePosition` at the inside
corner of each lane, independently of agent steering.

The [joint lifetime probe](../tests/conformance/2020/probes/joint-lifetime.md)
compares the first correction of a five-body fork after another group of joints
was disabled, destroyed or reactivated. Forward and reverse sibling release
provide controls for the effect of order on that correction. The
[stack probe](../tests/conformance/2020/probes/release-stack.md) checks the same
destruction order through the resulting contacts between boxes.

The [wall approach probe](../tests/conformance/2020/probes/wall-onset.md)
compares the first small correction and the first substantial change in desired
velocity. Two runs cover 36 approaches across three grades and two frame rates.
A third repeats the 60 Hz run with a stationary obstacle carved behind one walker.

The comparisons are strict. A nonzero exit keeps differences visible.
`check --unity-2020` only checks the manifest.
The checked-in Unity recordings are sufficient for routine comparisons. Run
`goldens --unity-2020` only to record a deliberate probe change with the matching
Unity player. Never replace a Unity recording with Radical output.

## Unity is only the oracle

Unity's editor and player are used for two things only: building the probes' player and recording the goldens. Radical
never needs Unity to run. `build` and `test` need the player that `player` built, plus Radical. Only the probes' C#
sources and the goldens (small text files of our own probes' output) are checked in. The player itself stays in
`work/`, because it holds Unity's engine modules and class libraries.

The scenes and every asset the probes use (animation clips, AnimatorControllers, timelines) are made in code by
`tests/conformance/unity/Assets/Conformance/Editor/ConformanceBuild.cs` and the probes' own setups next to it. No
Unity-serialized data is checked in.

The editor is Unity 6000.3.23f1 (Windows x64, Mono, .NET Framework API level, Gamma, Unity's audio off). `player` runs
it as `-batchmode -nographics -quit` at below-normal priority. `goldens` runs the player as `-batchmode -nographics`:
no window, no GPU, and no sound, since the project disables Unity's audio and the runner mutes the listener. A run
marked `graphics` needs cameras that render (renderer visibility), so its player gets a GPU and a 320x180 window on a
Windows desktop of its own that nobody sees (`tools/conformance/hidden_launch.py`), still silent.

## How a run works

Each run has a file of its own, `tests/conformance/cases/<id>.json`, and is a probe and one of its cases at a frame
rate, against one of Radical's builds. `conformance.py` reads the folder in id order. A file holds these fields:

| Field | Meaning |
|---|---|
| (file name) | the run's id; its golden is `goldens/<id>.txt` |
| `probe` | the probe root `Probes/<probe>` in the scene |
| `case` | what the probe does and logs (`Conf.Case`, default `default`). A probe splits into cases so that a known difference in one part doesn't hide regressions in the rest |
| `fps` | game time per frame: Unity's `Time.captureFramerate`, Radical's `RADICAL_FIXED_DT=<fps>` |
| `ulps` | float values (`f:`) may differ by up to this many units in the last place. Use it for values evaluated from curves, never for times or counts |
| `build` | `default` (dn2cpp's default float semantics), or `mono` (`--dn2cpp-float-semantics mono`) |
| `golden` | use another run's golden (the same probe against another build) |
| `graphics` | Unity's player renders for this run (`goldens` only; Radical always renders) |
| `opt_in` | Only compare this run when named explicitly. The `physics3d_conformance` CTest selects `physics3d-material`, `physics3d-rotation-lock`, `physics3d-trigger`, `physics3d-sphere`, `physics3d-collision`, `physics3d-controller`, `physics3d-mesh`, `physics3d-ccd`, `physics3d-defaults`, `physics3d-auto-sync`, `physics3d-interpolation`, `physics3d-interpolation-layer`, `physics3d-joint-chain`, `physics3d-joint-switch`, `physics3d-joint-switch-filters`, `physics3d-joint-axis`, `physics3d-joint-scene-order`, `physics3d-joint-scene-order-reverse`, `physics3d-detection`, `physics3d-removal`, `physics3d-removal-gaps`, `physics3d-ignore-collision`, `physics3d-primitives`, `physics3d-explosion`, `physics3d-capsule-cast` and `physics3d-collider-material` in builds with `RADICAL_PHYSICS3D=ON`. The `navmesh_conformance` CTest selects `navmesh-steering`, `navmesh-pause`, `navmesh-arrival`, `navmesh-boundary`, `navmesh-boundary-refresh`, `navmesh-boundary-refresh-small`, `navmesh-boundary-refresh-large`, `navmesh-carving`, `navmesh-triangulation` and `navmesh-raycast` with `RADICAL_NAVMESH=ON`. |
| `xfail` | why Radical is known to differ. The run must then differ, and a match fails the test until the mark is removed |

For example, `cases/float-ieee32.json`:

```json
{
  "probe": "float",
  "fps": 50,
  "golden": "float",
  "xfail": "dn2cpp's default float semantics are IEEE float32 (the Vita's); ..."
}
```

The runner (`Runner.cs`, with `Conf.cs`) reads `-conf-probe`, `-conf-case`, `-conf-out` and, in Unity only,
`-conf-fps` from the command line. `radical.exe` passes everything after `--` to the game. The runner activates the
probe's root, and the probe's lines go to the output file. Once the probe calls `Finish()`, lines from later frames are
dropped, so the output doesn't depend on which script runs last in the final frame. On the next frame the runner
writes `END` and quits. Errors and exceptions the engine logs become `LOG` lines, so they are compared too.

Values are written exactly: `f:<8 hex digits>` is a float's bits, `d:<16 hex digits>` a double's, and `p:<n>` is a
physics position in 1e-4 units (Box2D builds can differ in the last bits of a solved position). When a run differs,
`test` prints the differing lines with these decoded.

## The probes

With `RADICAL_NAVMESH=ON`, the `navmesh_conformance` CTest also runs `navmesh-boundary`. It checks that
a lone agent slows before a turn facing a wall and regains speed on the final leg. The same probe checks
a clear route and a turn with avoidance disabled. The three [boundary refresh
cases](../tests/conformance/probes/navmesh-boundary-refresh.md) compare the first slowdown after a
polygon crossing at three agent radii. On level, uncarved approaches an agent samples the eight nearest
wall segments again after moving a quarter of the search radius or crossing a polygon boundary.
Slopes and carved surfaces still select segments by midpoint each step. The cache has not reproduced
the existing uninterrupted and resumed movement references on those surfaces.

Each probe declares itself with `[ConformanceProbe("<name>")]` on its class
(`tests/conformance/unity/Assets/Conformance/Probes/<Name>Probe.cs`), and is described in
`tests/conformance/probes/<name>.md`: what it checks and what each of its cases does. `conformance.py docs` prints the
table of every probe with its runs, and the known differences: each `xfail` run with its reason, as its case file gives
it. The table isn't checked in. A generated block here would change in every probe PR, and two probe PRs would then
conflict over it again; the per-probe files never do, and `conformance.py check` keeps them in step with the cases.

Every probe must exit successfully and finish its output with `END`. A crash, timeout, incomplete output or logged
exception fails the run even for a known difference.

A known difference (`xfail`) stays until its fix lands; the fix removes the mark (the run reports `XPASS` until it
does). `float-ieee32` is the exception: Radical's default float semantics are IEEE float32 on purpose (the Vita's), and
the `mono` build, which matches Unity, is checked by `float`.

## Adding a probe

A probe touches only files of its own, so probe PRs don't conflict with each other:

1. Write `tests/conformance/unity/Assets/Conformance/Probes/<Name>Probe.cs`: a `Probe` subclass marked
   `[ConformanceProbe("<name>")]`, which logs with `Conf.Begin/Add/End` (or `Conf.Line`) and calls `Finish()` when
   done. It must finish before `Frames` + 10 frames have run. Log exact values (`Conf.F`, `Conf.D`), never formatted
   floats. Put every MonoBehaviour that the scene holds in a file of its own name. Unity drops a scene's reference to
   one that isn't, and its player then refuses the scene as corrupted (`player` checks the editor log for this).
2. The build gives every `[ConformanceProbe]` class a root of its own, `Probes/<name>`, with the probe on it. If the
   probe needs more (children, assets made in code, its fields set), add
   `tests/conformance/unity/Assets/Conformance/Editor/Probes/<Name>Setup.cs` with a `[ProbeSetup] static void
   Setup(<Name>Probe probe)` method; `ConformanceBuild`'s public helpers (`Child`, `Clip`, `Save`, `NewController`,
   `Actor`, ...) make the usual pieces. A scene of the probe's own is a `[ConformanceScene] static string Make()`
   method that saves the scene and returns its path; the probe loads it by name. A step after the main scene is saved
   is a `[MainSceneSaved] static void After(Scene scene, string path)` method. `ConformanceBuildAttributes.cs` has all
   three.
3. Describe it in `tests/conformance/probes/<name>.md`, and add one file per run, `tests/conformance/cases/<id>.json`.
4. `conformance.py player`, then `conformance.py goldens <id>`, then `conformance.py build` and `conformance.py test
   <id>`. Check the golden looks like what the probe meant to measure before trusting it. `conformance.py check` checks
   that the probe, its doc, its cases and its goldens agree.
5. Commit the probe, its setup, its doc, its case files and its goldens. If Radical doesn't match yet and the fix is out
   of scope, give the run an `xfail` with the reason.

Keep a probe to one behaviour, and keep it game-independent. A probe for a bug found in a game should reproduce the
bug's Unity rule, not the game's case.

## Regenerating goldens

Any change to `tests/conformance/unity` changes the player. `player` stamps the player with a digest of those sources,
and `test` refuses a player built from other sources. After such a change, rebuild the player, rerun `goldens`, and
look at what changed: `goldens` prints `(CHANGED)` per run. A golden that changes without its probe changing means the
Unity side isn't deterministic, so fix the probe.

The player is looked for in `--player`, `RADICAL_CONFORMANCE_PLAYER`, this checkout's `work/conformance/player`,
then the main checkout's, so worktrees share one player. The Radical builds (`work/conformance/radical-<variant>`)
are per checkout, because they depend on its dn2cpp. `test` checks only that a build is of the current player. Rerun
`build` after changing dn2cpp or `tools/recovered`.

## ctest

`unity_conformance` (label `conformance`) runs `conformance.py test` with the build's `radical.exe`. It is skipped
(77) when the player or the Radical builds aren't there: CI and checkouts without Unity skip it. It isn't part of
`ctest -L contract`. `conformance_cases` runs `conformance.py check`, which needs nothing built, so it runs everywhere.
