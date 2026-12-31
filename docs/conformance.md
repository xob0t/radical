# Unity conformance suite

Game-independent probes run once in Unity to record checked-in **goldens** (`tests/conformance/goldens/`), then run in Radical and compare line by line. Unity is used only as the oracle to build the player and record goldens; Radical runs without Unity.

## Run the engine gate on Windows

```sh
python -I tools/test.py                  # all native tests and both Unity suites
python -I tools/test.py physics2d-exit   # all cases of one probe
python -I tools/test.py animator-play    # one case (exact IDs take precedence)
```

The command builds incrementally in `build-test/` with Physics3D and NavMesh enabled. A focused run builds only the host and runs the requested cases. The full run includes opt-in cases and fails if a required fixture is unavailable. The runner compares each execution with Unity's recordings. It never writes goldens.

For the first run, use the [PC build tools](build.md) and [pinned dn2cpp setup](aot-runtime.md#setup-and-updating-the-dn2cpp-pin). Supply the two players described below or install Unity 6000.3.23f1 and 2020.3.49f1 so the command can build missing players in batch mode. It generates missing schemas and builds the required GameAssembly variants. Run once in the main checkout to share its prepared players, schemas and matching assemblies across worktrees. Run output stays local to each worktree.

The gate launches up to eight hidden processes at a time. Each case starts with fresh managed globals, clocks and scene state. Logic cases skip D3D11 initialization in the gate. Mark a case `graphics: true` if it needs the renderer. To reproduce a failure, rerun its ID with `tools/test.py` and inspect `work/conformance/runs/<id>/` (or `work/conformance-2020/runs/<id>/`). For frame statistics and icall reports, the lower-level `conformance.py test` command without `--strict` keeps the normal graphics backend and inherited debug settings.

## Fixture commands

```sh
python -I tools/conformance/conformance.py player     # Unity editor builds probes player (needs Unity)
python -I tools/conformance/conformance.py goldens    # Unity player records goldens (needs Unity)
python -I tools/conformance/conformance.py build      # direct-Mono + dn2cpp builds player GameAssembly
python -I tools/conformance/conformance.py test       # radical.exe runs probes vs goldens (ctest unity_conformance)
python -I tools/conformance/conformance.py check      # verifies cases, probe docs, and goldens match (ctest conformance_cases)
python -I tools/conformance/conformance.py docs       # prints probe table and known xfail differences
```

## Unity 2020 PC comparison (`--unity-2020`)

A separate Unity 2020.3.49f1 suite tests Detour NavMesh (`-DRADICAL_NAVMESH=ON`) and PhysX Physics3D (`-DRADICAL_PHYSICS3D=ON`) one tick at a time (`work/conformance-2020/`):

```powershell
python -I tools/typetrees/gen_schema.py 2020.3.49f1
python -I tools/conformance/conformance.py player --unity-2020 [--unity <Unity.exe>]
python -I tools/conformance/conformance.py build --unity-2020
python -I tools/conformance/conformance.py test [case ...] --unity-2020
```

Comparisons are strict (nonzero exit on diff; raw traces in `work/conformance-2020/runs/<case>/out.txt`). Run `goldens --unity-2020` only with a matching Unity 2020.3.49f1 player after deliberate probe changes; never replace Unity goldens with Radical output.

## Case format (`tests/conformance/cases/<id>.json`)

| Field | Meaning |
|---|---|
| `probe` | Probe root `Probes/<probe>` in the scene |
| `case` | Sub-case passed via `Conf.Case` (default `default`) |
| `fps` | Fixed frame rate (`Time.captureFramerate` / `RADICAL_FIXED_DT`) |
| `ulps` | Allowed ULP tolerance on `f:` float bits (curves only, never times/counts) |
| `pose` | Compare joint records by local/world distance (1e-5) and quaternion angle (0.0002 degrees). Joint identity and sample index remain exact. Other records use the normal comparison. |
| `build` | `default` (`ieee32`) or `mono` (`--dn2cpp-float-semantics mono`) |
| `golden` | Alternate golden ID (e.g. comparing another build against the same golden) |
| `graphics` | Runs Unity player with a GPU on a hidden Windows desktop (`tools/conformance/hidden_launch.py`) |
| `opt_in` | Run only when named explicitly (used by `physics3d_conformance` with `RADICAL_PHYSICS3D=ON` and `navmesh_conformance` with `RADICAL_NAVMESH=ON`) |
| `xfail` | Known difference reason; run must differ until fixed and mark removed (`XPASS` fails) |

Probes log exact bits (`f:<8 hex>`, `d:<16 hex>`, `p:<1e-4 int>`) via `Conf.Begin`/`Add`/`End`, call `Finish()`, and must exit cleanly ending with `END`. Logged errors/exceptions appear as `LOG` lines and fail even `xfail` runs.

## Adding a probe

1. Add `tests/conformance/unity/Assets/Conformance/Probes/<Name>Probe.cs` (`[ConformanceProbe("<name>")]` subclass of `Probe`; one MonoBehaviour per file matching its class name).
2. If setup/assets/extra scenes are needed, add `tests/conformance/unity/Assets/Conformance/Editor/Probes/<Name>Setup.cs` using `[ProbeSetup]`, `[ConformanceScene]`, or `[MainSceneSaved]` (`ConformanceBuildAttributes.cs`). No Unity-serialized assets are checked in.
3. Add `tests/conformance/probes/<name>.md` and `tests/conformance/cases/<id>.json`.
4. Run `conformance.py player`, `goldens <id>`, `build`, `test <id>`, and `check`.
5. Commit probe, setup, doc, cases, and goldens (with `xfail` if the fix is out of scope).

## Regenerating goldens & CTest

- Any edit under `tests/conformance/unity` changes the player source digest (`test` refuses mismatched players): rebuild `player`, rerun `goldens` (inspect `(CHANGED)` lines for determinism), and rerun `build` after `dn2cpp`/`tools/recovered` changes.
- Player lookup: `--player` if given, else `RADICAL_CONFORMANCE_PLAYER` (`RADICAL_CONFORMANCE_2020_PLAYER` with `--unity-2020`) if set (no fallback when an explicit override is given), else `<checkout>/work/<dir>/player` then `<main>/work/<dir>/player` where `<dir>` is `conformance` (or `conformance-2020` with `--unity-2020`). Only the strict gate reuses matching Radical builds from the main checkout. Explicit builds stay local.
- **CTest:** `conformance_cases` runs `conformance.py check` everywhere. `unity_conformance`, `physics3d_conformance`, and `navmesh_conformance` skip (exit 77) if the player or builds are absent.
