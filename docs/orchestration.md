# Orchestration Tooling (`tools/orch/`)

Generic scripts for landing GitHub PRs (single or stacked) and running per-port visual surveys without manual worktree setup or ad-hoc comparison scripts. Neither tool embeds game names or local paths.

## `tools/orch/merge.py`

Inspect open PRs and safely land single PRs or PR stacks via `gh` and a scratch git worktree.

### Commands

- **Inspect open PRs:**
  ```
  python -I tools/orch/merge.py status <owner/repo> [--base main] [--json]
  ```
  Lists each open PR's number, head SHA, age, mergeability, stack status (`main` vs `stacked->#<parent>`), draft state, and title.

- **Land a single PR:**
  ```
  python -I tools/orch/merge.py land <owner/repo> <pr> <expected_head_sha> \
      [--checkout <main checkout>] [--test-cmd "<cmd>"] [--idle] [--dry-run]
  ```
  1. Reads live PR metadata via `gh pr view` and refuses if closed, draft (unless `--allow-draft`), targeting a non-main base, or if live `headRefOid` does not equal `<expected_head_sha>`.
  2. Force-fetches `+refs/pull/<pr>/head` and `origin/main` in `--checkout` and verifies the fetched commit matches `<expected_head_sha>`.
  3. Test-merges onto `origin/main` in a detached scratch worktree; on conflict, prints every conflicted file and aborts cleanly.
  4. Runs each `--test-cmd` in the scratch worktree (with idle CPU priority when `--idle` is passed).
  5. Squash-merges via `gh pr merge <pr> --repo <owner/repo> --squash --match-head-commit <expected_head_sha>`.
  6. Fast-forwards `--checkout` if it is clean and on `main` (otherwise logs why fast-forward was skipped).

- **Land a PR stack:**
  ```
  python -I tools/orch/merge.py land-stack <owner/repo> <parent_pr> <child_pr> [<child_pr> ...] \
      [--expected-sha <pr>=<sha>] [--checkout <main checkout>] [--test-cmd "<cmd>"] [--idle] [--dry-run]
  ```
  Validates stack topology (`parent_pr` targets `main`; each child targets the head branch of an earlier PR in the list), pre-flight test-merges the entire stack onto `origin/main` (plus optional `--test-cmd`) in a scratch worktree before touching GitHub, then merges each child into its parent's branch with `--merge --match-head-commit` (deepest child first, waiting for each parent branch's `headRefOid` to advance) and finally squashes `parent_pr` into `main` with `--squash`. This order avoids add/add conflicts after squash merges.

## `tools/orch/survey.py`

Runs a game port's scene survey sequentially, scores shots against a reference folder, reports deltas against a previous survey JSON, and renders a worst-N side-by-side contact sheet.

```
python -I tools/orch/survey.py --config <survey-config.json> --ref <reference dir> --out <output dir> \
    [--prev <prev/survey.json>] [--worst 10] [--dry-run] [--analyze-only]
```

### Behaviour

- Runs one `radical.exe` at a time at idle priority (`--no-idle` to disable), always enforcing `RADICAL_WINDOW=hidden`, `RADICAL_AUDIO=null`, `--frames <N>`, `--schemas`, and a fresh `--work <out>/runs/<scene>` per scene.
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
  "game_assembly": "work/recovered/x64/GameAssembly.dll",
  "il2cpp_data": "work/recovered/x64/il2cpp_data",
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
