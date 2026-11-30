# Texture substitution

Some games decode big texture atlases at start and keep them. A few 4096² PNGs held as RGBA32 take hundreds of MiB, more than the PS Vita has. A game port can cut the frames the game draws out of those atlases at build time and pack them into small pages. Radical then serves the game from the pages without changing the game's code. This page covers the engine's side. A game's own layout and figures live in its port (for T2D: `xob0t/t2d-radical`, `docs/atlas-repack.md`).

## What the port gives the engine

The port gives a **texture pack**: one manifest and the page files next to it. The manifest is format 4 of `runtime/render/texture_pack_manifest.h`. It holds:

- Each **source** texture it replaces. A source is identified by the SHA-256 and size of the encoded bytes the game hands to `ImageConversion.LoadImage`. The record also gives the size the source decodes to (powers of two), and what its pages' borders hold past the source's edge (`Edge`: nothing, Clamp's texels or Repeat's).
- Each source's **frames**: a rect in the source, the page that holds it, and a **border**, the number of texels of the source's own neighbours the page holds around the rect.
- Each **page**: its file name (next to the manifest), its size (powers of two, at most 4096, which every backend can make), its texel format, its byte count and its SHA-256.
- The **passes** the port declares. Each names the game's own vertex and fragment programs by SHA-256 (DXBC), and the Cg programs Radical runs for them on GXM by their **Cg digests** (all zero: not declared for GXM). A declaration says one or both of:
  - `kSamplesUV0`, which covers every use of `_MainTex` and of the mesh's uv0 in the pass:
    - the fragment program reads `_MainTex` only by sampling it once, with `_MainTex`'s own sampler, at an interpolant the vertex program writes from its TEXCOORD0 input. That is the mesh's uv0 as it is, or uv0 through `_MainTex_ST`, which the engine requires the GPU to get as (1, 1, 0, 0);
    - uv0 reaches nothing else: no other output of the vertex program (position, colour, another interpolant) depends on it, the fragment program uses that interpolant only for that sample, and no other texture is sampled at it;
    - the output depends on `_MainTex` only through that sample.
  - `kZeroIndependent`: the output doesn't depend on `_MainTex` while the named property is 0 in the given components.

  `radical --probe programs` lists a game's programs (`programs.tsv` in the run folder; `RADICAL_PROGRAMS_SHADERS=<name>,...` narrows it): the DXBC's SHA-256 and the Cg digests, on every target.

- The **page groups**: named sets of pages the port expects to be drawn close together in time, such as the pages of one set of scenes. The first draw from a page of a group has the engine read the group's other pages ahead ("Loading ahead", below). A page may be in several groups, or in none. Groups change only when a page's bytes are read, never which bytes are drawn.

Format 3 is format 4 without groups (its header has no group count), and is still read, as a pack with no groups: nothing is read ahead. `tools/api.json`'s `texture_pack` is the newest format the engine reads (4), so a port that writes format 4 can refuse an older Radical.

**Why the Cg digests.** On the Vita no DXBC runs. Each pass runs a Cg port from `runtime/render/vita_programs.cpp`, chosen by shader name and pass, compiled with the variant's keywords and `HAS_<name>` defines from the reflection data (`render/program_source.cpp`). A port that samples differently from the game's program would still match a declaration made for the DXBC. So a declaration names, beside the DXBC, the program GXM actually runs: `cg_program_digest` is SHA-256 of a schema tag, the stage's profile, SceShaccCg's compile options (`kCgCompileOptions`; the compiler refuses to compile if its own options differ), the port's source, the defines, and the binding layout (every constant's name, slot, offset and size, and every texture's name, slot and sampler slot). That is everything the console's compiler is given and everything the renderer binds by. The other choice, a table in Radical of which built-in Cg ports are equivalent to which DXBC programs, would have Radical vouch for a game's programs, and its table would name them. With the digest, the port makes the claim about both programs, as it does for the DXBC, and any change to a port, its defines or its bindings changes the digest. Old declarations then stop matching, and the draws decode their source until the port checks the new program and pins it. The digest is computed on every target from the same inputs, so the port's build reads it on PC. On PC the DXBC is what runs, and the Cg digests aren't consulted.

**Why pages are tori.** A frame is in its page at its place in the source modulo the page's size, `(x mod page width, y mod page height)`, and the page is sampled with Repeat. Page sides divide source sides, so a source UV `u` is `u × (source width / page width)` in the page, and that factor is a power of two. Multiplying a float by a power of two is exact. The GPU's interpolation and texel addressing are linear, so they give the page coordinate the same bits the source coordinate gets, scaled. The page draw therefore reads the very texels the source draw would, with the very bilinear weights, at any scale, rotation or flip. An earlier layout put frames anywhere and moved UVs by an offset. There, the page and the source rounded sample positions differently near texel edges, and 47 of 48 scaled or rotated comparisons on T2D's pack differed, by up to 255 in a channel. Of the differing pixels in pack 0's ×1.37 run, 193 of 200 read a neighbouring texel and 7 read the padding. The border covers samples whose filter footprint reaches just past a frame: point sampling a texel's width, bilinear half of one.

