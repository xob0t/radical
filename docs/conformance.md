# Unity conformance suite

Small probes check single Unity behaviours, independent of any game. Each probe is run once in Unity's own player,
which records what Unity does (the **golden**, checked in). Radical runs the same probe on every test run and is
compared with the golden line by line. A difference shows up here before it shows up in a game.

```
python -I tools/conformance/conformance.py player     # Unity's editor builds the probes' player (needs Unity)
python -I tools/conformance/conformance.py goldens    # Unity's player records tests/conformance/goldens (needs Unity)
python -I tools/conformance/conformance.py build      # Radical's direct-Mono pipeline + dn2cpp builds the player's code
python -I tools/conformance/conformance.py test       # radical.exe runs every probe and compares (ctest unity_conformance)
```

## Unity is only the oracle

Unity's editor and player are used for two things only: building the probes' player and recording the goldens. Radical
never needs Unity to run. `build` and `test` need the player that `player` built, plus Radical. Only the probes' C#
sources and the goldens (small text files of our own probes' output) are checked in. The player itself stays in
`work/`, because it holds Unity's engine modules and class libraries.

The scene and every asset the probes use (animation clips, an AnimatorController, timelines) are made in code by
`tests/conformance/unity/Assets/Conformance/Editor/ConformanceBuild.cs`. No Unity-serialized data is checked in.

The editor is Unity 6000.3.23f1 (Windows x64, Mono, .NET Framework API level, Gamma, Unity's audio off). `player` runs
it as `-batchmode -nographics -quit` at below-normal priority. `goldens` runs the player as `-batchmode -nographics`:
no window, no GPU, and no sound, since the project disables Unity's audio and the runner mutes the listener. A run
marked `graphics` needs cameras that render (renderer visibility), so its player gets a GPU and a 320x180 window on a
Windows desktop of its own that nobody sees (`tools/conformance/hidden_launch.py`), still silent.

## How a run works

`tests/conformance/probes.json` lists the runs. Each run is a probe and one of its cases at a frame rate, against one of
Radical's builds:

| Field | Meaning |
|---|---|
| `id` | the run's name; its golden is `goldens/<id>.txt` |
| `probe` | the probe root `Probes/<probe>` in the scene |
| `case` | what the probe does and logs (`Conf.Case`, default `default`). A probe splits into cases so that a known difference in one part doesn't hide regressions in the rest |
| `fps` | game time per frame: Unity's `Time.captureFramerate`, Radical's `RADICAL_FIXED_DT=<fps>` |
| `ulps` | float values (`f:`) may differ by up to this many units in the last place. Use it for values evaluated from curves, never for times or counts |
| `build` | `default` (dn2cpp's default float semantics), or `mono` (`--dn2cpp-float-semantics mono`) |
| `golden` | use another run's golden (the same probe against another build) |
| `graphics` | Unity's player renders for this run (`goldens` only; Radical always renders) |
| `xfail` | why Radical is known to differ. The run must then differ, and a match fails the test until the mark is removed |

The runner (`Runner.cs`, with `Conf.cs`) reads `-conf-probe`, `-conf-case`, `-conf-out` and, in Unity only,
`-conf-fps` from the command line. `radical.exe` passes everything after `--` to the game. The runner activates the
probe's root, and the probe's lines go to the output file. Once the probe calls `Finish()`, lines from later frames are
dropped, so the output doesn't depend on which script runs last in the final frame. On the next frame the runner
writes `END` and quits. Errors and exceptions the engine logs become `LOG` lines, so they are compared too.

Values are written exactly: `f:<8 hex digits>` is a float's bits, `d:<16 hex digits>` a double's, and `p:<n>` is a
physics position in 1e-4 units (Box2D builds can differ in the last bits of a solved position). When a run differs,
`test` prints the differing lines with these decoded.

## The probes

| Probe | What it checks | Runs |
|---|---|---|
| `time` | `deltaTime`, `time`, `fixedTime`, `fixedDeltaTime`, `timeSinceLevelLoad` and the FixedUpdates per frame, through `timeScale` 0 and 0.5 and a `fixedDeltaTime` change (Unity's tick clock, radical#430). `default` logs absolute values from the first frame, plus `frameCount`, `inFixedTimeStep` and a `maximumDeltaTime` below the frame's delta (Unity raises it to `fixedDeltaTime`, and under `captureFramerate` it caps neither `deltaTime` nor the FixedUpdates). `relative` counts frames from the first one whose time is past 0 and logs only what doesn't depend on where the clock started | `time-50`; `time-relative-30/50/60/144` |
| `animator` | `play`: `Play` on the first frame, `Play` at a normalized time, the playing state re-entered (twice, three frames apart), with the animated position, an activation curve, the state, its normalized time, and AnimationEvents at t = 0 and 0.5 (radical#423). `crossfade`: `CrossFadeInFixedTime` to a state without the activation curve | `animator-play`; `animator-crossfade` |
| `timeline` | `manual`: a director played from `Update`, then `Stop` + `Play` (radical#432). `chain`: a `playOnAwake` director with wrap mode None, and one played from its `stopped` event. `chain-odd`: the same with a 59/60 s clip, ending off the frame grid. `chain-activation`: that with an ActivationTrack too (Unity stops it on the update it reaches its end) | `timeline-manual`; `timeline-chain`; `timeline-chain-odd`; `timeline-chain-activation` |
| `physics2d` | Discrete vs Continuous bodies against a thin wall (radical#433), `Collider2D.Overlap` without the caller's own body, `OverlapPoint`, and the steps of trigger enter/stay/exit | `physics2d` |
| `joint` | SpringJoint2D. `collision`: `enableCollision` off keeps joined bodies apart (a trigger on one, a solid on the other) and a joint with no connected body off every collider without a Rigidbody2D; on, both touch. `autoconfig`: a joint added at run time (its defaults: `autoConfigureConnectedAnchor` off), the distance and connected anchor auto configuration computes at each setter and again when the joint is next made (a body moved in between), and when it doesn't (turning `autoConfigureDistance` on). `break`: `breakForce` exceeded with each `JointBreakAction2D`, `OnJointBreak2D` and the joint after it. `spring`: bodies on springs, centred, off-centre (the anchor's leverage) and with a mass change | `joint-collision`, `joint-autoconfig`, `joint-break`, `joint-spring` |
| `find` | `GameObject.Find`: a name, a path, a rooted path (from a scene root), inactive objects and parents, and which of several same-named objects it returns: Unity's active-object list, in the order objects became active (a subtree activated together in hierarchy order; an object deactivated and activated again after the others; objects made at run time after those already active; siblings activated together keep that order when reordered later), with renames and `Destroy` | `find` |
| `anim-event-coroutine` | An AnimationEvent naming a method that returns `IEnumerator` runs as a coroutine (its body goes on after the first yield), and `StartCoroutine(string)` on such a method; frames are counted from each call's own | `anim-event-coroutine` |
| `typename` | `Type.GetType` on engine type names that name the pre-2017 `UnityEngine` facade (`"UnityEngine.GameObject, UnityEngine"`, as UnityEvent argument types in data saved by Unity 5.x), a module name, and a type that doesn't exist | `typename` |
| `merge` | `SceneManager.MergeScenes`: a scene loaded additively, a self-merge (`ArgumentException`), then the active scene merged into it as a loading scene into a level: scene count, active scene, roots, `sceneUnloaded`, and a coroutine in the merged scene that keeps running | `merge` |
| `components` | Engine components Radical doesn't model (`AudioLowPassFilter` enabled and `AudioHighPassFilter` disabled in the data): `GetComponent<T>()` finds each, `enabled` and `isActiveAndEnabled` read the data, a write reads back; the same on an `Instantiate` copy, which keeps each filter's state | `components` |
| `float` | Mono's double float32 intermediates (radical#444): comparisons, stores, conversions such as `(int)(0.01f * 100f)` | `float` (`mono` build); `float-ieee32` (default build, xfail) |
| `coroutine` | `StartCoroutine` returns null for a coroutine that is over after its first step (it never yielded), and the `if (c == null) c = StartCoroutine(...)` restart that relies on it | `coroutine` |
| `message-coroutine` | Messages returning IEnumerator run as coroutines, the first step inside the call: `start` an `IEnumerator Start()`, `send` a `SendMessage` and a `BroadcastMessage` receiver, `order` both at once (the order the two resume in) | `message-coroutine-start`, `message-coroutine-send`; `message-coroutine-order` (xfail) |
| `uivertex` | `CanvasRenderer.SplitUIVertexStreams` and `CreateUIVertexStream`, which uGUI's mesh effects (Shadow, Outline) go through: output lists replaced (not appended to), one index per vertex, one vertex per index | `uivertex` |
| `visibility` | `Renderer.isVisible` and `OnBecameVisible`/`OnBecameInvisible`, with each line's frame and phase (Awake, Start, FixedUpdate, Update, LateUpdate, a camera's onPreCull, onPreRender or onPostRender, end of frame). `default`: one camera; in and out of view from the start, moved out (in Update and in LateUpdate) and back, a renderer disabled and enabled, one starting disabled, a GameObject deactivated and activated, one made in Update. `destroy`: a visible renderer's GameObject destroyed, and a renderer destroyed alone. `cameras`: two cameras and culling masks, a camera disabled, a mask cleared, a RenderTexture camera. `coroutine`: the messages returning IEnumerator. `mutate`: one handler tints its renderer and disables another that entered in the same cull. `render`: a disabled camera drawn with `Camera.Render` from Update. `reenable`: a renderer disabled and enabled between two cameras. `animation`: an AnimationClip's `m_Enabled`. `reader`: `isVisible` with no handler anywhere. `willrender`: `OnWillRenderObject` per camera | `visibility`, `visibility-cameras`, `visibility-coroutine`, `visibility-mutate`, `visibility-render`, `visibility-reenable`, `visibility-animation`, `visibility-reader`; `visibility-destroy`, `visibility-willrender` (xfail) |
| `coroutine-name` | `StartCoroutine(string)` and `StartCoroutine(string, object)` on private iterator methods (an `int` argument), then `StopCoroutine(string)` | `coroutine-name` |
| `start-order` | The order of Awake, OnEnable, Start and Update among scripts of equal execution order (roots, parents and children, siblings, several scripts on one GameObject, prefab instances): `initial` the first scene's own objects, `load` a `LoadScene`, `additive` an additive load, `async` an additive `LoadSceneAsync`, `activate` two inactive scene trees activated from Update, `instantiate` a prefab instantiated twice, `clone-activate` an inactive clone activated, `reenable` two scripts disabled and enabled during Update (where they go in the Update list), `reenable-unstarted` scripts disabled (and some enabled again) before their first Start, `activate-fixed` a tree activated from FixedUpdate, `director-play` a director played from Update whose activation track turns an object on. Each script logs a key that doesn't change between player builds (`f<n>`: its rank in its scene file; `h<n>`: its place in a clone's hierarchy), since the editor gives new objects random file IDs. Unity's rules: a scene load wakes, starts and updates its scripts in file order; an activation wakes them by instance ID, highest first (scene-loaded objects in reverse file order, clones depth first as made); Start runs in the order the scripts were first enabled (one disabled and enabled again before its Start keeps its place; one still disabled at the pass doesn't start), in the first of Unity's delayed-call passes (frame start, after each FixedUpdate step's physics, after Update); the per-frame lists keep the order scripts were enabled in, and one enabled again during a pass waits for the next pass and goes to the end; `PlayableDirector.Play()` applies nothing itself: the graph is first evaluated in the DirectorUpdate pass | `start-order-initial`, `-load`, `-additive`, `-activate`, `-instantiate`, `-clone-activate`, `-reenable`, `-reenable-unstarted`, `-activate-fixed` (25 fps: two FixedUpdate steps a frame), `-async`, `-director-play` |
| `random` | `UnityEngine.Random` after `InitState` for several seeds. `default`: `value`, `Range` (int and float), `onUnitSphere`, edge ranges, and a saved and restored `state`. `shapes`: `insideUnitCircle`, `insideUnitSphere`, `rotation` | `random`; `random-shapes` |

### Known differences (xfail)

What the suite found on its first run, each left for its own fix:

- **Coroutine order:** coroutines waiting on `yield return null` resume in the order they last yielded in Unity, so
  one that yielded during `Update` resumes before one that yielded in the previous frame's coroutine pass. Radical
  resumes them in the order they were started.
- **Destroy timing:** `Destroy` from `Update` takes effect after the Update pass, before `LateUpdate`, in Unity (a
  destroyed script's `enabled` already reads false then); in Radical after `LateUpdate`. Seen in `visibility-destroy`
  through the `OnBecameInvisible` a destroyed visible renderer gets.
- **OnWillRenderObject:** not sent yet. Unity calls it on the renderer's scripts for each camera that draws it, before
  the draw.
- **Float semantics:** expected. dn2cpp's default is IEEE float32, which the Vita uses. `--dn2cpp-float-semantics
  mono` matches Unity.

`timeline-manual` allows 16 ULPs: after `Stop` + `Play`, Radical's positions are up to about 7 ULPs off Unity's
(1e-7 units), though the director times match exactly.

## Adding a probe

1. Write `tests/conformance/unity/Assets/Conformance/Probes/<Name>Probe.cs`: a `Probe` subclass that logs with
   `Conf.Begin/Add/End` (or `Conf.Line`) and calls `Finish()` when done. It must finish before `Frames` + 10 frames
   have run. Log exact values (`Conf.F`, `Conf.D`), never formatted floats. Put every MonoBehaviour that the scene
   holds in a file of its own name. Unity drops a scene's reference to one that isn't, and its player then refuses
   the scene as corrupted (`player` checks the editor log for this).
2. In `ConformanceBuild.MakeScene`, add its root, `ProbeRoot(probes, "<name>")`, with the probe component. Make any
   assets it needs in code there.
3. Add its runs to `probes.json`.
4. `conformance.py player`, then `conformance.py goldens <id>`, then `conformance.py build` and `conformance.py test
   <id>`. Check the golden looks like what the probe meant to measure before trusting it.
5. Commit the probe, its `probes.json` entry and the golden. If Radical doesn't match yet and the fix is out of scope,
   mark the run `xfail` with the reason.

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
`ctest -L contract`.
