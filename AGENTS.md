# Working in this repo

Radical is an open Unity-compatible runtime for the PS Vita and PC. It loads a game's shipped Unity data and runs the game's own code. Start with `docs/plan.md`.

## On the user's PC

The user works on this PC while agents run.
- Run Radical with `RADICAL_WINDOW=hidden RADICAL_AUDIO=null` and always pass `--frames N`. Without `--frames`, the game runs until it quits, and a hidden window can't be closed.
- To get screenshots, use `RADICAL_RENDER_SHOT=<frames>`, which reads back the back buffer. To get the audio, use `RADICAL_AUDIO=wav:<absolute path under work/>` (see `runtime/audio/audio.h`).
- Use headless tools only. Never open a window that takes focus. If a step really needs a GUI, ask first.

## Where code goes

- Radical is the generic engine. Each game's knowledge goes in that game's port repo: repair rules, gates, platform passes, library replacements, asset layouts, input scripts and packaging. T2D's port is `xob0t/t2d-radical`, checked out at `C:\Users\admin\.t3\projects\t2d-radical`.
- When a game needs something new from the engine, add a generic hook here and the game's side in its port. That makes two PRs, and each one names the other.
- The recovered-IL pipeline (`tools/recovered`) takes everything game-specific from the port's game pack (`docs/game-pack.md`).
- Steam: the platform pass in each port stubs Steamworks in the game's code, so games run without Steam on every target.
- `radical.exe` and the build tools check the game install themselves. If one refuses, report it.

## Content

- The repo holds our code only. Game data, dumps, shader blobs, recovered code, and anything from Unity's or Sony's installers (libil2cpp included) stay out. Run output goes under `work/`, which is gitignored.
- Generated type-tree schemas go in `work/typetrees/`.
- The game folder and the `*-vita` repos are read-only. You can copy MIT code from the ports with credit.

## How changes land

- The repo is the private `xob0t/radical`, and its default branch is `main`.
- Work in your own git worktree, on a branch named `<area>/<short-topic>` (for example `input/keyboard-gamepad`).
- When the work is verified, push the branch and open a PR against `main` with `gh pr create`. The description says what changed, how you verified it (commands and results), and what's left. The orchestrator reviews and merges.
- Keep each PR to one topic. If your work depends on another open PR, branch from it and say so in the description.

## Shared hardware

Other sessions also use the PS Vitas and the Vita3K host `green`. Release every lock when you're done.
- Radical uses the console at 192.168.1.139. Take its lock, `~/.t3/vita-device.lock`, through rubinite-vita's `tools/downgrade/lock.py` (see its `docs/console-queue.md`).
- The console at 192.168.1.151 belongs to the Mother Russia Bleeds session. Don't touch it: an agent that drove it by mistake quit that session's game and hung the console.
- Give every console helper an explicit host. Don't give it a default IP.
- For `green`, see the `vita3k-debug` skill.

While a `vpk` stage is building on `green`, leave Radical's sources alone. An edit makes the build fail with "radical_sources changed".

## Build and run

- Toolchain: MinGW-w64 GCC 15.2, CMake and Ninja. Build with `cmake -G Ninja -B build && cmake --build build`.
- Schemas: `python -I tools/typetrees/gen_schema.py 6000.0.60f1 6000.0.51f1`. In a worktree, regenerate them or pass `--schemas <main checkout>/work/typetrees`.
- Run: `RADICAL_WINDOW=hidden RADICAL_AUDIO=null build/radical.exe --game "<game folder>" --frames N`. With `--work <dir>`, also pass `--schemas`.
- Relative paths in `--game`, `--work`, `--schemas`, `RADICAL_INPUT_SCRIPT`, `RADICAL_RENDER_PROBE_DIR`, `RADICAL_AUDIO=wav:` and `RADICAL_TEST_CALLS` resolve against the directory you launch from.
- Output: the icall report is at `work/run/icall-report.txt` and the log at `work/run/radical.log`. Per-frame stats go to `frames.tsv`; `tools/frames.py` summarizes them.