Page texels are in the layout the device uploads as it is, with rows running bottom first, as Texture2D keeps them:

- **RGBA 4444:** one little-endian u16 per texel, in GXM's `U4U4U4U4_ABGR` order (R in bits 0-3, A in 12-15). On the Vita it is uploaded as it is (`Format::RGBA4`). On PC, D3D11 has no matching format, so each nibble n is expanded at load to n × 17, the value the GPU reads.
- **RGBA8:** bytes R G B A. Exact.

The parser checks every count against what is left of the file, and against caps, before it allocates anything for it. The caps are 4,096 sources, 65,535 pages, 1,024 passes and 2 Mi frames, plus the size of the frame index it will build (cells and entries). It refuses:
- zero sizes, sides that aren't powers of two, pages over 4096 (so no page read takes more than 64 MiB) and sources over 16384;
- page names that aren't plain file names;
- frames outside their source, or bigger than their page;
- pages bigger than a source with frames in them;
- borders over 16;
- unknown kinds, masks or property names in pass declarations;
- two sources with one digest, two declarations of one pair of programs;
- groups with no pages, more pages than the pack, a page that isn't there, pages not strictly increasing (so none twice), or a name that isn't 1 to 64 of `[A-Za-z0-9_.:,+-]`; more than 65,535 groups, or more than 2^20 page indices in all;
- trailing bytes;
- formats 1 and 2 (2's declarations had no Cg digests and a weaker `kSamplesUV0`), and formats newer than 4.

The tests are in `tests/core/texture_pack_manifest_test.cpp`.

## Running with one

```
radical.exe --game <game> --frames N --texture-pack <manifest> [--texture-budget <MiB>]
```

`RADICAL_TEXTURE_PACK` and `RADICAL_TEXTURE_BUDGET` set the same when the options aren't given. `RADICAL_TEXTURE_PRELOAD=<MiB>` is the memory the loader thread may hold for pages it reads ahead (default 32, `texture_pack::kDefaultPreloadBytes`; 0 turns loading ahead off). `RADICAL_TEXTURE_PACK_TRACE=1` logs every page load: the frame, the page, its time, and whether it was read on the main thread or prepared ahead. A relative manifest path is resolved against the launch directory, as `--game` is. With no budget given, pages have no cap (`texture_pack::kNoBudget`). `--texture-budget 0` is a cache of no capacity: a page is loaded for the draws that need it and goes as soon as nothing pending needs it. Sizes are whole MiB, range-checked before they become bytes (`render/texture_budget.h`).

On the Vita, the game host opens the pack the game pack's `vita.texture_pack` names, with a budget from free CDRAM by default ([vita-game.md](vita-game.md), "The texture pack"). It can be given the manifest's SHA-256 too (`OpenOptions::manifest_sha256`), and then opens only that version.

Every host writes `frames.tsv` beside the icall report: per frame, the pages resident and in flight, the pages drawn, loads, evictions, waits and their time, and loading ahead's figures: loads read on the main thread and loads of pages prepared ahead, the worker's pages and time, and pages it prepared that no draw took ([vita-game.md](vita-game.md)).

## What the engine does

All of it is in `runtime/render/texture_pack.{h,cpp}`, with the draw-side rules in `runtime/render/renderer.cpp` ("texture packs: which draws may leave the stand-in").

### Stand-ins

- **LoadImage** on bytes whose size and SHA-256 are a source's decodes nothing. The texture becomes the source's **stand-in**: the size, format and mip count LoadImage would have given it, but no pixels and no device texture. The metadata is set by the same function an ordinary LoadImage uses (`Texture2D::set_loaded_image`), so a texture created with mips keeps them.
- The texture is changed only once the bytes are known to be a source. A LoadImage that fails on a stand-in leaves it as it was.
- A stand-in keeps no copy of the encoded bytes. The engine finds the persistent TextAsset that holds them and rereads them from it if a fallback needs them. Bytes that are in no persistent TextAsset are decoded as usual instead.
- Anything that reaches a stand-in's texels other than an equivalent page draw **materializes** it: its source is decoded into it, as the game would have had it, and it is an ordinary texture from then on. That covers GL, Blit, another texture slot and every fallback below. Each source logs this once.

### Draws

Whether a pass samples `_MainTex` at the mesh's UVs can't be shown in general from its programs or from test draws. A pass may sample elsewhere for other uniforms, vertex colours, textures or matrices than a test used, and a draw that seems not to depend on the texture at one value may depend on it at another. So nothing is decided by drawing: the port, which knows its shaders, declares them. A mesh draw whose `_MainTex` is a stand-in goes to a page when, for every pass the draw runs that binds the stand-in:

1. **The reflection data agrees.**
   - The pass binds the stand-in only as `_MainTex`, in the fragment program, which has no inline samplers.
   - `_MainTex` has a sampler register of its own: no other binding of the program shares it, or shares its texture register. The sampler set last for a shared register would be the other binding's, and on D3D11 the page would then be read with another texture's filter and wrap.
   - Neither program reads `_MainTex_TexelSize`.
   - Every `_MainTex_ST` the programs read is (1, 1, 0, 0) as the GPU gets it. The check writes the constant with the code that fills the constant buffers at submission, so it resolves it the same way. An explicit `_MainTex_ST` in a MaterialPropertyBlock, the material or the globals wins over the texture's own scale and offset, there as here. A declared `kZeroIndependent` property is read the same way.
2. **The port declared the pass `kSamplesUV0`**, by the SHA-256 of the variant's two programs. On GXM the declaration must also name, by their Cg digests, the two Cg programs that run for them.
3. **The mapping** (`texture_pack::map`) finds a frame for the draw:
   - It reads the UVs of the vertices the drawn submeshes use. Every sample interpolates them with weights in 0..1, so the samples lie within their bounds.
   - It finds the texels the stand-in's sampler can reach there. Point sampling reaches `floor(p)`; bilinear reaches `floor(p − ½)` and the next one, with a margin of 1/64 texel for the GPU's sub-texel rounding. With Repeat, the bounds' centre is first moved into 0..1 by whole units.
   - Those texels must lie in one frame and its border. Past the source's edge they must also be what the border holds there: Repeat's texels with `kEdgeRepeat`, Clamp's with `kEdgeClamp`.
   - The stand-in must have no mips (pages have none), and no anisotropy beyond point sampling.
   - uv0 must be float or half, with two to four components.
4. The draw then uses a **copy of the mesh** whose uv0 is scaled into the page, and binds the page for `_MainTex` with the stand-in's filter and Repeat.
   - Only the passes that bind `_MainTex` draw the copy. Every other pass of the draw draws the mesh as it is, so a pass that reads uv0 for another texture, or for anything else, sees the mesh's own values. Within a declared pass, `kSamplesUV0` says uv0 reaches nothing but the `_MainTex` sample.
   - The copy keeps every other component of uv0 (z and w) and every other channel as it is. Half components are copied as floats, which hold the same values.
   - The draw's properties are not changed, so values derived from the texture (`_MainTex_TexelSize`) stay the original's.

A draw that can't go to a page has two ways out:

- **Declared independent.** Every pass that binds the stand-in may be declared `kZeroIndependent`, with a program that reads the declared property, and the value the draw gives it may be 0 in every declared component (an unset property reads 0, as it does on the GPU). Then the draw is made without the stand-in's texels. An example is T2D's `BitmapData.fillRect`, drawn with a colour multiplier of 0.
- **Otherwise the stand-in materializes**, and the draw uses the source mesh and the decoded source.

### Queues, copies and edits

- Camera-queue draws (`Graphics.DrawMesh`) are resolved when each camera draws them, as Unity reads a material's texture then. The queue keeps what was queued. Each camera's resolved draws hold their own mesh copies (shared pointers), so a copy lives as long as any draw still needs it, across cameras.
- Copies are cached per (mesh, revision, source, submesh, sampler). `Mesh::revision()` changes, to a value no mesh has had before, on every change of vertices, indices, base vertex, submeshes or bounds. A stale copy is never used, even when a freed mesh's address is reused.
- Sorting uses the queued mesh's own bounds.

### Pages and the budget

- **The pack's folder is pinned.** `open` opens the manifest's folder once, and the manifest and every page are read through it (`render/texture_pack_file.h`, `PackFolder`). The path isn't looked up again while the pack is open.
  - On Windows the folder's handle is opened without `FILE_SHARE_DELETE`, so the folder can't be renamed or removed while it is open. Each file is opened relative to the handle (`NtCreateFile` with `RootDirectory`).
  - POSIX hosts use `openat` relative to the folder's descriptor.
  - The Vita has no relative opens: files are opened by the folder's path. A console's file systems have no links, but Vita3K's `ux0:` is a host folder whose links it follows on every open, so a folder published by switching a link isn't pinned there. A host on the Vita is given a folder that never changes (a version's own folder) and the manifest's SHA-256 (`OpenOptions::manifest_sha256`): another version's manifest isn't opened, and every page is checked against the manifest that was.
- A page is read at its first draw. It must be a regular file right in the pack's folder: a symbolic link, a junction or another reparse point, a folder or a device is refused without following it. Its type and size are checked on the open handle (on the Vita, `sceIoGetstatByFd` on the descriptor) it is then read from, before anything is read or hashed. Its SHA-256 is checked against the manifest every time it is read, before it is used, and then it is uploaded.
- The device texture is made before the file is read, so a load with no device memory reads nothing.
- **A page is marked unusable only for its integrity:** missing, not a regular file, the wrong size, a failed read, the wrong SHA-256, or bigger than the device can make. Its draws fall back to the source mesh and the source texture (materialized), for good.
- **No memory is not damage.** A page whose device texture can't be made (after everything that may go has gone, and one more try), or whose bytes have no CPU memory, isn't tried again in that frame, and is tried again from the next frame (`trim`). Each of that frame's draws from it is drawn from the source mesh and a **fallback**: the source decoded into a device texture of its own for that frame's draws, freed at the frame's end (`texture_pack::fallback`). The stand-in stays a stand-in. If the fallback has no memory either, those draws get the shader's default texture, as an ordinary texture's draws do when its device texture can't be made, and the next frame tries both again.
- **Ordinary textures retry too.** `Texture2D::gpu` keeps the texture's pending upload until its pixels are on the device. With no device, or no memory for its device texture now, the next use tries again. Before, it gave up at the first failure, and later draws got the default texture.
- Materializing a stand-in whose decode has no CPU memory leaves it a stand-in, and the next use tries again.
- **Fast memory only** (`OpenOptions::pages_fast_memory_only`, the Vita host's auto budget). Pages are made `gfx::TextureDesc::fast_memory_only`, which on GXM means CDRAM or nothing: a page that finds none is a page with no device memory (above), not a page in LPDDR.
- **Other allocations come first.** While a pack is open it is gfx's reclaim handler (`gfx::set_reclaim_handler`, `texture_pack::open`). A backend that has no memory for a texture or render target, an injected failure included, asks it for the bytes before it gives up or (GXM) goes to LPDDR, and tries again while something comes back. The pack evicts pages that may go, least recently drawn first: none pinned, none the work in progress uses (`Device::fence_waitable`). It does so until what they and the frees in flight give back covers the request, then waits for the fences the device can finish now. The pack's own loads and fallbacks don't reclaim from it: they make room by the budget's rules. The run line counts the reclaims, the pages they evicted and the bytes that came back.
- **The budget** (`--texture-budget`) counts what the backend allocated for the pages (`Device::texture_memory`). On GXM that includes linear textures' rows padded to 8 texels and the heap's granules. On PC, RGBA 4444 pages are expanded, so they count 4 bytes a texel. Evicted pages the GPU may still read count too, until their fence passes (`Device::release_fence`: on GXM, the last scene that used the page).
- **Pinning.** A page is pinned while a pending draw holds it: from the moment a queued draw or batch is prepared until it has been submitted. A draw to another page than the pending batch's flushes the batch first, so at most one batch's page is pinned while the next one loads.
- **The work in progress keeps its pages.** A page the device's unfinished work uses, and the device can't finish without breaking it, isn't evicted (`Device::fence_waitable`). On GXM that is the scene in progress: ending it would lose its depth, and evicting would free nothing before the scene ends anyway. So each page has at most one copy at a time, and a scene that draws A, B, A, B loads A and B once each. The scene's overshoot of the budget is at most the pages it draws beyond it, each counted once, and the `run` line reports the worst.
- **Making room** for a load evicts pages that may go, least recently drawn first. An evicted page counts until its fence passes, so evicting only moves its bytes from resident to in flight. Before it evicts another page, making room checks whether frees already in flight, whose fences the device can finish now, cover what is missing. If they do, it waits for the earliest fence that covers it (`Device::wait_fence`: D3D11 flushes and waits, GXM waits only for scenes already submitted) instead of evicting more. So a load evicts no more than it needs. Before, while the first eviction was in flight, it went on and evicted every page that could go. When nothing more may go, it waits for what can finish. A load that still doesn't fit goes ahead over the budget and is counted. After each submission, and at the end of every frame (`texture_pack::trim`, from the player), the pages are trimmed back within the budget as far as the device allows.
- **Unbinding.** Evicting a page unbinds it wherever the device still has it bound (`release_fence`). On D3D11, a bound SRV would otherwise keep the texture alive in its slot.
- **Closing a pack** runs what was registered for it (`texture_pack::on_close`), turns stand-ins into empty textures, and frees its pages and mesh copies. The draw check owns everything it makes.
### Loading ahead

A page read at its first draw stalls that frame. On Vita3K the worst frames loaded 5 to 26 pages, 32 to 42 ms, about 83% of it SHA-256 ([vita-game.md](vita-game.md)). The engine doesn't know a game's scenes, but the port does: its manifest names page groups, and the engine reads a group's pages on a worker thread once one of them is drawn (`runtime/render/texture_pack_preload.{h,cpp}`, and `schedule_groups` in `texture_pack.cpp`).

- **The trigger.** The first draw from a page of a group queues the group's other pages. The group isn't queued again until one of its pages is evicted; its next draw then queues what isn't resident. A group the game never draws from is never read. A group that left pages out for the budget's headroom (below) is tried again at a draw from one of its pages in a later frame, once the headroom holds the smallest of them.
- **The worker.** One thread reads each queued page through the pack's pinned folder, with the same rules as a load on the main thread: a regular file right in the folder, of the manifest's size, checked on the handle it is read from. It then checks the SHA-256 against the manifest and makes the texels the device takes (on PC, RGBA 4444 expanded to RGBA8 in the buffer it was read into, from the last texel down). It makes no device texture.
- **The thread.** The worker never runs managed code and the collector never stops it, so it is a native thread (`runtime/core/native_thread.h`, as the audio threads are). On the Vita it is made past the GC's thread-creation wrap, without `SCE_KERNEL_THREAD_ATTR_VM`, with 256 KiB of stack ([vita-game.md](vita-game.md)).
- **The load.** A draw from a page that isn't resident makes its device texture as before, by the budget's rules (making room, fences, reclaim). Then:
  - if the worker prepared the page, its texels are copied in: a **preload hit**, with no read or hash on the main thread;
  - if the worker is reading it now, the main thread waits for it (what is left takes no longer than reading it again). The draw claims that read: if budget pressure cancelled it, or cancels it during the wait, its result still serves the draw;
  - if it is queued, it is taken off the queue and read here, while the worker goes on with the others;
  - otherwise it is read and checked here, as before.
- **The upload stays on the main thread.** On GXM a texture is CPU-mapped memory, and the upload is a copy of rows into it (`GxmDevice::update_texture`), so the worker could write it. But the device texture would then be made when the page is queued, so a guess would hold device memory and count against the budget. And the GXM heap, its fences and its bindings are the main thread's. So the worker prepares texels only, and the device side is unchanged. The copy is a small part of a load; the read and the hash are most of it.
- **Integrity.** No page is used before its bytes match the manifest's SHA-256, on whichever thread read them. The prepared bytes stay in the loader's own memory from the check to the upload. A page the worker can't read, or whose digest doesn't match, isn't handed out: the main thread reads it at its draw, finds the same damage, and marks it unusable as before. Failures are never decided on the worker alone.
- **Order.** Each group trigger has a serial. A newer trigger's pages go ahead of every older one's in the queue, in the manifest's order within a group, because the scene that just started is likelier to be what the game draws next. In a game's title run on PC, a plain queue let an older group's leftover pages hold the loader's memory, and only 11 of 93 loads were hits. With the newer trigger first, 81 were.
- **Memory.** `OpenOptions::preload_bytes` caps the heap the loader's buffers take at once, each counted at its capacity from its allocation to its free. That covers the page being read (one buffer, the texels' size: on PC an RGBA 4444 page's counts its expanded 4 bytes a texel, and there is no second buffer for the expansion), the prepared pages, a page handed to a draw until its upload is done (the draw holds a lease, `Prepared`, and gives the buffer back after `update_texture`), and the pool.
  - **The pool.** A buffer that comes back goes to a pool of up to 8, still counted, and the next read of a page of about its size (its capacity up to twice the page's) reuses it. A scene's burst of loads then doesn't allocate and free big blocks over and over on the Vita's 192 MiB C heap, which the game shares. Pooled buffers go first when the next read needs room, all of them at budget pressure, and each after 300 frames unused.
  - When the next page still doesn't fit, pages prepared for older triggers are dropped, oldest first. A group's own pages never push each other out: a group bigger than the cap waits for draws to take its pages. A prepared page no draw took within 3,600 frames is dropped too.
  - **Bounded overhead.** Everything else is allocated when the pack opens, once: a slot per page (its file name, size, digest and state), a queue and a list of prepared pages as long as the pack's pages, and the list the budget's headroom is counted with. Queuing a page, publishing what the worker read and handing it out allocate nothing, so none of them can fail for memory. A read whose buffer can't be allocated is a cache miss: its charge goes, a draw waiting for it is woken, and the draw reads the page itself.
- **The budget.** Prepared pages take no device memory, so the budget, eviction and fence rules are the ones above, and no speculative read evicts a page. A trigger queues only the group's pages that fit the budget's headroom: the budget, less what is resident and in flight, less the page being drawn (if it isn't resident), less the pages already queued, being read or prepared. Each page counts once: the page being drawn isn't counted again among the pending ones (with overlapping groups {A, B} and {B, C}, B's draw counted B twice and left C out), and a pending page that is resident isn't counted. With no budget, every page is queued.
- **Budget pressure cancels.** A load that has to evict or wait to fit the budget, a reclaim by another allocation, and a page that finds no device or CPU memory all cancel the queue and drop what was prepared, except the page being loaded. Under such pressure a guess would only push out what the scene draws.
- **Shutdown.** Closing the pack stops the worker first: the queue is cancelled, the page being read finishes, and the thread is joined before the folder closes. The worker shares only what a mutex guards; every other call is the main thread's.
- **Figures.** `frames.tsv` has, per frame: `tp_main_loads` and `tp_preload_hits` (their sum is `tp_loads`), `tp_preload_waits`, `tp_main_load_ms`, `tp_preload_wait_ms`, `tp_preload_queued`, `tp_preloaded`, `tp_preload_wasted` (prepared and dropped undrawn: stale, replaced or cancelled), `tp_preload_cancelled` (queued, cancelled or taken over before the worker read them), `tp_worker_ms` and `tp_prepared_mib` (the loader's heap at the frame's end: prepared, being read or uploaded, and pooled). The log's end has a `loading ahead` line with the run's totals, among them the reads claimed back by a draw after a cancel, the pages queued by groups' retries and the reads into pooled buffers. `tools/frames.py` summarizes them.

**Cheaper verification, considered.**
- *Verify on the worker only.* That is what loading ahead does for every page it prepares: the main thread neither reads nor hashes a hit. A page that isn't prepared in time is still read and hashed on the main thread, because the bytes it uses must be the ones checked.
- *A per-run cache of verified pages.* A page's bytes aren't kept after its upload, so an evicted page is read again, and a read is checked again: the file could have changed since. Skipping the hash for a page checked earlier in the run would need its bytes kept in memory, which is the same as keeping it prepared. On the Vita that memory is the C heap that the game also uses. It would help only a budget that thrashes (a game's level under an 8 MiB budget reloads about 400 pages), and that case is better served by a bigger budget. So it isn't done. Loading ahead's cap already bounds the verified bytes held.
- *A faster hash* (`core/sha256.cpp` is portable C++; the Vita's Cortex-A9 has no SHA instructions) would shorten every load, wherever it runs. It isn't done here.

- Every 300 frames the log has a `texture-pack` line: the pages and MiB drawn in the window, resident and in-flight MiB, and the window and run peaks. At the end it has a `run` line: loads, load and SHA-256 time, evictions, waits, the peak and the worst overshoot, loads over budget, failed allocations, unusable pages, how each draw went (fallbacks included, and fallbacks that had no memory), mesh copies, and the sources decoded. The `mem` lines count resident pages as "texture pack pages".

## Checks

- **`--probe texture-pack-synthetic`** (`runtime/player/probe_texture_pack.cpp`) needs a game only for its built-in shaders. It writes its own packs under the run folder: four 64×64 sources, five frames each, twelve RGBA8 torus pages, and a damaged copy and an undeclared copy of the pack. It declares Hidden/BlitCopy and Sprites/Default by their programs' SHA-256. It then draws each case with stand-ins and with the decoded sources, and compares them byte for byte:
  - one mesh from two sources in one camera, and the same queue drawn by a second camera;
  - quads over two frames and over the Repeat seam;
  - Sprites/Default, declared independent at `_Color` 0: at 0 it draws without the texture, and at (0, 0, 0, 1) and at 1 it decodes. Hidden/BlitCopy at `_Color` 0 isn't declared so, and decodes. A pack that declares no pass decodes every draw;
  - a base-vertex change with the same indices, a bounds change that reorders two transparent draws, and a new mesh in place of a deleted one;
  - two stand-ins of one page, one with Repeat and one with Clamp, in one camera, and a non-identity `_MainTex_ST`;
  - point and bilinear quads with UVs on the frames' edges, at 1:1, ×1.37, ×0.61 at 30°, ×1.5 at −17°, ×2.3 at 77° and ×0.83 at −61°, flipped and moved by −1. Every one goes to its page, identical. A frame with no border decodes with bilinear, and goes to its page with point sampling inset by half a texel. At the source's corner, Repeat goes to the page (the border holds Repeat's texels) and Clamp decodes;
  - a failed LoadImage on a stand-in, and a mipped stand-in;
  - a damaged page and a missing one;
  - eight draws from four pages under a one-page budget, and A, B, A, B in one scene under a one-page budget;
  - an evicted page bound to no slot, and resident bytes as the backend allocated them;
  - the draw check on sources the game's data doesn't hold;
  - closing the pack.

  And the cases of the third review, each of which failed before its fix (the run on the code before the fixes: 83 passed, 20 failed; after: 113 passed, 0 failed):
  - `st`: an explicit `_MainTex_ST` of (1, 1, 0.5, 0.5) in a MaterialPropertyBlock, in the material and in the globals, with `_MainTex`'s own (1, 1, 0, 0). Each went to the page and drew 90 pixels differently; now each decodes, identical. An explicit (1, 1, 0, 0) goes to the page;
  - `passes`: a two-pass BlitCopy whose second pass samples `_OtherTex` at uv0, after a first pass that goes to the page. The second pass drew the scaled mesh, and 70 pixels differed; now it draws the mesh as it is, identical. A four-component uv0 keeps its z and w in the page copy (before: cut to two);
  - `shared-sampler`: a binding of `_OtherTex` on `_MainTex`'s sampler register. It went to the page with the other texture's mirror sampler, and 90 pixels differed; now it decodes;
  - `nomemory`: a page whose device texture fails twice, with nothing of the pack resident. Before, the page was marked unusable and the stand-in decoded for good. Now the draw is drawn from a fallback, identically. Another draw in that frame doesn't try the page again. The next frame's draw goes to the page. Then the page and the fallback both fail: the next frame goes to the page. An ordinary texture whose first device texture fails gets one at its next use (before: never);
  - `evict`: under a three-page budget, A, B and C drawn and still queued on the GPU, then D loads: one page evicted, not three;
  - `caps`: manifests with an 8192² page and with a 32768² source are refused (before: opened). A page read with no CPU memory falls back for that frame, and the next frame goes to the page;
  - `binding`: a pack whose declarations name the game's programs but other Cg programs. On D3D11 its draws go to pages; on GXM they decode;
  - `pinned`: after the pack opens, its folder is moved and a damaged copy put in its place. Before, the move worked and the page was read from the damaged copy. Now the folder can't be moved while the pack is open. Not run on the Vita.

  And the cases of the Vita host's review (radical#26):
  - `reclaim`: eight pages resident under no budget, then a 64x64 render texture the device has no memory for. On D3D11 that is an injected failure. On GXM, CDRAM is held full with `gfx::gxm::limit_cdram_for_tests` and LPDDR's use is compared. The target evicts pages and is made, on GXM in CDRAM. Then, with CDRAM still full, pages that may only go in CDRAM fail to load and their draws come from the fallback, drawn the same. Before, the target got no memory (D3D11), or went to LPDDR (GXM), and the pages went to LPDDR;
  - `zero`: a budget of 0 is a cache of no capacity, where the draw goes to its page and no byte stays after the frame. No budget keeps the page. Before, 0 meant no budget;
  - `digest`: a pack opened with its manifest's SHA-256 opens; with another, it doesn't.

  And loading ahead's (`preload`), on packs this case writes: one group per source (its three pages), a damaged copy, and the same pack as format 3:
  - the first draw from a source's page reads it on the main thread and queues the other two, which the worker reads; their draws are hits; the group isn't queued again;
  - a group whose pages are damaged and missing: the worker's two reads fail, nothing it read is used, and the damaged page's draw is refused on the main thread and decodes;
  - under a one-page budget the group's other pages aren't queued (past the headroom); with room for one more 16×16 page, one is queued and one isn't;
  - then a load that has to evict cancels the queue and drops what was prepared, and the dropped page's draw is read on the main thread;
  - with `preload_bytes` 0, and with a format 3 manifest, nothing is read ahead;
  - the pack closes while the worker has work queued.

  And the cases of loading ahead's review (radical#30), on a pack with two overlapping groups per source ({A, B} and {B, C}: pages 0 and 1, 1 and 2). The first three failed with their fix taken out (163 passed, 3 failed); the probe passes 166 of 166 on PC:
  - under a budget of exactly A + B + C, B's draw queues C, and B and C are both hits, with no eviction. Before, B was counted twice and C wasn't queued;
  - under a budget of A + B, B's draw can't queue C. A later load evicts A, and the next frame's draw from B queues C (a retry), whose draw is a hit. Before, the group was never tried again;
  - a draw that waits for a page whose read budget pressure cancelled gets that read: one wait, one claimed back, no main-thread load. Before, it waited and then read the page again;
  - with a cap of one and a half 16×16 pages, one page is prepared at a time; the next is read into the buffer the first one's upload gave back; nothing is leased after the uploads, and the most held is within the cap;
  - a read on the worker whose buffer can't be allocated (an injected failure), while a draw waits for it, is a miss: the draw reads the page itself, and the page isn't marked unusable.

  Every draw is compared with the decoded source, and all are identical. `tests/core/texture_pack_preload_test.cpp` tests the loader on its own (75 checks): a page read and checked on the worker; damaged, missing, wrong-size and unallocatable pages never handed out; RGBA 4444 expanded in place, to the same texels; a page being read waited for, and a queued one taken off the queue; a cancelled read claimed back by the draw waiting for it, also when the cancel comes during the wait; the cap in heap bytes, with expanded texels and leases counted, and pages bigger than it refused; the pool reused, freed after its frames and at budget pressure; a newer trigger's pages first, replacing an older one's; cancelling, which keeps the page being loaded; stale pages; publishing with every C++ allocation on the worker failing (handed out, and no allocation tried); a draw woken with a miss when the worker's buffer can't be allocated; queuing, listing and handing out with every allocation on the main thread failing; stopping with work queued; and at least 3,000 random enqueues, takes, leases, cancels and ticks against the worker, where every page handed out is its own bytes, every queued page is accounted for and nothing is held at the end.

  Fault injection for these: `gfx::inject_texture_failures(n)`, honoured by every backend's `create_texture` (an injected failure is no memory, so the reclaim handler is asked first), `texture_pack::inject_read_alloc_failures(n)`, and on GXM `gfx::gxm::limit_cdram_for_tests(bytes)`.

  The cameras' targets live for the whole probe. On Vita3K, memory that was a render target is still read as that target's surface after it is freed, so a texture made later at the same address draws the old target's pixels. With targets freed between cases, 15 comparisons failed there because their decoded references were wrong. The cause was found by dumping the read-backs (failed comparisons write `failed-N-{pack,source}.png`), and turning off Vita3K's texture cache didn't change it.
- **`--probe texture-pack`** (with `--texture-pack`, `runtime/render/texture_pack_check.cpp`) is the full draw check.
  - It finds each source's bytes in the game's data by size and SHA-256. A source it can't find, or can't make a stand-in of, gives a failed result.
  - It draws every frame as quads into a 4096² target, once from the source decoded as the game decodes it and once from the stand-in, and compares the read-backs. Frames too big for the target are drawn in tiles. With RGBA 4444 pages, the source's texels are rounded the same way first.
  - There are 16 variants: the eight flips and −1 shifts at 1:1, four scaled and rotated ones with point sampling, and four with bilinear. Each must be identical, and each must have sent every draw from the stand-in to a page. Every source must pass every variant.
  - It draws with `Hidden/BlitCopy` by default, which the manifest must declare. `RADICAL_TEXTURE_PACK_CHECK_SHADER` names another shader. `RADICAL_TEXTURE_PACK_CHECK_SOURCES=n` checks the first n sources, and `RADICAL_TEXTURE_PACK_CHECK_PNG=<folder>` writes each variant's first target both ways.
- **On GXM**, the engine probe VPK's `texture-pack` step (`hosts/vita/main.cpp`) runs all the synthetic cases, `preload` included (186 passed, 0 failed on Vita3K, 2026-11-30). That includes A, B, A, B, where GXM must load each page once, and eight draws from four pages in one camera, where GXM keeps all four for the camera's scene and the next trim brings them back to the budget. Then it runs the draw check for source 0 into a 1024² target, from `ux0:radical-data/texture-pack/manifest.bin`.
  - `bash tools/texture-pack/stage.sh <manifest>` copies the manifest and source 0's pages to green's Vita3K data. It also writes the manifest's SHA-256 to `ux0:radical-data/texture-pack.request`. A requested pack that is missing, or is another manifest, fails the step. `stage.sh --clear` removes both. Take the shared lock first (rubinite-vita's `docs/console-queue.md`).
  - `tools/texture-pack/manifest.py` reads a manifest (`summary`, `probe-pages`, `all-files`, `sha256`).

## What's left

1. **Loading ahead of a group's first draw.** Done for a group's other pages ("Loading ahead"). A frame that first draws from several groups at once, as a cut into a new level can, still loads those pages itself: nothing was drawn from those groups before. Reading them earlier would need a trigger before the draw, such as a port's scene keys, which the engine doesn't have.
2. **The Vita's budget counts CDRAM only** (vita-game.md), and with the auto budget pages never go to LPDDR. Using LPDDR too would need a budget for the C heap and the GC heap as well.
3. **More declarations.** A pass that reads `_MainTex_TexelSize` or a non-identity `_MainTex_ST` could be served by declaring and moving the derived values too. Today it decodes its source.
4. **Sources whose sides aren't powers of two** can't be in a pack: their pages couldn't be tori with exact UVs, and GXM can't repeat a linear texture that isn't a power of two.
5. **Pinning on the Vita.** The Vita has no relative opens, so its pages are opened by path. A console's file systems have no links, and type and size are checked on the descriptor. On Vita3K the host's links are followed, so the port passes a folder that never changes and the manifest's SHA-256 ("Pages and the budget").
