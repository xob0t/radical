# Working in this repo

Radical is an open Unity-compatible runtime for the PS Vita and PC. It loads a game's shipped Unity data and runs the game's own code. Start with `docs/plan.md`.

## On the user's PC

The user works on this PC while agents run.
- Run Radical with `RADICAL_WINDOW=hidden RADICAL_AUDIO=null` and always pass `--frames N`. Without `--frames`, the game runs until it quits, and a hidden window can't be closed.
- To get screenshots, use `RADICAL_RENDER_SHOT=<frames>`, which reads back the back buffer. To get the audio, use `RADICAL_AUDIO=wav:<absolute path under work/>` (see `runtime/audio/audio.h`).
- Use headless tools only. Never open a window that takes focus. If a step really needs a GUI, ask first.
- Never run a game's shipped Steam binary (for T2D: `radical.exe --game <T2D>` without `--game-assembly`). Its Steam check relaunches the Steam client through `steam://run/<appid>`. Use the port's own build, where Steam is stubbed: T2D's recovered build (`--game-assembly <t2d>/work/recovered-build/x64/GameAssembly.dll --il2cpp-data <t2d>/work/recovered-build/x64/Data/il2cpp_data`) or Rubinite's dn2cpp `GameAssembly.dll`. That includes "fresh main" baselines.

## Where code goes

- Radical is the generic engine. Each game's knowledge goes in that game's port repo: repair rules, gates, platform passes, library replacements, asset layouts, input scripts and packaging. T2D's port is `xob0t/t2d-radical`; its tools find this checkout as `tools/port_locate.py` describes.
- When a game needs something new from the engine, add a generic hook here and the game's side in its port. That makes two PRs, and each one names the other.
- The build pipeline (`tools/recovered`, supporting both recovered-IL and direct-Mono packs) takes everything game-specific from the port's game pack (`docs/game-pack.md`).
- Steam and other store APIs: Radical is store-agnostic; Steam and other store APIs are each port's work (its platform pass stubs them so games run without the store on every target).

## Architecture & Scope Discipline

- **Static icall audit first on every new port:** Before playtesting or deep debugging on a new port, statically audit every Unity icall referenced by the game's compiled managed assemblies (for example with `python -I tools/audit_icalls.py --cpp-dir <port>/work/recovered-build/<arch>-dn2cpp/cpp`, adding `--no-physics3d --no-navmesh` for 2D ports) against Radical's implemented bindings — including `#ifdef __vita__` / `#ifndef __vita__` guards in `runtime/bindings/`. Trace every stubbed or missing icall back to its game callers, triage gameplay-critical vs benign/dead calls, and implement gameplay-, physics-, animation-, rendering-, and audio-critical icalls up front instead of waiting to discover them at runtime in `icall-report.txt`.
- **Port-level replacement first:** Before reimplementing third-party middleware or heavy legacy libraries in Radical (FMOD Studio, `BinaryFormatter`, `Newtonsoft.Json`, store APIs, `VideoPlayer`, Post-Processing), replace or stub them at the game-port level first (using `rubinite-radical/recovered/compat/` as the model).
- **Frozen subsystems (bug-fix only until multi-game 2D gameplay is solid):** `runtime/dn2cpp/dn2cpp_nrbf.cpp` (`BinaryFormatter`), `Radical.QuadBatch`, T2D's `LoadImage` texture-pack engine, `tools/web-builder/`, `runtime/core/trophy_vita.cpp`, and LiveArea tooling. Do not expand these or add new pipeline hardening layers without a concrete failure.
- **Strict bar on `Radical.*` custom icalls:** Prefer standard Unity APIs. Any new `Radical.*` hook must justify why standard Unity APIs or a port-level replacement cannot solve it (ideally needed by 2+ games).
- **Zero game-specific leaks in `radical`:** No game class names, paths, save allowlists, shader names, or hardcoded color-space assumptions inside `runtime/` or `hosts/`.
- **Real-console testing discipline:** Never run exhaustive shader-compilation sweeps on a real console; run bulk shader compilation on PC / Vita3K and reserve the console for real game frame-time, memory, and audio checks. Agent runs use screen-off mode (`run.py --screen off`, the default; [docs/vita-console.md](docs/vita-console.md), "The screen"): the game shows black and the display goes off after each run, so the OLED panels aren't lit for hours; `--screen on` only to watch a run.
- **Fix the cause, not the instance (and sweep siblings automatically):** find a bug's root cause and fix the whole class of bug, usually generically in the engine or in a generic port mechanism, and check how widespread it is (other clips, scenes, games). Whenever a bug traces to a bringup shortcut or local optimization (a placeholder/simplified replacement shader, a missed exclusion-list entry, a missing icall, a suppress-without-restore or short-circuit bug, or an unbatched prefab class), automatically audit the entire sibling category across all scenes, shaders, compat files, or icalls and report (or fix) what else is affected — do not wait for the user to ask what else is missing. Patch a single instance only when the systemic fix would do more harm than good (gameplay risk, Unity divergence, performance) or would be far too complicated for what it buys, and say why in the PR.
- **Single Vita AOT backend:** `dn2cpp` is the Vita's only AOT backend (`build.py --arch armv7` refuses `--backend il2cpp`). On PC, the `GameAssembly.dll` loader runs both a game's shipped Windows IL2CPP binary (the reference) and `dn2cpp`'s PC x64 builds.

