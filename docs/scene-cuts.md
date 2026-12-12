# Scene cuts

Scenes often carry inactive objects that nothing can ever turn on: old copies of a level, a boss's unused segments,
prototypes, leftovers. They still cost load time and memory, from the scene's load to its unload, since every
GameObject and component is created and every script's fields are read. Rubinite's `PlagueRootLevel` has 115,945
objects, and 73,912 of them are such dead subtrees.

`tools/scene-cuts/scene_cuts.py` proves, ahead of time, which inactive subtrees are dead and writes the level files
without them. The engine needs nothing to load them: they are ordinary level files with fewer objects. A port opts in
with a rules file for its game's code, runs the tool in its build, and stages the cut files in place of the game's
(on the PS Vita) or points `RADICAL_DATA_OVERLAY` at them (on PC and in the gate).

## What is dead

An inactive GameObject R and everything under it is dead when all of these hold. The first three are proofs from the
data; the fourth is the port's review of its game's code. Wherever the proof can't see, it keeps: an unknown script,
an Animator something could re-controller, a site of the code no rule covers.

- **References.** No object outside the subtree references R or anything under it. Every object of the scene except
  the hierarchy's own links (GameObjects' component lists, Transforms' parent and children) is searched for local
  PPtrs: file id 0 and the path id of an object of the scene, at every 4-byte-aligned offset. A player build has no
  type trees for scripts, and Unity's serialization aligns every PPtr to 4 bytes, so a script's references are found
  without knowing its fields. Any match counts, so a value that happens to look like a PPtr only keeps more. R's entry
  in its parent's `m_Children` is the only reference that doesn't count. That covers script fields, UnityEvent targets
  (`SetActive(true)` calls included), timeline bindings and exposed references, particle sub-emitters, joints and the
  scene's settings objects.
- **Clips.** No Animator, legacy Animation or timeline that can play on an ancestor A of R has a clip that binds
  `m_IsActive` on R's path from A. A binding stores the CRC32 of its path, which is compared with R's path from each
  ancestor. An Animator's clips are every clip its controller or override controller reaches; a legacy Animation's,
  every clip it holds; a director's timeline clips count for every Animator the director references. The asset graph
  is followed through controllers and MonoBehaviour assets (timelines, tracks and playable assets) by the same PPtr
  search, so it can only find more clips than play. Every clip of the game counts for:
  - every ancestor, when the game's code adds Animators at run time (`adds_animators`), a swapper's scope is `scene`,
    or a helper's animation site is reached through a MonoBehaviour no swapper rule names;
  - every Animator in the hierarchy of an `own` swapper (its ancestors and descendants) and of each object it
    references, and theirs.
- **Names.** No sibling of R has R's name, so no lookup by name or path (`Transform.Find`, an Animator binding a path)
  finds another object without R.
- **The game's code**, as the port's rules say:
  - no hierarchy walker sits on R or an ancestor (`self_walkers`: classes whose code reaches the inactive objects
    under their own object: `GetChild`, `Transform.Find`, `childCount`, a `foreach` over a Transform,
    `GetComponent(s)InChildren` with `includeInactive`);
  - no ref walker sits there or references R or an ancestor, directly or through up to n references
    (`ref_walkers: {class: n}`: classes that walk below objects they are given);
  - no sibling-index user is a sibling of R (`sibling_index`), so no index shifts;
  - no class whose loading has effects beyond itself is under R (`keep_classes`: an `OnAfterDeserialize` or a
    constructor that registers somewhere, a singleton found with `FindObjectsOfTypeAll`), and no script the data
    names but no MonoScript resolves;
  - R isn't one of `keep_paths` (`"<level file>:<path from the root>"`), under one, or above one.

  A rule for a class covers every class deriving from it (the scan lists each MonoBehaviour's base classes).

  A PlayableDirector is a ref walker for its exposed references without any rule: a control track takes the
  particle systems and directors under its source object, inactive ones too.

The tool never reasons about what a walker's code does with what it finds; a class either walks (and keeps what it
can reach) or the port says why it can't reach or revive a cut object.

## The IL scan

Only the game's code knows which classes walk. `scan` builds `tools/scene-cuts/Walkers.cs` (the .NET Framework's
`csc`, C# 5, against Mono.Cecil 0.10, as the repair driver is) and lists every site in the given assemblies that a cut
can affect, one line each: kind, assembly, class, method, the API it calls, and what it is called on. The kinds:

