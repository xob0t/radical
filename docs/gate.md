# The engine gate

Run the Windows engine tests from the repository root with the [conformance fixtures](conformance.md) in place.

```sh
python -I tools/test.py                  # incremental build, native tests and Unity conformance
python -I tools/test.py physics2d-exit   # focus on one probe during development
```

The tests use synthetic inputs and checked-in Unity reference results. A game install, port checkout and second engine build are unnecessary.

The PC gate covers native tests, host and CLI checks, and Unity conformance. When changing the compiler or bridge, also run `ctest --test-dir build-test -L contract --output-on-failure` for the separate dn2cpp compilation tests and check for skipped prerequisites. Platform-specific checks such as `physics3d_vita_neon` and tooling tests remain separate.

## PR policy

- For **engine changes**, run `python -I tools/test.py` before opening the PR. Add a regression test for bug fixes. Include test results, prerequisites and any coverage gaps in the PR.
- For **tooling and build scripts**, run the affected tests (for example, `python -I -m unittest discover -s tools/tests`) and exercise the changed commands. Also run the engine suite if the change affects runtime behaviour.
- For **documentation and comments**, check the changed instructions and links.

## Engine fixes from ports

Open shared fixes against [xob0t/radical](https://github.com/xob0t/radical) on `main`. Keep game-specific changes in the port and cross-link related PRs. Give reviewers a way to reproduce the bug without owning the game.

Reduce the first difference to a small test with synthetic inputs. For a Unity behavior difference, add a [conformance probe](conformance.md#adding-a-probe) with a Unity-recorded golden. For a device-only issue, a small hardware probe with expected readings may be the clearest demonstration.

Include the command to run the test, any prerequisites, and what failed before the fix and passed afterward. Report the [relevant gate results](#pr-policy) and any coverage gaps. The port's gameplay observations can help explain the impact.

## Optional port compatibility checks

Use these for port releases or to investigate a specific game's behaviour. Port results and batch status never block engine merges. A difference from an older engine build can be an intentional correction toward Unity.

`tools/gate/gate.py` compares two engine builds across registered games. It writes `report.md`, `report.json` and run folders under `work/gate/<stamp>/` and exits 0 only when all checks pass.

```sh
python -I tools/gate/gate.py                                     # WORKTREE vs origin/main, fast tier
python -I tools/gate/gate.py --tier smoke --base <merge-base>
python -I tools/gate/gate.py --tier tooling --base <merge-base>  # tool tests + Vita check (no game runs)
python -I tools/gate/gate.py --tier fast --also-routes <names> --base <merge-base>
python -I tools/gate/gate.py --tier full --post <pr>
python -I tools/gate/gate.py --games <g> --routes <r1,r2>
python -I tools/gate/gate.py --replay 3 --tier full              # determinism check (base only)
python -I tools/gate/gate.py --no-base-cache | --verify-base-cache | --list
```

**Verdicts:**
- **PASS:** Both sides exited 0 with complete evidence (every `state.tsv` frame record and requested shot), identical traces, state hashes, screenshots byte-for-byte, exception counts, and death frame.
- **DIFF:** Both sides exited 0 and are complete, but differ (reports first differing frame; intentional moves are explained in the PR).
- **FAIL:** Nonzero exit, timeout, missing log/state records/shots, or missing `expect` trace substring (incomplete evidence FAILs even if both sides lack it; incomplete base runs are never cached).

## Additional port checks without game runs

- **Vita check (`--vita on|off`):** Runs each game's `vita.build` stages through `dn2cpp` ARMv7 transpile (`recover repair link il2cpp`, never `vpk`) in `gate-src`. Runs in `full`, and in `tooling`/`smoke`/`fast` when GameAssembly inputs or the `dn2cpp` pin change (cached under `<cache>/vita/<game>/<key>.json`).
- **Tool tests (`--tool-tests on|off`):** Runs `python -I -m unittest discover` across `tools/tests` and every `tools/**/tests` in `gate-tools` (runs in `tooling` and `full`; cached under `<cache>/tool-tests/<key>.json` keyed by `TOOL_TEST_INPUTS` in `gate.py`). For Windows host startup checks, run `ctest --test-dir build -R "^host_refusal$" --output-on-failure`.

## Integration batches

For optional monitoring, an integration PC can compare registered ports across changes to `main`. Worktrees share the monitoring checkpoint in `work/gate-batch/state.json`.

```sh
git fetch origin main
python -I tools/gate/batch.py --init <last-verified-main-sha>  # once
python -I tools/gate/batch.py                                  # scheduled run
python -I tools/gate/batch.py --status                         # inspect the monitoring checkpoint
```

- Any confirmed DIFF, build error, missing evidence, or instability pauses the compatibility monitor at that checkpoint until reviewed.
- For an intentional DIFF after review: `python -I tools/gate/batch.py --accept <exact-blocked-sha>` (errors/`expect` FAILs cannot be accepted).
- After landing a fix: `python -I tools/gate/batch.py --retry` (pass repeatable `--port-ref <game>=<sha>` if a paired port format bump broke the old engine baseline).

## Builds, caching, and concurrency

- **Sides:** `--candidate` defaults to `WORKTREE` (uncommitted + untracked files snapshotted cleanly); `--base` defaults to `origin/main`.
- **Engine & GameAssembly caches:** Built in shared `gate-src` worktrees under `build.lock` (Windows job object kills child trees on exit), keyed by source trees (`CMakeLists.txt`, `runtime/`, `hosts/`, toolchain, `--build-type`; for GameAssembly also `runtime/dn2cpp`, sync headers, `il2cpp_api.h`, `tools/recovered`, `tools/dn2cpp-radical`, `tools/api.json`, `tools/port_locate.py`, `dn2cpp` pin/patch, port tree, and game install). Entries are leased per live gate and LRU-evicted past `gate.build_cache.max_gb` (default 20 GB). Never manually edit or build inside `gate-src`.
- **Run execution & base cache:** Runs are isolated under private `work/gate/<stamp>/`, strip inherited `RADICAL_*` / `<GAME>_*` env vars, run at idle priority capped by `--jobs` (default 2) and machine-wide `gate.run_slots` (default 2), and include `RADICAL_STATE_HASH=1` and `RADICAL_GPU_COST=1` ([gpu-cost.md](gpu-cost.md)). Complete runs seed `<cache>/runs/<game>/<key>` (evicted after 14 days / 4 GB; self-checked with 10% probability via `gate.base_cache.verify`, retiring any `BASE CACHE MISMATCH` as a determinism failure).
- **Colab (`--colab`):** Runs games with `"colab": true` via external `colab_build.py` on headless Linux (`--no-dxvk`, reduced coverage: traces/death/exit only, no screenshots/state hash/`expect`; pinned by SHA-256 in `report.json`). Linux and Windows play identically because simulated math uses `runtime/core/det_math.h` (verified by ctest `det_math`); rendering/audio may use libm, and PS Vita hardware enables FPSCR FZ/DN (subnormals differ).

## Tiers

| Tier | Scope |
|---|---|
| `tooling` | Tool tests + Vita check (when GameAssembly inputs changed); no game runs. |
| `smoke` | One smoke route per game (fallback: shortest fast route). |
| `fast` | Short gameplay/check routes per registered game. |
| `full` | Tool tests, all Vita checks, and all full-length routes across registered games. |

## Adding a game

Commit `gate.json` at the port root. The gate discovers sibling checkouts named `<game>-radical` beside Radical's main checkout. Set `gate.ports.<game>` for another checkout location. Keep only trusted ports here because the gate runs their build commands and route checks.

The manifest comes from the same commit as the build (HEAD by default). Use `--list` to inspect registered routes or `--games mygame --port-ref mygame=<ref> --list` for a particular revision. Discovery skips ports without manifests. Explicit selection requires a manifest or a private definition. Integration batches stop if a previously checked port disappears.

Local `gate.games.<game>` settings override individual top-level fields. A complete private entry with `routes` serves as a fallback for ports without a manifest. Once the port publishes a manifest, the gate keeps the private install location and checkout settings and uses the port's routes and build commands.

```json
{
  "game_install": {"pack": "recovered/game-pack.json"},
  "runtime": {
    "kind": "dn2cpp",
    "build": ["{python}", "-I", "recovered/build.py", "--arch", "x64", "--backend", "dn2cpp"],
    "game_assembly": "work/recovered-build/x64-dn2cpp"
  },
  "env": {"RADICAL_FIXED_DT": "50"},
  "traces": ["MYGAME_TRACE "],
  "routes": {
    "level1": {"tier": "smoke fast full", "input": "routes/level1.txt", "calls": "routes/level1-calls.txt",
               "frames": 3000, "shots": [600, 3000]}
  }
}
```

- `features` selects optional PC engine components from `physics3d` and `navmesh`. Each distinct set gets its own CMake directory, executable and run cache keys. Reports name the selected features per local game. The default enables neither.
- `game_install.env` names an opt-in environment variable. A local `game_install.path` takes precedence. Use `{install}` in build commands to pass the same directory to the port.
- For dn2cpp builds, list port-generated schemas and any Python route checker and its dependencies in `runtime.keep`. Set `runtime.schemas` to the retained schema directory (`--schemas` overrides it) and the route's `check` to the retained script. The gate invokes the script with `--check <run-work-directory>` after a successful exit. A failed check fails the route and prevents caching.

Other optional keys include `runtime.staged` (`[{"env", "path", "optional"}]`), `runtime.colab_linked`, `runtime.kind: "prebuilt"` (`game_assembly` + `il2cpp_data`), `death` prefix, `colab`, `gpu_cost` (`{"env", "budget_ms"}` or `false`), `vita` (`{"build", "build_env"}`), and per-route `death`, `expect` (required trace substrings), `calls_allow`, `args`, `shot_dirs`. Verify determinism of new routes with `--replay 3`.

## Local config

Optional under `"gate"` in [local-config.md](local-config.md):

```json
"gate": {
  "cache": "<default %LOCALAPPDATA%/radical/gate-cache>",
  "worktrees": "<default beside projects/ or in cache>",
  "run_slots": 2,
  "base_cache": {"max_gb": 4, "max_days": 14, "verify": 0.1},
  "build_cache": {"max_gb": 20},
  "ports": {"<game>": "<port checkout>"},
  "games": {"<private game>": {}}
}
```
