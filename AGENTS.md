# Rules for agents working in this repo

Radical is an open Unity-compatible runtime for the PS Vita and PC. Read `docs/plan.md` first.

## The user's PC

- Never open a window that comes to the foreground, takes focus or otherwise distracts the user. They use this PC while agents work.
- Run Radical with `RADICAL_WINDOW=hidden`. Rendering, present and back-buffer readback still work, so take screenshots with `RADICAL_RENDER_SHOT=<frames>`, not from the screen.
- Never play sound through the speakers. Run with `RADICAL_AUDIO=null`, or `RADICAL_AUDIO=wav:<absolute path under work/>` to record the mix (see `runtime/audio/audio.h`). Without `RADICAL_AUDIO`, a hidden window also means null, but say it explicitly.
- Don't start GUI tools, installers or editors that show windows. If a step really needs one, stop and ask.

## Engine and game ports

- Radical is the engine and stays generic. Its code, tools and docs never carry one game's knowledge. That rules out a game's repair rules, gates, platform passes, library replacements, asset layouts, input scripts and packaging. Radical offers hooks that a game port fills in, such as texture substitution from a manifest, the recovered-IL pipeline driver, the run harness and the ownership check.
- Game-specific work lives in that game's port repo. T2D's is `xob0t/t2d-radical` (private, checked out at `C:\Users\admin\.t3\projects\t2d-radical`), with its own `AGENTS.md`.
- If a game needs something new from the engine, add a generic hook here in one PR and the game's side in its port in another. Each PR names the other.
- The recovered-IL pipeline takes a game's rules, passes, gate list, replacements, known builds and toolchain from that game's **game pack** (`docs/game-pack.md`), which lives in the port. T2D's pack, its Steam platform pass, its InControl replacement, its input scripts and its coverage runs are in t2d-radical.

## Content

- No game files in the repo. That covers assets, dumped data, shader blobs, and recovered or decompiled game code. It also covers anything from Unity's or Sony's installers, including libil2cpp. Run output goes under `work/`, which is gitignored.
- Generated type-tree schemas stay in `work/typetrees/`. Their source data, AssetRipper's TypeTreeDumps, has no licence.
- The game folder and the other `*-vita` repos are read-only. You may copy code from the ports, which are MIT, if you credit them.
- Steam is stubbed in the game's code, everywhere. Radical never talks to Steam. The recovered builds, on PC, on the Vita and on any later target, take Steamworks out with the platform pass: Steamworks calls do nothing and return defaults, and the game starts without waiting for `SteamManager`. That is how the T2D port does it (`t2d-no-fate-vita/docs/platform.md`).
- No Steam emulation. Never write or load a stand-in `steam_api64.dll`, or anything else that answers Steam's API as if Steam were there. The shipped `GameAssembly.dll` on PC still calls the real Steam, and it is only a reference for the recovered build. `--ignore-quit` exists for measuring and must not be used to get past a failed check.
- Owning the game is still required. Radical and every build step only read from a genuine Steam install: a Valve-signed `steam_api64.dll` (below) and, for recovered builds, the game build the rules were written for.
- Before running the game or building from its files, check that `<game>_Data/Plugins/x86_64/steam_api64.dll` is Valve's: its Authenticode signature must be valid (`Get-AuthenticodeSignature`). On 2026-11-29 the user's install was found with a Steam emulator (RUNE) in place of that DLL. If the check fails, don't run the game against it, don't copy or restore files in the game folder, and stop and report. That includes running through a `--plugins` override.
- `radical.exe` enforces this itself, with no switch to turn it off. Before loading anything of the game's, it checks the installed `steam_api64.dll` and, with `--plugins`, the one there too. It uses WinVerifyTrust, and the signer's organization must be exactly `Valve Corp.`. If a check fails, it logs `refusing to run: ...` and exits 1. `radical --check-steam-api <file>` runs the same check on one file. `tools/recovered/compare.py` makes the same checks before it starts any run.

## How changes land

- The repo is `xob0t/radical` on GitHub. It's private, and its default branch is `main`.
- Every agent works in its own git worktree on its own branch, never in the main checkout. Name branches `<area>/<short-topic>`, for example `input/keyboard-gamepad`.
- When the work is done and verified, push the branch and open a pull request against `main` with `gh pr create`. In the PR description, say what changed, how you verified it (commands and results), and what's left. Never push to `main` directly, merge your own PR or force-push someone else's branch.
- Keep each PR to one topic. If your work depends on another open PR, branch from that PR's branch and say so in the description.
- Don't create other repos (game port repos are created by the user or the orchestrator), and don't change any repo's settings or visibility.

## Shared hardware

The PS Vita and the Vita3K host `green` are shared with other sessions. Use the lock and queue tools described in rubinite-vita's `docs/console-queue.md` and in the `vita3k-debug` skill.

## Build and run

- Toolchain: MinGW-w64 GCC 15.2, CMake and Ninja. Build with `cmake -G Ninja -B build && cmake --build build`.
- Schemas: `python -I tools/typetrees/gen_schema.py 6000.0.60f1 6000.0.51f1`.
- Run: `RADICAL_WINDOW=hidden RADICAL_AUDIO=null build/radical.exe --game "<game folder>" --frames N`. Always pass `--frames N`: without it the game runs until it quits, and a hidden window can't be closed. If you pass `--work <dir>`, also pass `--schemas work/typetrees`.
- Relative paths in `--game`, `--work`, `--schemas`, `RADICAL_INPUT_SCRIPT`, `RADICAL_RENDER_PROBE_DIR`, `RADICAL_AUDIO=wav:` and `RADICAL_TEST_CALLS` are resolved against the directory you launch radical.exe from, before it changes into `<work>/run`.
- Output: the icall report is in `work/run/icall-report.txt` and the log in `work/run/radical.log`.
