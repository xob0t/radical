# Scene cuts

`tools/scene-cuts/scene_cuts.py` (API `scene_cuts: 1`, rules & manifest format 2) proves which inactive subtrees in Unity format-22 level files can never be activated and strips them offline to cut load time and memory without engine changes.

## Proof criteria

An inactive GameObject `R` and its subtree are cut only if all hold (anything uncertain is kept):
1. **No external references:** No 4-byte-aligned local PPtr `(file_id=0, path_id)` in any object outside the subtree points into it (except `R` in its parent's `m_Children`).
2. **No `m_IsActive` animation clip:** No Animator, legacy Animation, or PlayableDirector timeline reachable on an ancestor binds `m_IsActive` on `R`'s path (CRC32-checked; `adds_animators` or `scene`-scoped swappers check all clips).
3. **Unique sibling name:** No sibling shares `R`'s name (preserves `Transform.Find` and path bindings).
4. **Reviewed game code (`rules.json`):** No `self_walkers` on `R`/ancestors, no `ref_walkers` within `n` refs (PlayableDirector is automatically a ref walker for exposed refs), no `sibling_index` sibling, no `keep_classes` or unresolved script under `R`, and not on/above/below `keep_paths`. Rules cover derived classes.

## IL scan (`Walkers.cs`) & rules

`scan` compiles `tools/scene-cuts/Walkers.cs` (C# 5, Mono.Cecil 0.10) and emits call sites across kinds `walk`, `sibling`, `global`, `animation`, `binding`, and `load` (propagated from helper classes to calling MonoBehaviours as `via <Helper>`). `check` enforces every site is covered by `rules.json` (`write` refuses to run with uncovered sites):

```json
{
  "format": 2,
  "adds_animators": false,
  "animator_swappers": {"PlayerCore": "own"},
  "self_walkers": ["ObjectPooler"],
  "ref_walkers": {"TitleMenu": 1},
  "sibling_index": ["TalismanFrame"],
  "keep_classes": ["I2.Loc.LanguageSource"],
  "keep_paths": [],
  "reviewed": {"walk via UnityEngine.UI.LayoutRebuilder": "drops inactive components"}
}
```

## Commands

```sh
python -I -B tools/scene-cuts/scene_cuts.py scan --csc <csc.exe> --cecil <Mono.Cecil.dll> --out walkers.tsv <dll>...
python -I -B tools/scene-cuts/scene_cuts.py check <rules.json> <walkers.tsv>
python -I -B tools/scene-cuts/scene_cuts.py report <Game_Data> --rules <rules.json> --walkers <walkers.tsv> [--scenes level23] [-v N]
python -I -B tools/scene-cuts/scene_cuts.py write <Game_Data> --rules <rules.json> --walkers <walkers.tsv> --out <dir> [--scenes ...]
```

`write` emits cut level files to `<dir>/files/` and `scene-cuts.json` (format 2, recording input digests for `input_digests()`/`stale_inputs()`), preserving kept objects' path IDs, bytes, and data offset, then re-reads and verifies zero dangling links or PPtrs. Scenes with prefab instances are skipped.

## Running & verifying

- **Vita:** Stage cut files in place of the game's level files.
- **PC / Gate:** Set `RADICAL_DATA_OVERLAY=<dir>` (`AssetDatabase::set_overlay_dir`).
- Because removing objects shifts runtime instance IDs, compare cut vs uncut runs with `RADICAL_STATE_HASH_KEY=path` ([run-harness.md](run-harness.md#state-hash)).
