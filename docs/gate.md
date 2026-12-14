# The engine gate

`tools/gate/gate.py` A/Bs an engine change against a base on every registered game. One command replaces running each
game's routes by hand:

```sh
python -I tools/gate/gate.py                       # this checkout (uncommitted changes included) vs origin/main, fast tier
python -I tools/gate/gate.py --tier smoke --base <merge-base>
python -I tools/gate/gate.py --tier tooling --base <merge-base>  # no game runs: the tool tests and the Vita check
python -I tools/gate/gate.py --tier fast --also-routes plague-root-win --base <merge-base>
python -I tools/gate/gate.py --tier full --post 450  # full tier, then comment the table on PR #450
python -I tools/gate/gate.py --games rubinite --routes beast-win,ghost-win
python -I tools/gate/gate.py --replay 3 --tier full  # does every route replay? (3 runs of the base, no A/B)
python -I tools/gate/gate.py --no-base-cache       # run the base side even when an earlier gate's run of it is cached
python -I tools/gate/gate.py --list                # registered games and routes
```

It prints a markdown table, one row per game and route, and writes it with the details to `work/gate/<stamp>/`
(`report.md`, `report.json`, and each run's folder). It exits 0 only when every route passes.

| Result | Meaning |
|---|---|
| **PASS** | Both runs exited 0, both left everything the route asks for (below), and they are identical: trace lines, state hash, screenshots byte for byte, exception count, death frame. |
| **DIFF** | Both runs exited 0 and are complete, and they differ. *First diff* is the first frame where anything differs. |
| **FAIL** | A run didn't exit 0 (or timed out, or wrote no log), its evidence is incomplete, or its traces lack a line the route's `expect` names. |

**Complete evidence.** Every run has `RADICAL_STATE_HASH=1`, so it writes one state record per frame it ran: frames 0
to the route's `frames` − 1, or, when the game called `Application.Quit`, up to the frame it quit in (the icall
report's `Frames completed`). Every frame in the route's `shots` must have a screenshot. A side with no `state.tsv`
records, fewer records than that, or a requested shot missing FAILs the row, even when both sides miss the same thing:
what isn't there wasn't compared, so the row can't say the runs are identical. The notes say which side lacks what
(`candidate: state hash records for 5000 of 5584 frames (none from f=5000)`, `base: no shot at 1500`). Both sides
complete but over different frames (one quit and the other didn't) is a DIFF from the first frame only one has. An
incomplete base run is never cached, and a fresh one is not held against its cache entry. A stale expected `death` stays
a note (below).

The comparison and the report are `tools/gate/verdict.py` (pure: facts in, rows and markdown out); `gate.py` builds,
runs, caches and collects each run's facts (`collect`), and its tests are `tools/tests/test_gate*.py`.

A DIFF isn't a failure by itself: a change that is meant to move the game (physics, timing) shows up as one. Say in the PR
why the routes moved, and whether they moved toward the real game.

## PR policy

Use the smallest check that exercises the risk. For a branch, use its merge-base with origin/main (or the parent
branch for a stack). During development, `--tier smoke` gives one gameplay route per game. Before opening the PR,
choose the highest applicable row below.

| Change | Evidence for review |
|---|---|
| Documentation or comments only | Check the changed instructions or links. No game runs. |
| Tooling or build scripts | `--tier tooling` (the tool tests, and the Vita check when the change touches what goes into a GameAssembly), and exercise the changed command. Escalate if generated runtime code changes. |
| Pure moves, header splits and mechanical refactors | Build affected targets and run relevant unit tests. Explain why behaviour is unchanged. |
| Local behaviour fix | Fast gate and a focused regression test. Add a Unity probe for a Unity behaviour difference. |
| Rendering, timing, physics, animation or script ordering | Fast gate plus affected longer routes in the same invocation. Include the reproduction and a representative stress case where relevant. |
| Core runtime semantics, GC, AOT or a change with broad or uncertain impact | Full gate before merge. Keep any subsystem-specific full-gate requirements. |

`--also-routes` adds named routes to the tier across registered games. `--routes` replaces the tier selection.
Unknown names fail. For example, a stencil regression visible only late in a fight can use
`--tier fast --also-routes witch-first-run-win`. Include the gate table, selection rationale and any expected differences
in the PR. A reduced Colab result cannot establish rendering parity. If no one is running the integration batches,
retain full gates on behaviour changes.

## Checks without game runs

Two checks run no game and add a second table under the routes, one row per check. A check that fails fails the gate
(exit 1); a failure is checked on the base side too, and the row says whether the change brought it (`base: PASS`)
or not (`base: FAIL`). An integration batch stops with an error on a failed check instead of bisecting it.

### The Vita check

The gate's routes run on PC, and a game whose runtime is `prebuilt` (T2D's recovered IL2CPP build) never goes through
dn2cpp there, so a change that breaks a game's PS Vita build can pass every route (radical#470 broke T2D's Vita
transpile and nothing said so for a day). The Vita check builds each game's Vita code path on the candidate: its
registry entry's `vita.build`, the port's own build of the stages up to the dn2cpp armv7 transpile
(`recover repair link il2cpp`, with the flags the port's Vita build uses, such as Rubinite's
`--dn2cpp-trim-reflection`). That is the step a dn2cpp pin, its patch, the dn2cpp-radical backend or the recovered
pipeline can break; the C++ it writes is compiled only by the `vpk` stage on the Vita host, which the gate doesn't use.
The build runs in the gate's port worktree (`gate-src`) with `RADICAL_ROOT` at the gate's Radical worktree and the
dn2cpp checkout pinned for that commit, under the build lock, like a GameAssembly build.

