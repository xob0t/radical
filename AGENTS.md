# Working in this repo

Radical is an open Unity-compatible runtime for the PS Vita and PC. It loads a game's shipped Unity data and runs the game's own code. Start with `docs/plan.md`.

## On the user's PC

The user works on this PC while agents run.
- Run Radical with `RADICAL_WINDOW=hidden RADICAL_AUDIO=null` and always pass `--frames N`. Without `--frames`, the game runs until it quits, and a hidden window can't be closed.
- To get screenshots, use `RADICAL_RENDER_SHOT=<frames>`, which reads back the back buffer. To get the audio, use `RADICAL_AUDIO=wav:<absolute path under work/>` (see `runtime/audio/audio.h`).
- Use headless tools only. Never open a window that takes focus. If a step really needs a GUI, ask first.
- Never run a game's shipped Steam binary (for T2D: `radical.exe --game <T2D>` without `--game-assembly`). Its Steam check relaunches the Steam client through `steam://run/<appid>`. Use the port's own build, where Steam is stubbed: T2D's recovered build (`--game-assembly <t2d>/work/recovered-build/x64/GameAssembly.dll --il2cpp-data <t2d>/work/recovered-build/x64/Data/il2cpp_data`) or Rubinite's dn2cpp `GameAssembly.dll`. That includes "fresh main" baselines.

## Where code goes

- Radical is the generic engine. Each game's knowledge goes in that game's port repo: repair rules, gates, platform passes, library replacements, asset layouts, input scripts and packaging. T2D's port is `xob0t/t2d-radical`, checked out at `C:\Users\admin\.t3\projects\t2d-radical`.
- When a game needs something new from the engine, add a generic hook here and the game's side in its port. That makes two PRs, and each one names the other.
- The build pipeline (`tools/recovered`, supporting both recovered-IL and direct-Mono packs) takes everything game-specific from the port's game pack (`docs/game-pack.md`).
- Steam and other store APIs: Radical is store-agnostic; Steam and other store APIs are each port's work (its platform pass stubs them so games run without the store on every target).

## Architecture & Scope Discipline

- **Port-level replacement first:** Before reimplementing third-party middleware or heavy legacy libraries in Radical (FMOD Studio, `BinaryFormatter`, `Newtonsoft.Json`, store APIs, `VideoPlayer`, Post-Processing), replace or stub them at the game-port level first (using `rubinite-radical/recovered/compat/` as the model).
- **Frozen subsystems (bug-fix only until multi-game 2D gameplay is solid):** `runtime/dn2cpp/dn2cpp_nrbf.cpp` (`BinaryFormatter`), `Radical.QuadBatch`, T2D's `LoadImage` texture-pack engine, `tools/web-builder/`, `runtime/core/trophy_vita.cpp`, and LiveArea tooling. Do not expand these or add new pipeline hardening layers without a concrete failure.
- **Strict bar on `Radical.*` custom icalls:** Prefer standard Unity APIs. Any new `Radical.*` hook must justify why standard Unity APIs or a port-level replacement cannot solve it (ideally needed by 2+ games).
- **Zero game-specific leaks in `radical`:** No game class names, paths, save allowlists, shader names, or hardcoded color-space assumptions inside `runtime/` or `hosts/`.
- **Hardware `.139` testing discipline:** Never run exhaustive shader-compilation sweeps on real console `.139`; run bulk shader compilation on PC / Vita3K and reserve `.139` for real game frame-time, memory, and audio checks.
- **Single Vita AOT backend:** `dn2cpp` is the Vita's only AOT backend (`build.py --arch armv7` refuses `--backend il2cpp`). On PC, the `GameAssembly.dll` loader runs both a game's shipped Windows IL2CPP binary (the reference) and `dn2cpp`'s PC x64 builds.

## Content

- The repo holds our code only. Game data, dumps, shader blobs, recovered code, and anything from Unity's or Sony's installers (libil2cpp included) stay out. Run output goes under `work/`, which is gitignored.
- Generated type-tree schemas go in `work/typetrees/`.
- The game folder and the `*-vita` repos are read-only. You can copy MIT code from the ports with credit.

## How changes land

- The repo is the private `xob0t/radical`, and its default branch is `main`.
- Work in your own git worktree, on a branch named `<area>/<short-topic>` (for example `input/keyboard-gamepad`).
- When the work is verified, push the branch and open a PR against `main` with `gh pr create`. The description says what changed, how you verified it (commands and results), and what's left. The orchestrator reviews and merges.
- If a PR changes what is drawn and you already have before/after screenshots from verifying it, attach them to the PR with `gh pr create --attach <file>` or `gh pr edit <n> --attach <file>` (alt text after `#`, e.g. `--attach "after.png#TitleMenu after"`). Never commit screenshots to the branch. Don't take screenshots only for the PR.
- Keep each PR to one topic. If your work depends on another open PR, branch from it and say so in the description.

## Shared hardware

Other sessions also use the PS Vitas and the Vita3K host `green`. Release every lock when you're done.
- Radical uses the console at 192.168.1.139. Take its lock through Radical's own `python -I tools/vita-console/lock.py` ([docs/vita-console.md](docs/vita-console.md)). The lock file is vita-port-kit's shared `%LOCALAPPDATA%\vita-port-kit\vita-device.lock`, the one the other ports take: `VITA_DEVICE_LOCK` overrides the file and `VITA_PORT_KIT_HOME` the kit folder.
- The console at 192.168.1.151 is the Mother Russia Bleeds port's. Use it only when .139's lock is held by someone else, and only under .151's own lock, `%USERPROFILE%\.t3\vita-device-151.lock` (the one that port takes): start `lock.py` with `VITA_DEVICE_LOCK` set to that file, which `device.wrapper_env("192.168.1.151")` does. Never drive .151 while holding only .139's lock: an agent that did that once quit that session's game and hung the console. Check free space on its `ux0:` before staging, since its card holds that port's data too.
- Give every console helper an explicit host. Don't give it a default IP.
- For `green`, see the `vita3k-debug` skill.

While a `vpk` stage is building on `green`, leave Radical's sources alone. An edit makes the build fail with "radical_sources changed".

## Build and run

- Toolchain: MinGW-w64 GCC 15.2, CMake and Ninja. Build with `cmake -G Ninja -B build && cmake --build build`.
- Schemas: `python -I tools/typetrees/gen_schema.py 6000.0.60f1 6000.0.51f1`. In a worktree, regenerate them or pass `--schemas <main checkout>/work/typetrees`.
- Run: `RADICAL_WINDOW=hidden RADICAL_AUDIO=null build/radical.exe --game "<game folder>" --frames N`. With `--work <dir>`, also pass `--schemas`.
- Relative paths in `--game`, `--work`, `--schemas`, `RADICAL_INPUT_SCRIPT`, `RADICAL_RENDER_PROBE_DIR`, `RADICAL_AUDIO=wav:` and `RADICAL_TEST_CALLS` resolve against the directory you launch from.
- Output: the icall report is at `work/run/icall-report.txt` and the log at `work/run/radical.log`. Per-frame stats go to `frames.tsv`; `tools/frames.py` summarizes them.
