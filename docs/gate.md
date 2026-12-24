# The engine gate

`tools/gate/gate.py` A/Bs an engine change against a base across every registered game (`tools/gate/verdict.py`, tests in `tools/tests/test_gate*.py`), writing `report.md`, `report.json`, and run folders under `work/gate/<stamp>/` and exiting 0 only when all checks pass.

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

## PR policy

Use your branch's merge-base with `origin/main` (`--tier smoke` while iterating). Before opening a PR, choose the highest applicable row:

| Change | Evidence for review |
|---|---|
| Documentation or comments only | Check changed instructions and links. No game runs. |
| Tooling or build scripts | `--tier tooling` (tool tests + Vita check when GameAssembly inputs change) and exercise changed commands. |
| Pure moves, header splits, mechanical refactors | Build affected targets and run relevant unit tests. Explain why behaviour is unchanged. |
| Local behaviour fix | Fast gate + focused regression test (+ Unity conformance probe for Unity behaviour differences). |
| Rendering, timing, physics, animation, script ordering | Fast gate + affected longer routes (`--also-routes`) in the same invocation. |
| Core runtime semantics, GC, AOT, broad/uncertain impact | Full gate before merge. |

Include the gate table, route rationale, and any expected DIFFs in the PR. A reduced Colab result cannot establish rendering parity. Without an active integration batch runner, retain full gates for behaviour changes.

## Checks without game runs

- **Vita check (`--vita on|off`):** Runs each game's `vita.build` stages through `dn2cpp` ARMv7 transpile (`recover repair link il2cpp`, never `vpk`) in `gate-src`. Runs in `full`, and in `tooling`/`smoke`/`fast` when GameAssembly inputs or the `dn2cpp` pin change (cached under `<cache>/vita/<game>/<key>.json`).
- **Tool tests (`--tool-tests on|off`):** Runs `python -I -m unittest discover` across `tools/tests` and every `tools/**/tests` in `gate-tools` (runs in `tooling` and `full`; cached under `<cache>/tool-tests/<key>.json` keyed by `TOOL_TEST_INPUTS` in `gate.py`). For Windows host startup checks, run `ctest --test-dir build -R "^host_refusal$" --output-on-failure`.

## Integration batches

One integration PC runs a full gate hourly when `main` changes, sharing `work/gate-batch/state.json` across worktrees:

```sh
git fetch origin main
python -I tools/gate/batch.py --init <last-verified-main-sha>  # once
python -I tools/gate/batch.py                                  # scheduled run
python -I tools/gate/batch.py --status                         # check before merging PRs
```

- Any confirmed DIFF, build error, missing evidence, or instability blocks the checkpoint and pauses landings (`tools/orch/merge.py` enforces this; use `merge.py land --batch-fix <blocked-sha>` for a single corrective PR).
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

## Adding a game (`tools/gate/games.json` or local `gate.games`)

```json
"mygame": {
  "port": "mygame-radical",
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

Optional keys: `runtime.staged` (`[{"env", "path", "optional"}]`), `runtime.keep`, `runtime.colab_linked`, `runtime.kind: "prebuilt"` (`game_assembly` + `il2cpp_data`), `death` prefix, `colab`, `gpu_cost` (`{"env", "budget_ms"}` or `false`), `vita` (`{"build", "build_env"}`), and per-route `death`, `expect` (required trace substrings), `calls_allow`, `args`, `shot_dirs`. Verify determinism of new routes with `--replay 3`.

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
