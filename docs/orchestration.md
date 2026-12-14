# Orchestration Tooling (`tools/orch/`)

Generic scripts for landing GitHub PRs (single or stacked) and running per-port visual surveys without manual worktree setup or ad-hoc comparison scripts. Neither tool embeds game names or local paths.

## `tools/orch/merge.py`

Inspect open PRs and safely land single PRs or PR stacks via `gh` and a scratch git worktree.

### Commands

On a checkout with [integration batches](gate.md#integration-batches), both landing commands check the shared
checkpoint before each merge into the stack or main. A blocked batch stops normal landings. For a reviewed
corrective PR, use `land --batch-fix <exact-blocked-sha>` alongside the usual PR head pin. Fetch main and run
`python -I tools/gate/batch.py --retry` afterwards. This exception is limited to single PRs.

- **Inspect open PRs:**
  ```
  python -I tools/orch/merge.py status <owner/repo> [--base main] [--json]
  ```
  Lists each open PR's number, head SHA, age, mergeability, stack status (`main` vs `stacked->#<parent>`), draft state, and title.

- **Land a single PR:**
  ```
  python -I tools/orch/merge.py land <owner/repo> <pr> <expected_head_sha> \
      [--checkout <main checkout>] [--test-cmd "<cmd>"] [--test-timeout <sec>] [--idle] [--dry-run]
  ```
  1. Reads live PR metadata via `gh pr view` and refuses if closed, draft (unless `--allow-draft`), targeting a non-main base, or if live `headRefOid` does not equal `<expected_head_sha>`.
  2. Force-fetches `+refs/pull/<pr>/head:refs/orch/pr-<pr>` and `+refs/heads/<base>:refs/orch/base` in `--checkout`, verifies the fetched PR commit matches `<expected_head_sha>`, and records the tested base SHA.
  3. Test-merges onto `refs/orch/base` in a detached scratch worktree; on conflict, prints every conflicted file and aborts cleanly.
  4. Runs each `--test-cmd` in the scratch worktree inside its own process group (with idle CPU priority when `--idle` is passed). On Windows `--test-cmd` runs via `shell=True` under `cmd.exe` (use `cmd.exe` syntax, not PowerShell); on POSIX it runs under `/bin/sh`. If `--test-timeout` expires or you press Ctrl-C, the entire process tree is killed (`taskkill /F /T` on Windows, `os.killpg` on POSIX) and the scratch worktree and temporary `refs/orch/*` refs are cleaned up.
  5. Checks `git ls-remote <remote> refs/heads/<base>` right before merging and aborts if `<base>` moved since step 2.
  6. Squash-merges via `gh pr merge <pr> --repo <owner/repo> --squash --match-head-commit <expected_head_sha>`.
  7. Fast-forwards `--checkout` if it is clean and on `<base>`. Any skip or post-merge error (wrong branch, dirty tree, fetch or fast-forward failure) reports `merged; fast-forward skipped (<reason>)` and exits `0` rather than failing after the PR has already landed.

- **Land a PR stack:**
  ```
  python -I tools/orch/merge.py land-stack <owner/repo> <parent_pr> <child_pr> [<child_pr> ...] \
      --expected-sha <pr>=<sha> ... [--unpinned] [--head-wait-timeout 60] \
      [--checkout <main checkout>] [--test-cmd "<cmd>"] [--test-timeout <sec>] [--idle] [--dry-run]
  ```
  1. Requires `--expected-sha <pr>=<40-char-sha>` for every PR in the stack (parent and all children) unless `--unpinned` is passed explicitly.
  2. Validates stack topology (`parent_pr` targets `<base>`; each child targets the head branch of an earlier PR in the list).
  3. Pre-flight fetches `+refs/heads/<base>:refs/orch/base` and every PR ref, simulates each child-into-parent merge layer in reverse order to record the expected git tree SHA for each layer, test-merges the combined stack onto `refs/orch/base`, and runs any `--test-cmd` before touching GitHub.
  4. Merges each child into its parent's branch with `--merge --match-head-commit` (deepest child first). After each child merge, polls with exponential backoff (up to `--head-wait-timeout`, default 60s) for the parent PR's `headRefOid` to advance, fetches the updated parent ref, and requires `^1 == old_parent_sha`, `^2 == child_sha`, and tree == pre-flight layer tree before continuing or squashing. This prevents an unexpected push to the parent branch mid-stack from landing unreviewed on `<base>`.
  5. Verifies via `git ls-remote` that `<base>` has not moved since pre-flight, then squashes `parent_pr` into `<base>` with `--squash --match-head-commit <verified_parent_sha>` and fast-forwards `--checkout` (reporting `merged; fast-forward skipped (<reason>)` and exiting `0` if fast-forward cannot complete).

  **Recovering from a partial `land-stack` failure:** if a child merge, head-update wait, parent verification, or final squash fails after one or more children have already merged, `land-stack` prints which child PRs merged and an exact resume command with the updated `--expected-sha` values. Rerunning that command verifies that each already-`MERGED` child's head commit is an ancestor of its expected parent's current head, skips those children, pre-flights the remaining layers against `<base>`, and finishes landing the stack. (If a head-wait timed out before GitHub updated the parent PR, wait for the parent head to advance and update its `--expected-sha` from `merge.py status` before rerunning.)

## `tools/orch/survey.py`

Runs a game port's scene survey sequentially, scores shots against a reference folder, reports deltas against a previous survey JSON, and renders a worst-N side-by-side contact sheet.

```
python -I tools/orch/survey.py --config <survey-config.json> --ref <reference dir> --out <output dir> \
    [--prev <prev/survey.json>] [--worst 10] [--dry-run] [--analyze-only]
```

### Behaviour

- Runs one `radical.exe` at a time at idle priority (`--no-idle` to disable), stripping inherited `RADICAL_*` environment variables from the parent shell before applying config/scene `env`, and always enforcing `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null`, `--frames <N>`, `--schemas`, and a fresh `--work <out>/runs/<scene>` per scene. `extra_args` cannot pass `--frames`, `--work`, or `--schemas`.
- Requires `game_assembly` (in config or `--game-assembly`) unless `--allow-shipped-assembly` is passed, to avoid launching shipped Steam binaries.
- Computes per-shot distance as **240×135 box-filter mean absolute RGB difference** (0..255 scale) against `<ref>/<shot.ref>` (falling back to `<ref>/index.json` by `(scene, radical_frame)`, then `<ref>/<scene>/shot-<frame>.png`).
- Parses `radical.log`, `icall-report.txt`, and `frames.tsv` (via `tools/frames.py`) for scene load frame, exceptions, filtered missing scripts, stubbed icalls, and frame work times.
- Writes `<out>/survey.json` and `<out>/worst-<N>.png` (side-by-side Radical vs reference tiles), and prints a Markdown summary table with per-scene deltas against `--prev`.

### Port Survey Config JSON

Each port keeps its own route files and supplies a JSON config pointing to them (relative paths resolve against `base_dir`, defaulting to the config file's directory):

```json
{
  "base_dir": "..",
  "game_env": "MY_GAME_DIR",
  "game_assembly": "work/recovered-build/x64/GameAssembly.dll",
  "il2cpp_data": "work/recovered-build/x64/Data/il2cpp_data",
  "fixed_dt": 50,
  "env": {
    "RADICAL_TEST_CALLS_ALLOW": "MyCompat.Trace.LoadLevel(i)"
  },
  "ignore_missing_scripts": ["KnownShippedMissingScript"],
  "defaults": {
    "frames": 2500,
    "timing_window": [1000, 2400]
  },
  "scenes": [
    {
      "name": "LevelOne",
      "frames": 4000,
      "script": "tools/routes/play.txt",
      "calls": "tools/routes/calls-LevelOne.txt",
      "timing_window": [2400, 3900],
      "shots": [
        {"frame": 1178, "ref": "LevelOne/landmark-load+250.png"},
        {"frame": 1500, "ref": "LevelOne/sv-1500.png"}
      ]
    }
  ]
}
```

String values inside `env` expand `{base}`, `{work}`, `{ref}`, and `{scene}`.

## Tests

```
python -I -m unittest discover -s tools/tests
```

`tools/tests/test_orch_merge.py` exercises `merge.py` against temporary local bare git repos and a mocked `gh` client (no GitHub access). `tools/tests/test_orch_survey.py` exercises `survey.py`'s distance metric, sequential invocation checks, delta reporting, contact sheet generation, `--analyze-only`, and `--dry-run`.
