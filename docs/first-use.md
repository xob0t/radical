# First-use loads: recorded on a port's routes, loaded with the scene

A game loads much of its data the first time it needs it. A menu's first open does a `Resources.Load` of a
ScriptableObject and the sprites it names. An attack's sprite sheet loads the first time its animation reaches it,
and a prefab loads the first time it spawns. On the PS Vita each of these is a run of cold reads from the memory card
on a visible frame, tens to hundreds of milliseconds. A deterministic route makes the same first uses on every run, so
a port can know them before the game runs. Radical then loads them during the scene's own load, a frame that is
already a hitch behind the transition.

Code: `runtime/player/first_use.{h,cpp}` (the trace, the list, the preload and the read-ahead worker),
`runtime/serialize/prefetch.h` and `SerializedFile::prefetch_ranges` (objects' bytes read ahead), and
`render::texture_subst::prefetch_stored` (texture substitution texels read ahead). The tool is `tools/first_use.py`.

## Record

`RADICAL_FIRST_USE_TRACE=<file>` writes one line for each object loaded after a scene's own objects are in, and one
for each texture whose texels are read. A line has:

- the sequence number and the frame;
- the phase: `load` for the rest of the scene's load (Awake/OnEnable, RuntimeInitializeOnLoad, prewarm) and `run` for
  the game's frames after it;
- the scene, which is the last scene whose load began;
- the nesting depth (0 for a load the game or the engine asked for; more for the objects it brought with it);
- `obj`, `so` (a ScriptableObject: a MonoBehaviour with no GameObject) or `tex`, then the serialized file, path ID,
  class and serialized size;
- the time it took and the part of that spent reading files (`io_ms`, from the Vita's loader reads and the
  substitution pack's), then the name.

A scene file's own objects are never traced. Neither are objects the list's preload loads (phase `preload`).

## The list

```
python -I tools/first_use.py make <trace>... -o radical-first-use.txt
python -I tools/first_use.py audit <trace>... --min-ms 5 [--phases run]
```

Trace on a device that draws (Windows' D3D11, hidden). A texture's texels are traced when they are first read for
the device, and the null renderer (a device-less Linux or Colab run) draws nothing and never reads them, so its traces have no `tex`
rows and a list made from them would leave every texture's first read to a visible frame. `make` refuses such traces
(ones that load objects but read no texels) unless `--allow-no-textures`.

`make` merges the traces of a port's routes. It writes one line per scene, kind, file and path ID
(`scene \t obj|tex \t file \t path_id \t flags \t class \t size \t name`), in first-use order: the
earliest frame any trace used the item in, then that trace's order. The flags:

- `L`: a root (an object some trace loaded at depth 0) of a class whose load runs no managed code and reaches no
  object that does: Material, Texture2D, Mesh, Shader, TextAsset, PhysicsMaterial2D, AnimationClip, Cubemap,
  AnimatorController, MonoScript, Texture3D, Sprite, AnimatorOverrideController (`PRELOADABLE` in the tool,
  `preloadable_class` in the engine, which checks it again). Loaded ahead.
- `S`: any other root: a prefab's GameObject, a MonoBehaviour, a ScriptableObject. Their loads can run constructors,
  field initializers, `OnAfterDeserialize` or `OnEnable`, which may consume `Random` or touch statics and would see
  the game's state at another moment. A trace can't prove a load runs none, since objects already loaded never show
  as nested rows, so the class decides. On Rubinite's EyesTree route, `TalismanDataOverview` loaded at TitleMenu's
  load instead of at the warp moves the player by 0.002 at frame 1916. Such a root is never loaded ahead; only its
  bytes are read ahead.
- `P`: a texture every trace first used during the scene's own load. Objects like that aren't listed at all, because
  the load loads them itself and a second reader only queues behind it on the card. The texels of such a texture are
  still read ahead while the load decodes others. The preload leaves such a texture alone: a load that didn't use it
  isn't on the routes' path, and preloading it would only add to that load's frame.

The engine uses a line only if the data still has, at that file and path ID, an object of the recorded class and
serialized size (a Texture2D's size isn't compared: data staged with a substitution pack has its inline texels cut). Anything else (a list made for other data) is left to the game's own lazy load. The same traces
always give the same list. `audit` prints the top-level first uses of at least
`--min-ms` per scene, with their read time. On a console's trace that is the list of what the scene's first uses cost
there.

The port makes the list from its own routes and ships it with its data. The engine reads `RADICAL_FIRST_USE=<file>`, or
`<data>/radical-first-use.txt` when the data folder has one. `RADICAL_FIRST_USE=none` turns it off. Without a list
nothing changes.

## What a listed scene's load does

1. **When the load begins** (before the scene's own objects), a worker thread at low priority starts reading the
   listed bytes in list order, once the load has run 100 ms (a light load, a transition overlay's, is over by then and
   never shares the card with it): each object's serialized bytes, sorted and read as a few long reads (gaps up to 16 KiB
   are read through, each read at most 128 KiB), and each listed texture's stored texels from the substitution pack,
   checked against their SHA-256. The scene's own load runs alongside it. A loader read that falls inside a chunk
   read ahead is served from memory. A chunk whose objects have all been read stays at least 200 ms (the loader reads
   many objects twice in one load), then goes when room is needed. Objects and texels have queues and budgets of
   their own (objects: half of `RADICAL_FIRST_USE_MIB`, default 8 MiB, so 4; texels: all of it), counted in what is
   allocated: an object read with the gaps it reads through, a texture's stored bytes whole. Nothing is read while the
   C heap would have under 32 MiB free, and an object or texture larger than its whole budget is left to its load.
2. **At the end of the load** (after Awake/OnEnable and the scene's own prewarm), the `L` roots are loaded with
   `assets::load`, as the game would have loaded them. The preload takes at most as long as the scene's own load did,
   so a light load (a transition overlay's) stays light. Each stays loaded through `Resources.UnloadUnusedAssets` until
   its first use (`Object::preload_pinned`), or until its scene unloads. Fonts are left to the game. Then the
   listed textures are uploaded through `render::prewarm_objects_textures` as speculative roots: inside the
   speculative fast-memory budget (`can_prewarm_textures`), never spilled to LPDDR, and reclaimed first under pressure
   (#389). Objects stop loading when the C heap would drop under 32 MiB free.
3. **After the preload** the worker reads only what is still to load: the `S` roots and what they load, objects the
   time or the C heap held back, and textures the budget didn't upload. Objects and texels already read for those
   stay; other texels are freed. Their first use then only deserializes, or decodes (LZ4) and uploads, without touching
   the card.

Every scene load stops the last job: a listed scene's starts its own and frees what the last one read ahead, an
unlisted scene's only stops the reads. A read is published under its cache's lock and only while the job's
generation is current (`serialize::prefetch::generation()`), so a cancelled read leaves nothing behind.

Gameplay sees the same objects. Only the time the `L` classes load changes, and with it the instance IDs of assets
loaded later. Everything that can run game code still loads when the game asks for it.