| Kind | Sites |
|---|---|
| `walk` | `Transform.GetChild/Find/FindChild/childCount/GetEnumerator`, a Transform passed to `Cast`/`OfType`, `GetComponent(s)InChildren` whose `includeInactive` isn't the constant `false` |
| `sibling` | `Transform.GetSiblingIndex/SetSiblingIndex/SetAsFirstSibling/SetAsLastSibling` |
| `global` | `FindObjectsOfType`, `FindObjectOfType`, `FindObjectsByType`, `FindFirstObjectByType`, `FindAnyObjectByType` with inactive objects included; `Resources.FindObjectsOfTypeAll`; `Scene.GetRootGameObjects` |
| `animation` | what can make other clips act on an Animator or a GameObject: an Animator's controller set; an `AnimatorOverrideController` made or changed (`set_Item`, `ApplyOverrides`); `Animation.AddClip`/`RemoveClip`/`clip`; `AnimationClip.SampleAnimation`; a clip, controller or script playable or an animation output made or retargeted; `AnimationPlayableUtilities`; `AddComponent` of an Animator, Animation or PlayableDirector (or of a `Type`) |
| `binding` | what can change the objects a PlayableDirector's tracks act on: `SetGenericBinding`, `SetReferenceValue`, `ClearReferenceValue`, `ClearGenericBinding`, `playableAsset` set, `Play(asset)`, `RebuildGraph` |
| `load` | code that runs when an object loads, inactive or not: a MonoBehaviour's constructor (field initializers), its base constructors, and every constructor and method of the scanned assemblies they call, or its `OnAfterDeserialize`, that stores a static field, makes a `UnityEngine.Object`, or calls outside the scanned assemblies anything but the BCL, value types, math, curves and the name-to-id maps; the same for every `[Serializable]` object its serialized fields can hold (lists and arrays included) and every class a `[SerializeReference]` field can hold |

What a site is called on (`on`): `self` (this, this.transform, this.gameObject), `sfield:<name>` (a serialized field
of the class that no code but a constructor writes, so its value is the scene's), `field:<name>`, `getcomp:<on>`
(`GetComponent(s)`/`InChildren`/`InParent` on that), `static:`, `local`, `arg`, `call:<Type.method>` or `?`. A
`binding` site adds the bound value's static type (`value=Cinemachine.CinemachineBrain`). `type` lines list each
MonoBehaviour's base classes.

A site in a class that isn't a MonoBehaviour (a helper, a ScriptableObject, a static class) is reported for every
MonoBehaviour whose code can call it, through calls, overrides and interface implementations, delegates and the
compiler's iterator and lambda classes: class = that MonoBehaviour, API `via <Helper>:<API>`, `on` `via` (or
`via made` when the code constructs the helper too). A helper's site no MonoBehaviour reaches keeps its class and
gets `|unowned`.

`check <rules> <walkers.tsv>` lists every site the rules don't cover:
- `walk` by `self_walkers` or `ref_walkers`, `sibling` by `sibling_index`, `animation` by `animator_swappers`, `load`
  by `keep_classes`, each for the class or a base class, or `"via <Helper>"` for the helper's callers;
- `global`, `binding` and `|unowned` sites only by a `reviewed` entry (`"<kind> <class>"` or
  `"<kind> via <Helper>"`);
- an `own` swapper only when each of its sites acts on `self`, an `sfield`, or a `getcomp` of those; otherwise its
  scope must be `scene`.

It also warns about `reviewed` entries no site uses. `write` refuses to run while anything is uncovered, so a game
update that adds a site stops the port's build until someone reviews it.

## The rules file

```json
{
  "format": 2,
  "adds_animators": false,
  "animator_swappers": {"PlayerCore": "own"},
  "self_walkers": ["ObjectPooler", "I2.Loc.Localize", "Cinemachine.CinemachineFreeLook"],
  "ref_walkers": {"TitleMenu": 1, "ScrollController": 2},
  "sibling_index": ["TalismanFrame"],
  "keep_classes": ["I2.Loc.LanguageSource"],
  "keep_paths": [],
  "reviewed": {"walk via UnityEngine.UI.LayoutRebuilder": "drops components that aren't isActiveAndEnabled"}
}
```

