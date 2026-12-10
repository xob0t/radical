# The engine gate

`tools/gate/gate.py` A/Bs an engine change against a base on every registered game. One command replaces running each
game's routes by hand:

```sh
python -I tools/gate/gate.py                       # this checkout (uncommitted changes included) vs origin/main, fast tier
python -I tools/gate/gate.py --tier full --post 450  # full tier, then comment the table on PR #450
python -I tools/gate/gate.py --games rubinite --routes beast-win,ghost-win
python -I tools/gate/gate.py --list                # registered games and routes
```

It prints a markdown table, one row per game and route, and writes it with the details to `work/gate/<stamp>/`
(`report.md`, `report.json`, and each run's folder). It exits 0 only when every route passes.

| Result | Meaning |
|---|---|
| **PASS** | Both runs exited 0, and they are identical: trace lines, state hash, screenshots byte for byte, exception count, death frame. |
| **DIFF** | Both runs exited 0, and they differ. *First diff* is the first frame where anything differs. |
| **FAIL** | A run didn't exit 0 (or timed out, or wrote no log). |

A DIFF isn't a failure by itself: a change that is meant to move the game (physics, timing) shows up as one. Say in the PR
why the routes moved, and whether they moved toward the real game.

## What it does

1. **Sides.** `--candidate` is `WORKTREE` (default: this checkout as it is, uncommitted and untracked files included,
   snapshotted as a commit object without touching the checkout), a ref, or a path to another Radical checkout.
   `--base` is a ref (default `origin/main`). Worktrees share `origin/main`, and any agent's fetch moves it; to gate
   exactly what a branch adds, pass its merge-base (`--base $(git merge-base HEAD origin/main)`).
2. **radical.exe per side,** built in the gate's own Radical worktree (`<worktrees>/radical/gate-src`) at that side's
   commit and kept in the gate cache, keyed by the trees it is built from (`CMakeLists.txt`, `runtime/`, `hosts/`). A
   side whose trees are unchanged is never rebuilt, so a change outside those trees runs the same binary on both sides.
3. **The game's runtime per side.** A `dn2cpp` game is built by the port's own build, in the gate's worktree of the port
   at the port's commit, with `RADICAL_ROOT` pointing at that side's Radical. It is cached by the port's tree and the
   Radical trees that go into a GameAssembly (`runtime/dn2cpp`, `runtime/scripting/il2cpp_api.h`, `tools/recovered`,
   `tools/dn2cpp-radical`, `tools/api.json`, `tools/port_locate.py`): when a change doesn't touch them, both sides run
   the same GameAssembly. A `prebuilt` runtime (T2D's recovered IL2CPP build) is the port checkout's own.
4. **Runs.** Each route runs on both sides, each in an emptied folder, with `RADICAL_WINDOW=hidden`,
   `RADICAL_AUDIO=null`, `--frames`, `RADICAL_STATE_HASH=1` and the game's own settings (`RADICAL_FIXED_DT`, ...), at
   idle priority, at most `--jobs` (default 2) at a time. Longest routes go first.
5. **Compare** (above). The state hash is `<work>/run/state.tsv` ([run-harness.md](run-harness.md), "State hash"); the
   row gives its first differing frame, and `tools/state_diff.py <base run> <candidate run>` shows what moved
   (`RADICAL_STATE_HASH_DETAIL=<frame>` dumps per-object values). It covers the engine's objects: for a game that
   keeps its state in managed code (T2D), screenshots and exceptions are what count. A route's `death` is the expected baseline death frame:
   when the base side doesn't reach it, the row says so (the baseline in the port's docs is stale, or main moved).

Builds take a lock in the gate cache, so two gates on one PC build one at a time; their runs don't share anything.

### Colab

`--colab` A/Bs the games whose entry has `"colab": true` on Colab, through the Colab tool's `run --ab` (its README is
beside it in the local config folder), and runs the rest here. Colab runs Linux with the null renderer
(`--no-dxvk`), so its rows compare traces, death frames and exit codes; they are never compared with Windows runs.

The Colab tool builds its own GameAssembly on the VM. The gate hands it the game's linked assemblies with
`--linked` and its `staged` files with `--upload-env` (Rubinite's FMOD events table: without it Colab's runs never
reach a boss either), both from the base side's cached GameAssembly (`keep` and `staged` in the runtime entry,
`colab_linked` names the linked folder), and the pack and routes from a worktree of the port at the port's commit
(`<worktrees>/<port>/gate-<commit>`) that nothing rebuilds. So a Colab run never reads the gate's `gate-src`
worktrees, which another gate may be resetting or rebuilding. The base side's GameAssembly is built here once when it
isn't cached. Rubinite's full tier on Colab: about 22 minutes with 2 jobs, most of it waiting for a VM; each route is
2 to 8 minutes, and the base side comes from the Colab tool's baseline cache when it has run before. The Colab tool reuses a port's `work/recovered/*/linked` only when its
`link-provenance.json` names the current game pack; a `linked/` made before a game update is rebuilt, or refused when
given with `--linked`.

