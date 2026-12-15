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

`RADICAL_FIRST_USE_TRACE=<file>` writes one line for each object loaded after a scene's own objects are in, one for
each texture whose texels are read, and, from then on, one for each of these:

- `var`: a shader variant made for its first draw (the shader object, the pass of its active subshader as the size,
  and `vs`/`ps` and the variant's keywords as the name). On the Vita, making a variant reads its part of the shader's
  program blob from the card: a whole compressed segment, hundreds of KiB for a shader with many variants. A
  material made or re-keyworded at run time (a hit-stop overlay's distortion, a post-process keyword turned on for a
  hit) gets its variant on its first draw, after the scene's shader warm-up.
- `bank`: an audio bank's first open (`audio::create_fsb5_clip`, an FMOD port's first clip from that bank): the
  bank's path under StreamingAssets as the file and its sound count as the size. The first open reads the bank's RIFF
  chunk headers and its FSB5 header table, seven small reads with two cold seeks: 7–37 ms on the Vita's main thread, 4–12
  ms of it reading, once a run. A bank isn't a Unity object, so the row names it by its path. Banks outside StreamingAssets aren't traced (their
  reads are `io` rows).
- `io`: a read of the loader's files on the main thread that no traced load accounts for (the file, the offset as the
  path ID, the bytes as the size). The list can't name these; `lazy` (below) shows them.

A line has:

- the sequence number and the frame;
- the phase: `load` for the rest of the scene's load (Awake/OnEnable, RuntimeInitializeOnLoad, prewarm) and `run` for
  the game's frames after it;
- the scene, which is the last scene whose load began;
- the nesting depth (0 for a load the game or the engine asked for; more for the objects it brought with it);
- `obj`, `so` (a ScriptableObject: a MonoBehaviour with no GameObject), `tex`, `var`, `bank` or `io`, then the
  serialized file, path ID, class and serialized size;
- the time it took and the part of that spent reading files (`io_ms`, from the loader's reads and the substitution
  pack's), then the name.

A scene file's own objects are never traced. Neither are objects the list's preload loads (phase `preload`). The game's
frames' lines are written through at once (a run that ends in the game's own quit keeps them).

## The list

```
python -I tools/first_use.py make <trace>... -o radical-first-use.txt
python -I tools/first_use.py audit <trace>... --min-ms 5 [--phases run]
python -I tools/first_use.py lazy <trace>... [--after FRAME] [--scene NAME] [--fail]
```

Trace on a device that draws (Windows' D3D11, hidden). A texture's texels are traced when they are first read for
the device, and the null renderer (a device-less Linux or Colab run) draws nothing and never reads them, so its traces have no `tex`
rows and a list made from them would leave every texture's first read to a visible frame. `make` refuses such traces
(ones that load objects but read no texels) unless `--allow-no-textures`.

Merge traces made on the device the list is for too (a console's, `RADICAL_FIRST_USE_TRACE` on its runs): what only
that device does is in them and nowhere else. A port's Vita-only cuts make materials and variants the PC never draws,
and a texture the PC's load uploads but the Vita's prewarm leaves out (its fast-memory budget) is a load-phase row on
PC and a run-phase one on the console, so the merge doesn't count it as the load's own (`P`, below). A device trace
made with a list in effect has only what that list missed; the merge is a union, so that is enough.

`make` merges the traces of a port's routes. It writes one line per scene, kind, file and path ID
(`scene \t obj|tex|var|bank \t file \t path_id \t flags \t class \t size \t name`), in first-use order: the
earliest frame any trace used the item in, then that trace's order. A `var` line is one per shader,
pass, stage and keywords: the size column is the pass, the name the stage and keywords, whole. A `bank` line is one
per bank (`L`, path ID and class 0). `io` rows aren't listed. The flags:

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
  may be on another path. If this scene queued it for prewarm but the upload budget left it out, the worker
  keeps its read-ahead eligible after the load under the usual memory limits. This avoids dropping the bytes
  just before an animation first draws the texture.

The engine uses a line only if the data still has, at that file and path ID, an object of the recorded class and
serialized size (a Texture2D's size isn't compared: data staged with a substitution pack has its inline texels cut). Anything else (a list made for other data) is left to the game's own lazy load. The same traces
always give the same list. `audit` prints the top-level first uses of at least
`--min-ms` per scene, with their read time. On a console's trace that is the list of what the scene's first uses cost
there. `lazy` prints every storage read in the game's frames (phase `run`, past `--after`): top-level loads and texel
reads that read files, variants made, banks opened, and `io` rows. Run with the list, it is what the list still leaves to a visible
frame; `--fail` exits 1 when there is any.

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
2. **At the end of the load** (after Awake/OnEnable and the scene's own prewarm), the listed audio banks are opened
   first (`audio::preopen_fsb5_bank`): their chunk headers and FSB5 header tables are read and kept in the cache the
   game's clips use, as the game's first clip from each would have. No sound data is read; a bank the game opened
   already costs nothing, and a bank stays open for the run, as it did once the game had opened it. The header table
   is 100–170 bytes a sound (Rubinite's fights: 6–34 KiB). Then the `L` roots are loaded with
   `assets::load`, as the game would have loaded them. The preload takes at most as long as the scene's own load did,
   so a light load (a transition overlay's) stays light. Each stays loaded through `Resources.UnloadUnusedAssets` until
   its first use (`Object::preload_pinned`), or until its scene unloads. Fonts are left to the game. Then the
   listed textures are uploaded through `render::prewarm_objects_textures` as speculative roots: inside the
   speculative fast-memory budget (`can_prewarm_textures`), never spilled to LPDDR, and reclaimed first under pressure
   (#389). Objects stop loading when the C heap would drop under 32 MiB free. Last, the listed variants are made
   (`render::warm_variant`), grouped by shader so each shader's blob segment is read and decompressed once: on the
   Vita only those whose Cg program is in the precompiled cache, or that have none (they draw nothing, and nothing is
   compiled for them), never a run-time compile. This runs after the scene's own shader warm-up, which makes the
   variants of the materials loaded by then: a material the preload loaded, or one the game makes later, has its
   variant made here.
3. **After the preload** the worker reads only what is still to load: the `S` roots and what they load, objects the
   time or the C heap held back, and textures the budget didn't upload. Objects and texels already read for those
   stay; other texels are freed. Their first use then only deserializes, or decodes (LZ4) and uploads, without touching
   the card. Textures of 256 KiB of texels or more are also decoded and laid out for the device on the worker, up to a
   budget of their own ([texture-subst.md](texture-subst.md), "Staging ahead of first use"): their first use only
   copies them into device memory. When the reads are done, the worker stages the ones the budget left as stored bytes,
   in list order, as first uses free room.

Every scene load stops the last job: a listed scene's starts its own and frees what the last one read ahead, an
unlisted scene's only stops the reads. A read is published under its cache's lock and only while the job's
generation is current (`serialize::prefetch::generation()`), so a cancelled read leaves nothing behind.

Gameplay sees the same objects. Only the time the `L` classes load changes, and with it the instance IDs of assets
loaded later. Everything that can run game code still loads when the game asks for it.