## Content

- The repo holds our code only. Game data, dumps, shader blobs, recovered code, and anything from Unity's or Sony's installers (libil2cpp included) stay out. Run output goes under `work/`, which is gitignored.
- Generated type-tree schemas go in `work/typetrees/`.
- The game folder and the `*-vita` repos are read-only. You can copy MIT code from the ports with credit.

## How changes land

- The repo is the public `xob0t/radical`, and its default branch is `main`.
- Work in your own git worktree, on a branch named `<area>/<short-topic>` (for example `input/keyboard-gamepad`).
- When the work is verified, push the branch and open a PR against `main` with `gh pr create`. The description says what changed, how you verified it (commands and results), and what's left. The orchestrator reviews and merges.
- If a PR changes what is drawn and you already have before/after screenshots from verifying it, attach them to the PR with `gh pr create --attach <file>` or `gh pr edit <n> --attach <file>` (alt text after `#`, e.g. `--attach "after.png#TitleMenu after"`). Never commit screenshots to the branch. Don't take screenshots only for the PR.
- Choose PR checks by risk ([docs/gate.md](docs/gate.md#pr-policy)). Docs/comments need no gameplay gate, tooling needs its tests, pure mechanical moves need a build and relevant unit tests. Use `python -I tools/gate/gate.py --tier smoke --base <merge-base>` while iterating. Before opening a PR use `fast` for local behaviour fixes, `fast --also-routes <names>` for physics, animation, timing, scripting order or rendering, and `full` for fundamental runtime, GC, AOT or broad high-risk changes. Pick the higher tier when in doubt. Include the checks, route rationale and any gate table in the PR. Use the gate instead of hand-running routes.
- Integration owner runs [full batches](docs/gate.md#integration-batches) hourly on changed main. Before merging, check `python -I tools/gate/batch.py --status` on the integration PC. Pause unrelated merges on a blocked batch, review differences, and use `--retry` after a fix. Without an active integration runner keep full gates for behaviour-changing PRs.
- When you fix a behaviour difference from Unity, add a probe to the Unity conformance suite ([docs/conformance.md](docs/conformance.md), ctest `unity_conformance`) so it stays fixed. To find where two runs part, use `RADICAL_STATE_HASH=1` and `tools/state_diff.py` ([docs/run-harness.md](docs/run-harness.md)).
- Keep each PR to one topic. If your work depends on another open PR, branch from it and say so in the description.

## Shared hardware

The consoles and the Vita build/Vita3K host may be shared with other sessions. Which console addresses the tools may drive, the lock file each one is bound to, and the Vita host come from the local config, outside the repo ([docs/local-config.md](docs/local-config.md)). Notes that belong to one PC go in `AGENTS.local.md` (gitignored) in the main checkout: the parent of `git rev-parse --path-format=absolute --git-common-dir`, which a worktree shares. Read it before touching consoles, the Vita host or locks; `CLAUDE.md` includes it only when it is in the checkout you work in. Release every lock when you're done.
- Take a console's lock through Radical's own `python -I tools/vita-console/lock.py`, started with `device.wrapper_env(host)` so it takes that console's own lock file ([docs/vita-console.md](docs/vita-console.md)). Never drive one console while holding another's lock.
- Give every console helper an explicit host. Don't give it a default address, and don't write addresses, host names or local paths into tracked files.
- Never clear or overwrite a player's real saves on a console; run.py sandboxes and backs them up.

While a `vpk` stage is building on the Vita host, leave Radical's sources alone. An edit makes the build fail with "radical_sources changed".

## Build and run

- Toolchain: MinGW-w64 GCC 15.2, CMake and Ninja. Build with `cmake -G Ninja -B build && cmake --build build`. ccache and the fetch cache are shared by every checkout, so a fresh worktree builds in a minute or two when another checkout built similar code; each build appends a line to the build-time log ([docs/build.md](docs/build.md)).
- Schemas: `python -I tools/typetrees/gen_schema.py 6000.0.60f1 6000.0.51f1`. In a worktree, regenerate them or pass `--schemas <main checkout>/work/typetrees`.
- For a Windows dn2cpp port, run `RADICAL_WINDOW=hidden RADICAL_AUDIO=null build/radical.exe --game "<game folder>" --game-assembly "<port>/work/recovered-build/x64-dn2cpp/GameAssembly.dll" --frames N`. For a recovered Windows IL2CPP port, use the matching `--game-assembly` and `--il2cpp-data` pair described above. With `--work <dir>`, also pass `--schemas`.
- Relative paths in `--game`, `--work`, `--schemas`, `RADICAL_INPUT_SCRIPT`, `RADICAL_RENDER_PROBE_DIR`, `RADICAL_AUDIO=wav:`, `RADICAL_TEST_CALLS`, `RADICAL_TEST_CALLS_ALLOW=@` and `RADICAL_ICALL_TRACE` resolve against the launch directory. See [run-harness.md](docs/run-harness.md) for paths relative to `<work>/run`.
- Output: the icall report is at `work/run/icall-report.txt` and the log at `work/run/radical.log`. Per-frame stats go to `frames.tsv`; `tools/frames.py` summarizes them.