## Tiers

| Tier | Covers | Time on a warm cache, 2 jobs |
|---|---|---|
| `fast` | Rubinite: the title, the warp to BeastLevel and the fight's first 700 frames (`beast-3200`), and the warp and 600 frames of EyesTreeLevel (`eyes-tree-1500`). T2D: level 1 (menus, the opening, Desert Town, the pause menu; 3,100 frames, 6 shots). Each private port's check route. | about 1 minute |
| `full` | Rubinite: the fourteen boss win routes to the end (`RADICAL_FIXED_DT=50`, death frames checked against the port's table; the port's `docs/fights.md` lists every fight). T2D: level 1. Each private port's check route. | about 9 minutes for Rubinite's fourteen |

A cold cache adds the builds: radical.exe about 9 minutes from scratch (a minute or two after a small change), Rubinite's
GameAssembly about 12, a private port's 3 to 5.

Use `fast` while working and `full` before a PR that touches physics, timing, animation, scripting order or rendering.

## Adding a game

Add an entry to `tools/gate/games.json` (or, for a private port, to the local config's `gate.games`, which is merged
over it; no private details go in this repo):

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
    "level1": {"tier": "fast full", "input": "routes/level1.txt", "calls": "routes/level1-calls.txt",
               "frames": 3000, "shots": [600, 3000]}
  }
}
```

- `port`: the port's checkout folder name. The checkout is the local config's `gate.ports.<game>`, else that folder
  beside Radical's main checkout. The gate builds and runs from the checkout's `HEAD` commit (or `port_ref`, or
  `--port-ref game=<ref>`), in its own worktree of the port, so the checkout itself is never touched. A route's
  files (`input`, `calls`) come from the checkout as it is, uncommitted edits included; with a port ref, from a
  worktree of the port at that commit (`<worktrees>/<port>/gate-<commit>`), so a port branch's new routes run before
  they reach the checkout.
- `game_install`: `{"pack": <game pack>}` takes the pack's `game.install`; `{"path": ...}` names a folder (local
  config only).
- `runtime`: `dn2cpp` with the port's `build` command (run in the port worktree; `{python}` is this Python;
  `build_env` adds variables) and the folder it writes `GameAssembly.dll` to; or `prebuilt` with `game_assembly` (and
  `il2cpp_data`) in the port checkout. `staged` lists other files the port's build writes that its runs need, each
  as `{"env": <variable>, "path": <file or folder in the port worktree>}` (`"optional": true` when a run can do
  without it). They are kept beside the cached GameAssembly and passed to every run as those variables. Rubinite's
  FMOD events table is one: without `RUBINITE_FMOD_EVENTS`, its routes play differently and no boss dies.
  `keep` lists more build outputs to keep with it (paths in the port worktree, mirrored under the cache entry's
  `port/`), and `colab_linked` the one of them that is the linked assemblies `--colab` hands the Colab tool.
- `env`: the game's deterministic settings. Every run also gets hidden, null audio and `RADICAL_STATE_HASH=1`.
- `traces`: log prefixes whose lines are compared in order (the first differing line gives the frame from its `f=`).
  `death`: the trace prefix whose first `dead=True` line is the boss's death frame.
- Routes: `tier` (`fast`, `full` or both), `input` (`RADICAL_INPUT_SCRIPT`), `calls` (`RADICAL_TEST_CALLS`; the
  allowlist comes from its `RADICAL_TEST_CALLS_ALLOW="..."` comment, or `calls_allow`), `frames`, `shots`
  (`RADICAL_RENDER_SHOT` frames), `death` (the expected baseline), `args` (passed to the game after `--`; `{out}` is
  the run folder) and `shot_dirs` (more folders of PNGs under the run folder, for a game that writes its own shots).
- `colab`: true when the Colab tool's `run --ab` can run the game.

A route must replay: two runs of the same build must be identical. Check that by gating a no-op change
(`--candidate origin/main`) once after adding it; every row must PASS.

## Local config

All optional (`docs/local-config.md`):

```json
"gate": {
  "cache": "<folder for built radical.exe and GameAssemblies>",
  "worktrees": "<folder for the gate's own worktrees>",
  "ports": {"rubinite": "<port checkout>"},
  "games": {"<private game>": {"...": "an entry as above"}}
}
```

Defaults: the cache is `%LOCALAPPDATA%\radical\gate-cache` (`~/.cache/radical/gate-cache` elsewhere); the worktrees go
in `<base>/worktrees/<repo>/gate-src` when checkouts live in `<base>/projects/`, else in the cache.

## Not yet

- A nightly mode that gates each merge to main and bisects a DIFF to the commit that moved a route (the cached
  radical.exe per commit makes that cheap). See the TODO in `gate.py`.
- Frame-time comparison: the gate reports correctness only; use `tools/frames.py` for timings.