Classes are full names (`Namespace.Class`, or `Class` without a namespace; a nested class goes by its outermost
class). `adds_animators` defaults to `true`, the safe answer: every ancestor then counts every clip in the game.

## Commands

```
python -I -B tools/scene-cuts/scene_cuts.py scan --csc <csc.exe> --cecil <Mono.Cecil.dll> --out walkers.tsv <dll>...
python -I -B tools/scene-cuts/scene_cuts.py check <rules.json> <walkers.tsv>
python -I -B tools/scene-cuts/scene_cuts.py report <Game_Data> --rules <rules.json> --walkers <walkers.tsv> [--scenes level23] [-v N]
python -I -B tools/scene-cuts/scene_cuts.py write <Game_Data> --rules <rules.json> --walkers <walkers.tsv> --out <dir> [--scenes ...]
```

`report -v N` lists the N biggest cut subtrees and the N biggest inactive ones kept, each with the reason and what
keeps it. `write` first removes `<dir>/files/` and `<dir>/scene-cuts.json`, so the folder holds exactly the files the
new manifest lists, then writes the cut level files to `<dir>/files/` and `<dir>/scene-cuts.json` (format 2): per file
the game file's size and SHA-256, the cut copy's, the object counts and the cut subtrees' paths; and `inputs`, the
SHA-256 of everything the proof read: this tool's two files, the rules, the scan, every serialized file of the data
folder, and what the caller adds (`write(..., extra_inputs=)`, the assemblies the scan read). `input_digests()` and
`stale_inputs()` let a stager check them before it uses the files; a port's build can skip a run whose inputs are
unchanged.

## The cut file

Serialized file format 22 (Unity 2022 and later). The kept objects keep their path ids, their bytes (a parent's
`m_Children` loses the cut child) and their order; the object table and the data are written again, and the data
keeps its offset. Since path ids don't change, nothing outside the level file needs to change. Each written file is
read back (`verify`): every kept object with its class and bytes, none of the cut ones, no hierarchy link to one, and
no 4-aligned local PPtr to any cut object's id in any kept object's bytes, the hierarchy's included. A scene with
prefab instances is left alone.

## Running cut files

- **PS Vita:** the port's stager sends the cut files in place of the game's level files.
- **PC and the gate:** `RADICAL_DATA_OVERLAY=<dir>` makes the asset database open `<dir>/<name>` in place of
  `<data>/<name>` for every file that exists there (`AssetDatabase::set_overlay_dir`). The log names each file taken
  from the overlay. The gate's registry stages a port's cut files as an optional `staged` entry, so a port build that
  makes none runs the game's own files.

## Behaviour

Cutting a dead subtree changes no game state, but it changes instance ids. Radical creates a scene's objects as it
follows the hierarchy from the first object of the file, so the objects after a cut one get other ids. The gate's
state hash, keyed by instance id, then differs from the first frame of the first cut scene even though every object
is where it was. To compare a run on cut files with one on the game's files, key the hash by path instead:
`RADICAL_STATE_HASH_KEY=path` ([run-harness.md](run-harness.md), "State hash"). It identifies each entry by its
GameObject's path from the root and tells entries with the same path apart by their values.

Rubinite (2026-12-12, Steam build 27284952, its rules in the port's `tools/scene_cuts/rules.json`): 166,943 of 617,863
objects in 48 level files; `PlagueRootLevel` 115,945 to 42,033, the hub (`NamelessChurch`) 64,153 to 47,523,
`MirrorRoom` 53,332 to 33,283. On PC the whole `plague-root-win` route (8,000 frames) plays the same on both: the trace
lines, every screenshot byte for byte, and the path-keyed state hash on every frame.

On the PS Vita (one console, the same VPK, only the staged level files changed, two runs each, `RubFightBench` warp,
real time): `PlagueRootLevel` loads in 13.96 / 13.75 s instead of 44.27 / 44.58 s (Unity 2018.2's own Vita port of the
game: 28.8 s), its C heap peaks at 80.0 / 75.6 MiB instead of 90.0 / 89.8, and its fight runs at 57.9 / 57.9 fps
(p99 23.1 ms) instead of 57.5 / 57.7 (p99 34.8 / 34.3). `WitchLevel` loads in 15.2 / 15.4 s instead of 16.3 / 16.3;
`BeastLevel`, with 485 objects cut, is unchanged (11.1 / 11.0 s against 11.3 / 10.9).