- **When:** in the `full` tier (the hourly batch) for every game with a `vita` entry, and in the `tooling`, `smoke`
  and `fast` tiers when the base and candidate differ in what goes into a GameAssembly (the trees under "Keys cover
  what goes into a build" below, and the dn2cpp pin). `--vita on` runs it anyway, `--vita off` never. Not with
  `--replay` or `--routes`.
- **Cache:** a pass is kept as `<cache>/vita/<game>/<key>.json`, keyed by those Radical trees, the dn2cpp pin, the
  port's tree, the `vita` entry and the installed game's build. An unchanged input costs nothing; a failure isn't
  kept, so it runs again.
- **Cost:** T2D 75 to 125 s and Rubinite about 2 minutes when it runs (Rewind's recovery of T2D's IL is most of
  T2D's), measured with other builds running on the PC; a cached pass costs nothing.
- **The row** gives the build's time and its output size, or the first error line of the tool that failed (the log
  `tools/recovered/build.py` names). The build's log is `vita-<game>-candidate.log` in the run folder, and on a
  failure that tool log is copied beside it (`vita-<game>-candidate.tool.log`): the next build overwrites it.

A game whose entry has no `vita` (a port without a Vita target) isn't checked; the gate says so.

### The tool tests

Radical's Python tool tests, every `tools/**/tests` folder and `tools/tests` (`python -I -m unittest discover`), run
at the candidate's commit in a separate `gate-tools` worktree, with the dn2cpp checkout pinned for it (the dn2cpp-radical
backend's rooting tests transpile with it). They run in the `tooling` and `full` tiers, not with `--replay` or
`--routes` (an integration batch's bisection); `--tool-tests on|off` overrides that. A pass is kept as
`<cache>/tool-tests/<key>.json`, keyed by the Python version, the dn2cpp pin and patch, the `tools` tree and the
engine files the tests read. These include the engine class table in `runtime/assets/assets.cpp`, the root
`CMakeLists.txt`, the Vita game and relpack CMake files, the dn2cpp bridge and its synchronization headers,
and the shader sources used by the packaging tests. Keep `TOOL_TEST_INPUTS` in `gate.py` in sync when a test
starts reading another engine file. The row names each failing folder and its first failed tests. Each folder's log is
`tool-tests-<folder>.log` in the run folder. Cost: about 7 minutes cold (555 tests, most of them in `tools/tests` and
`tools/recovered/tests`), a few seconds cached.

The tool tests never use the executable left by a previous build in `gate-src`. On Windows, build the candidate's
`radical` target and run `ctest --test-dir build -R "^host_refusal$" --output-on-failure` for the host startup
checks. CTest passes the executable from that build. The checks use synthetic files and need no game build.

## Integration batches

One integration PC runs a full gate hourly when main changes. The scheduler fetches main and invokes the following
commands from a checkout containing the current gate tools. All worktrees share the main checkout's
`work/gate-batch/state.json` and timestamped reports. The runner never checks out a different branch in the user's
workspace, merges PRs, or posts reports externally.

```sh
git fetch origin main
python -I tools/gate/batch.py --init <last-verified-main-sha>  # once, after a known full pass
python -I tools/gate/batch.py                               # scheduled command after each fetch
python -I tools/gate/batch.py --status                      # before landing PRs
```

The scheduler is external to this repo. A new clone needs a verified starting point and a recurring invocation.
The runner compares the last verified main directly to the fetched tip, pinning port commits for the batch.
No new commits means no game runs. Only one batch runs at a time (exit 2 for overlap). A complete pass advances
the checkpoint. For differing routes the runner repeats both sides fresh, then bisects those routes along main's
first-parent history, sharing midpoint runs. Each edge in `result.json` identifies a passing-to-differing transition.
A revert, interacting changes or a difference cancelled before the tip can hide earlier transitions. Inspect the
evidence before assigning cause.

A confirmed difference pauses local landings immediately, including during bisection. Missing evidence, build errors,
cache mismatches and unstable results also leave the checkpoint blocked. Subsequent scheduled runs print the block
and exit 1 without repeating expensive work. The local [merge tool](orchestration.md) checks this state. For other
merge clients the integration owner must enforce the same pause. This local check does not change repository branch protection.

- For an intentional difference, review every affected route and the responsible PR. Run
  `python -I tools/gate/batch.py --accept <exact-blocked-sha>` only after review. Errors cannot be accepted.
- For a regression, land the corrective change, fetch main, then run `python -I tools/gate/batch.py --retry`.
  It compares from the previous verified commit through the fix. Retry infrastructure failures after repair too.
- If a paired port change bumps a game-pack format before the engine batch runs, the old engine baseline may fail
  to build with the current port. Retry with a port commit from before that bump, compatible with both engine sides:
  `python -I tools/gate/batch.py --retry --port-ref <game>=<pre-bump-sha>`.
  `--port-ref GAME=REF` requires `--retry` and can be repeated for multiple games; it is rejected with
  `--status`, `--init` and `--accept`. Each ref resolves to a full commit SHA in that port's checkout and applies
  to both sides, confirmation runs and bisection. Other ports keep their configured ref or checkout HEAD.
  Reports and the checkpoint record the tested SHAs in `ports`, including after a complete pass. Overrides apply
  only to that invocation; later batches resolve the ports afresh. This clears a format mismatch by running the
  comparisons, without accepting an untested engine tip or editing the checkpoint manually.
- After history rewrites, reconcile the verified history before restarting. The tool refuses to guess a new baseline.

## What it does

1. **Sides.** `--candidate` is `WORKTREE` (default: this checkout as it is, uncommitted and untracked files included,
   snapshotted as a commit object without touching the checkout), a ref, or a path to another Radical checkout.
   `--base` is a ref (default `origin/main`). Worktrees share `origin/main`, and any agent's fetch moves it; to gate
   exactly what a branch adds, pass its merge-base (`--base $(git merge-base HEAD origin/main)`).
2. **radical.exe per side,** built in the gate's own Radical worktree (`<worktrees>/radical/gate-src`) at that side's
   commit and kept in the gate cache, keyed by the trees it is built from (`CMakeLists.txt`, `runtime/`, `hosts/`) and
   the toolchain and `--build-type`. On a cache miss the gate reconfigures Ninja if the build directory has a
   different or missing `CMAKE_BUILD_TYPE` and checks the setting again before publishing the executable.
   Both sides reuse the same binary when these inputs match.
   The build goes through the same CMake as any checkout's, so it uses ccache and the fetch cache ([build.md](build.md))
   and shares their objects with the agents' worktrees; the cache key doesn't depend on them, since a compiler cache
   doesn't change what is built.
3. **The game's runtime per side.** A `dn2cpp` game is built by the port's own build, in the gate's worktree of the port
   at the port's commit, with `RADICAL_ROOT` pointing at that side's Radical. It is cached by the port's tree and the
   Radical inputs to a GameAssembly (`runtime/dn2cpp`, the `mutex.h`, `thread_sema.h` and `cond_var.h` headers
   in `runtime/core`, `runtime/scripting/il2cpp_api.h`, `tools/recovered`, `tools/dn2cpp-radical`, `tools/api.json`,
   `tools/port_locate.py`) and the installed game's build. When those inputs match, both sides run the same
   GameAssembly. A `prebuilt` runtime (T2D's recovered IL2CPP build) is the port checkout's own.
4. **Runs.** Each route runs on both sides (the base side may come from the cache, "Cached base runs" below), each in
   an emptied folder, with `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null`, `--frames`, `RADICAL_STATE_HASH=1` and the
   game's own settings (`RADICAL_FIXED_DT`, ...), and the Vita GPU time estimate (`RADICAL_GPU_COST=1`, below), at
   idle priority, at most `--jobs` (default 2) at a time. Longest
   routes go first. A run inherits no `RADICAL_*` or `<GAME>_*` variable (`RUBINITE_*`, ...) from the shell the gate
   starts in: one left set there would reach both sides alike and move every route away from its baseline without a
   DIFF. The gate names the ones it drops.
5. **Compare** (above). The state hash is `<work>/run/state.tsv` ([run-harness.md](run-harness.md), "State hash"); the
   row gives its first differing frame, and `tools/state_diff.py <base run> <candidate run>` shows what moved
   (`RADICAL_STATE_HASH_DETAIL=<frame>` dumps per-object values). It covers the engine's objects: for a game that
   keeps its state in managed code (T2D), screenshots and exceptions are what count. A route's `death` is the expected baseline death frame:
   when the base side doesn't reach it, the row says so (the baseline in the port's docs is stale, or main moved).
   A route's `expect` is an absolute check: a list of non-empty substrings that must appear in the run's trace lines
   (the lines picked by the game's `traces` prefixes; `load_registry` rejects scalar strings, empty entries, or a game
   with no `traces` prefixes). A/B alone only says the two sides agree, so a route that broke in one PR passes every
   later gate, both sides stuck alike; with `expect`, each such gate fails it instead (`base lacks expected ...`),
   until main is fixed. Because an `expect` failure is a `FAIL` rather than a `DIFF`, `batch.py` fails closed and
   refuses `--accept` without bisecting; enable `expect` in `local.json` only once the current port and engine already
   satisfy it (otherwise `batch.py --retry` stays blocked on `base lacks expected`).

### Cached base runs

A complete, successful execution on either side can seed a later base at `<cache>/runs/<game>/<key>`.
Each side uses its own executable and GameAssembly keys. A cached sample describes what that build did, even if it
differed from its predecessor. It never advances the integration checkpoint by itself. A candidate runs fresh unless
an overlapping gate just populated the same missing key. If both sides have the same key, the candidate always runs
independently. The report counts published and shared candidates separately from base hits.

The key is everything that decides a run's output:

- the executing side's radical.exe cache key (its source trees, build type, compiler and CMake);
- the game's runtime: a built GameAssembly's cache key and which of its `staged` files exist, or for a `prebuilt` one
  the sizes and times of its files and staged files;
- the installed game's build (as in the GameAssembly key), the typetree schemas' contents;
- the route as registered (`frames`, `shots`, `args`, `shot_dirs`, `calls_allow`; not `tier`, the expected
  `death` or `expect`) and the contents of its copied `input` and `calls` files;
- the game's `env`, `traces` and `death` prefix;
- the PC: the OS build and the display drivers, which move screenshots without any file the gate reads changing;
- the gate's own part: `RUN_CACHE_VERSION` in `gate.py` and the source of `run_route` and `collect` (how a run is
  made and read), so editing them misses the old entries by itself. Bump `RUN_CACHE_VERSION` for a change to what a
  run is given or what is compared that lives elsewhere in `gate.py`.

An entry holds what the comparison reads (`facts.json.gz`: exit code, exception and log line counts, the trace lines,
the death frame, the state hash, shot hashes), the run's `state.tsv`, its screenshots (and `shot_dirs` PNGs) and its
`radical.log` gzipped; a cached base run's folder gets them back, so `tools/state_diff.py`, an image viewer and a log
diff work on it as on a fresh one. `meta.json` names the key's fields, when and by which gate it was made. Only a run
that exited 0 with a log and all required evidence is kept. Entries follow the build cache's rules: written under a private name, renamed into
place, never rewritten.

- `--no-base-cache` runs the base side fresh. A fresh base run whose key has an entry is checked against it, and one
  with no entry is published.
- `--replay N` never takes a run from the cache. When a route replays (PASS), its first run is published, or checked
  against the entry it has.
- **Self-check.** On every gate, each cached route is run fresh anyway with probability 1 in 10
  (`gate.base_cache.verify`) and checked against its entry; `--verify-base-cache` does it for every cached route. A
  disagreement is a determinism bug (the route doesn't replay with that build): the gate prints `BASE CACHE MISMATCH`
  with what differs from which frame, puts it above the table, uses the fresh run for the row, retires the entry for
  good (`<entry>.mismatch` beside it; that key is never cached again) and exits 1. Run `--replay 3` on that route to
  find what moves. The 1-in-10 default costs about a tenth of the saving, and an entry that ten gates read is checked
  about once. Run `--verify-base-cache` after a change to how runs are made that the key may not cover.
- **Eviction.** At the end of every gate, entries older than 14 days go, then the oldest until the rest fit in 4 GB
  (`gate.base_cache.max_days`, `gate.base_cache.max_gb`). An entry is renamed away before it is deleted; a gate that
  loses the race to read it runs the base side instead. A full-tier Rubinite base is about 80 MB, mostly screenshots,
  so the cap holds about fifty.

### Several gates at once

Any number of agents can run `gate.py` on one PC at the same time:

- **Builds queue.** Every gate builds in the same `gate-src` worktrees (one per repo, so incremental builds stay
  fast), so a build takes the cache's `build.lock` first. A gate that has to wait says which process holds it, in
  which checkout, what it is building and for how long, and repeats that every minute. Looking up a cached build
  takes no build lock. a gate whose builds are all cached starts its runs at once, even while another gate is building,
  and a waiting gate stops waiting as soon as another gate has built what it wanted.
- **Nothing a run reads moves under it.** Runs read only cache entries, never `gate-src`. An entry is written under
  a private name and renamed into place when complete, and a published entry is never rewritten; an entry cached
  before its `staged` list grew only gets the missing items, each renamed into place. Entries are deleted only by
  the eviction below, never while a gate holds them. A route's `input` and `calls` files are copied into the run folder
  (`inputs/<game>/`) before anything runs, so both sides replay the same files even when the port checkout changes
  during the gate. The `gate-<commit>` views of a port are made once and never reset.
- **Keys cover what goes into a build.** radical.exe: Radical's `CMakeLists.txt`, `runtime/`, `hosts/`, the build
  type and the compiler and CMake versions. A GameAssembly: Radical's trees that go into one (above), the dn2cpp pin
  and patch, the port's tree, the game's runtime entry and the installed game's build (sizes and times of the files
  the store replaces in an update). The report's last line names each game's build and its route files (a hash of
  the copied `input` and `calls`, and the port commit), so gates on two game builds or two versions of a route are
  never compared unknowingly. The gate also warns when the port checkout's route files differ from its `HEAD`.
- **Run folders are private.** Each gate writes to its own `work/gate/<stamp>` (with a suffix when two start in the
  same second in one checkout) and snapshots a `WORKTREE` candidate through an index of its own.
- **A gate's processes die with it.** On Windows the gate runs in a job object, so a gate killed mid-build (a
  timeout, Ctrl+C) takes its cmake, ninja, compilers, port build and radical.exe runs with it, instead of leaving them
  writing `gate-src` after its lock is gone (which made the next gate's `git reset` and ninja fail with "unable to
  unlink" and "Permission denied"). Moving a `gate-src` worktree retries for a minute, then names the likely cause.
- **If a build fails with a moved worktree,** something other than a gate used `gate-src`. The gate's worktrees are
  its own: don't build, edit or check out anything in them; make your own worktree.
- **Cached base runs are shared.** Two gates that miss the same key both run it; the first to finish publishes it, the
  other keeps its own run for its row and leaves the entry as it is.
- **Build entries are evicted least recently used first.** At the start of every gate, when the built radical.exe
  and GameAssembly entries (`<cache>/radical`, `<cache>/ga`) together pass `gate.build_cache.max_gb` (20 GB), the
  ones used longest ago go until the rest fit; the log's first lines give the size before and after. A gate leases
  every entry it uses before it looks it up (`<cache>/leases/<pid>-<id>.json`, deleted when the gate ends; a dead
  gate's lease counts for nothing), and an entry any live gate leases is never evicted. Eviction renames an entry
  away, reads the leases again and puts the entry back if a gate leased it meanwhile; a gate that looked for it in
  that moment builds it again. Windows refuses to rename a folder whose files a run has open, which protects an entry
  in use as well. A radical.exe entry is about 190 MB (its debug info), a GameAssembly 100 to 200 MB. The pinned
  dn2cpp checkouts (`<cache>/dn2cpp`, used only under the build lock) unused for 14 days go when the gate gets the
  build lock at once, and private copies of gates that died go too.
- **Shared game slots.** `gate.run_slots` (default 2) caps local game processes across gates sharing a cache.
  `--jobs` still limits one gate. Use the same slot setting across those gates. A route waits for its key before
  taking a slot. Concurrent misses can share the first complete result. Forced verification and replay runs stay
  independent. Locks release on process exit. Colab jobs run outside the local slot pool.

### Colab

`--colab` A/Bs the games whose entry has `"colab": true` on Colab, through the Colab tool's `run --ab` (its README is
beside it in the local config folder), and runs the rest here. Colab runs Linux with the null renderer
(`--no-dxvk`), so its rows compare traces, death frames and exit codes only: no state hash, no screenshots, none
of a local row's completeness checks, and `expect` is not checked (`expect not checked on Colab`). Such a row says `**PASS** (reduced)` and its notes start `reduced coverage`,
and the report's last line counts them: a reduced PASS is weaker evidence than a local one. Its screenshots and state
hash are never compared with Windows runs, but its traces and death frames can be: a Linux run and a Windows run of the same commit
play the same, line for line (all fourteen Rubinite win routes, checked for the PR that added `core/det_math.h`). A
route that parts between the two is a platform dependence in the engine, the same kind that would part the Vita
from PC (below).

#### The Colab tool

The Colab tool is `colab_build.py` in the local config folder. It isn't in this repo, so a checkout alone can't
reproduce or review it, and the report pins which one ran instead: a `--colab` gate logs the tool's SHA-256 and size
when it starts, writes them to `report.json` (`meta.colab_tool`) and names them on the report's last line
(`Colab tool: colab_build.py sha256 <first 16 hex> (<bytes> bytes)`). Two gates whose digests differ ran different
tools. Without the tool, `--colab` exits before building anything, saying so; run without `--colab` to gate every game
here.

What the gate needs from it, per route (`colab_route` in `gate.py`, `colab_result` in `verdict.py`; the tests in
`tools/tests/test_gate_verdict.py` check this with a stand-in tool):

- It is run as `python -I colab_build.py run <port worktree> --radical <checkout> --ab --base-ref <commit>
  --pr-ref <commit|WORKTREE> --no-dxvk --frames <n> --fixed-dt <RADICAL_FIXED_DT> --out <folder>`, plus `--route` and
  `--calls` (the route's files in the port worktree), `--env K=V` for each of the game's settings and
  `RADICAL_STATE_HASH=1`, `--upload-env K=<file>` for each staged file, `--trace-prefix <p>` per trace prefix, and
  `--linked <folder>` when the runtime has one. Its output goes to `<folder>-colab.log`.
- It writes `<out>/ab-report.json` with `base.rc` and `pr.rc` (0 when the run exited 0), `traces_identical`,
  `first_trace_diff` (`line`, 0-based, and the `base`/`pr` lines, whose `f=` gives the first diff),
  `shot_results` (each `{"shot", "status"}`, `"identical"` or not) and `death_frame` (`base`, `pr`).
- Its exit code isn't read: a route with no `ab-report.json` is a FAIL (`colab exit <rc>, no ab-report.json`).

#### Why Linux and Windows play the same

Floating-point arithmetic (+ - * / sqrt) is exact IEEE-754 on every target and gives the same bits; the C library's
transcendental functions don't. MinGW's UCRT, glibc and the Vita's newlib round `sinf`, `cosf`, `atan2f`, `powf` ...
differently in the last bit, and a 2D game carries such a bit forward: Box2D rebuilds every body's rotation from its
angle with `sinf`/`cosf` each step. Before `core/det_math.h`, Rubinite's `plague-root-win` boss died at frame 5082 on
Windows and 6774 on Colab, and three more routes parted in their traces. So engine code whose result reaches
simulated state (physics, animation, transforms, `Random`, particles) calls `radical::detmath::sin` and friends,
computed with IEEE double arithmetic only and rounded once to float, never `std::sin` on floats; its unit test
(`det_math`) checks a digest of the results that must be the same constant on every platform. Rendering and audio may
use the C library: they don't feed back into the game.

What is still per platform: a game's own `Math.Sin` and friends (dn2cpp calls the C library's double functions; Unity's
`Mathf` rounds them back to float, where UCRT and glibc agreed on every one of 4 million inputs sampled), and the
state hash (the D3D11 path makes runtime objects the null renderer doesn't, so instance ids differ, and the null
renderer leaves some screen-space canvases unlaid out). And the PS Vita's float mode: a console starts its threads with flush-to-zero
and default NaN on (FPSCR FZ and DN; the game host logs it at start-up), where a PC and Vita3K are IEEE. With both
off, `det_math`'s digest on a console is the PC's (the engine probes check it); with them on, any float result that is
or passes through a subnormal (|x| < 1.2e-38) differs, in `det_math`'s `exp`, `log`, `pow` and `atan2` and in plain
arithmetic alike.

The Colab tool builds its own GameAssembly on the VM. The gate hands it the game's linked assemblies with
`--linked` and its `staged` files with `--upload-env` (Rubinite's FMOD events table: without it Colab's runs never
reach a boss either), both from the base side's cached GameAssembly (`keep` and `staged` in the runtime entry,
`colab_linked` names the linked folder), and the pack and routes from a worktree of the port at the port's commit
(`<worktrees>/<port>/gate-<commit>`) that nothing rebuilds. So a Colab run never reads the gate's `gate-src`
worktrees, which another gate may be resetting or rebuilding. The base side's GameAssembly is built here once when it
isn't cached. Rubinite's full tier on Colab: about 22 minutes with 2 jobs, most of it waiting for a VM; each route is
2 to 8 minutes, and the base side comes from the Colab tool's baseline cache when it has run before. The Colab tool reuses a port's `work/recovered/*/linked` only when Radical's own pipeline would
accept it: it runs `tools/recovered/build.py`'s record checks on that folder (the recover → repair → link chain, the
game pack digest, which covers the port's compat sources, rules and passes, and the SHA-256 of every linked DLL). A
stale `linked/` (a game update, or a change to the port's own code) is relinked from the first stale stage, or refused
with the reason when given with `--linked`. The gate's own kept copy has only its `link-provenance.json`, so it gets
that record's checks.

### The Vita GPU time estimate

Every local run also estimates each frame's PS Vita GPU time ([gpu-cost.md](gpu-cost.md)): the port's Cg programs
come from its game pack (`vita.cg_programs`), the program weights from a Vita build's `shader-cache.bin` (the local
config's `gate.gpu_cost.shaders.<game>`, else `<cache>/gpu-cost/<game>/shader-cache.bin`), and a game entry may add
`"gpu_cost": {"env": {...}, "budget_ms": 14}` (Rubinite's mask cameras' Vita sizes) or `"gpu_cost": false`. The report
gets a second table, "Estimated Vita GPU time": per route p50, p99 and max, the segments over budget (14 ms) with
their peaks, and the worst frame's top contributors; a warning for a candidate's new segment over budget or a p99 or
max up 10% and 1 ms. It never changes PASS, DIFF or FAIL: over budget is a suspect for a console run. What the
estimate is given is in the run cache's key, and a cached run keeps its `gpu-cost.tsv`.

## Tiers

| Tier | Covers | Time on a warm build cache, 2 jobs: base run / base cached |
|---|---|---|
| `tooling` | No game runs: the tool tests, and the Vita check when the change touches what goes into a GameAssembly ("Checks without game runs" above). | cached: seconds |
| `smoke` | One route per game. Rubinite runs EyesTree, T2D runs level 1. Local games without an explicit smoke route use their shortest fast route (otherwise their shortest route). | Measure locally. |
| `fast` | Rubinite: the title, the warp to BeastLevel and the fight's first 700 frames (`beast-3200`), and the warp and 600 frames of EyesTreeLevel (`eyes-tree-1500`). T2D: level 1 (menus, the opening, Desert Town, the pause menu; 3,100 frames, 6 shots). Each private port's check route. | about 30 s / 20 s |
| `full` | The tool tests and every game's Vita check. Rubinite: the fourteen boss win routes to the end (`RADICAL_FIXED_DT=50`, death frames checked against the port's table; the port's `docs/fights.md` lists every fight). T2D: level 1. Each private port's check route. | Rubinite's fourteen: about 6 / 3 minutes |

A cold cache adds the builds: radical.exe a minute or two when ccache already has its objects (another checkout built
the same code; [build.md](build.md)), 10 minutes or more when nothing is cached, Rubinite's GameAssembly about 12, a
private port's 3 to 5.

The estimates above cover the listed workloads. Cold builds, waiting on slots and extra local games can dominate wall time.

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
- `env`: the game's deterministic settings. Every run also gets hidden, null audio and `RADICAL_STATE_HASH=1`. A game needs no `RADICAL_AUDIO_CLOCK`: under `RADICAL_FIXED_DT` the null mixer already follows the frames.
- `traces`: log prefixes whose lines are compared in order (the first differing line gives the frame from its `f=`).
  `death`: the trace prefix whose first `dead=True` line is the boss's death frame.
- Routes: `tier` (space-separated `smoke`, `fast`, `full`. Assign one smoke route per game), `input` (`RADICAL_INPUT_SCRIPT`), `calls` (`RADICAL_TEST_CALLS`; the
  allowlist comes from its `RADICAL_TEST_CALLS_ALLOW="..."` comment, or `calls_allow`), `frames`, `shots`
  (`RADICAL_RENDER_SHOT` frames), `death` (the expected baseline), `expect` (a list of strings each run's trace
  lines must contain, each as a substring of one line, or the row FAILs: for a route that plays to a known end, such
  as `["MYGAME_TRACE done"]`; not checked on Colab), `args` (passed to the game after `--`; `{out}` is
  the run folder) and `shot_dirs` (more folders of PNGs under the run folder, for a game that writes its own shots).
- `colab`: true when the Colab tool's `run --ab` can run the game.
- `vita`: the game's Vita code path for the Vita check: `build` (run in the port worktree; `{python}` as above) and
  `build_env`. It builds the stages up to the dn2cpp armv7 transpile with the flags the port's Vita build uses, never
  `package` or `vpk`. Leave it out for a game without a Vita target.

A route must replay: runs of the same build must be identical, whenever and wherever they run. Check that with
`--replay N` once after adding it: it runs each route N times on the base side (no candidate) and compares every run
with the first; every row must PASS. Both sides of a local A/B use the same machine, so a route
that depends on something outside it (the wall clock, machine load, a file the game left behind) can agree with itself
within one gate and still move between gates; `--replay 3 --jobs 1` with something else loading the PC finds that.

```sh
python -I tools/gate/gate.py --replay 3 --tier full --games rubinite
```

## Local config

All optional (`docs/local-config.md`):

```json
"gate": {
  "cache": "<folder for built radical.exe and GameAssemblies>",
  "worktrees": "<folder for the gate's own worktrees>",
  "run_slots": 2,
  "base_cache": {"max_gb": 4, "max_days": 14, "verify": 0.1},
  "build_cache": {"max_gb": 20},
  "ports": {"rubinite": "<port checkout>"},
  "games": {"<private game>": {"...": "an entry as above"}}
}
```

Defaults: the cache is `%LOCALAPPDATA%\radical\gate-cache` (`~/.cache/radical/gate-cache` elsewhere); the worktrees go
in `<base>/worktrees/<repo>/gate-src` when checkouts live in `<base>/projects/`, else in the cache.

## Not yet

- Frame-time comparison: the gate reports correctness and the estimated Vita GPU time only; use `tools/frames.py` for
  PC timings.
