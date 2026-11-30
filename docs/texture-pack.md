# Texture substitution

Some games decode big texture atlases at start and keep them. A few 4096² PNGs held as RGBA32 take hundreds of MiB, more than the PS Vita has. A game port can cut the frames the game draws out of those atlases at build time and pack them into small pages. Radical then serves the game from the pages without changing the game's code. This page covers the engine's side. A game's own layout and figures live in its port (for T2D: `xob0t/t2d-radical`, `docs/atlas-repack.md`).

## What the port gives the engine

The port gives a **texture pack**: one manifest and the page files next to it. The manifest is format 2 of `runtime/render/texture_pack_manifest.h`. It holds:

- Each **source** texture it replaces. A source is identified by the SHA-256 and size of the encoded bytes the game hands to `ImageConversion.LoadImage`. The record also gives the size the source decodes to (powers of two), and what its pages' borders hold past the source's edge (`Edge`: nothing, Clamp's texels or Repeat's).
- Each source's **frames**: a rect in the source, the page that holds it, and a **border**, the number of texels of the source's own neighbours the page holds around the rect.
- Each **page**: its file name (next to the manifest), its size (powers of two), its texel format, its byte count and its SHA-256.
- The **passes** the port declares, each by the SHA-256 of the game's own vertex and fragment programs (DXBC on PC). A declaration says one or both of:
  - `kSamplesUV0`: the fragment program reads `_MainTex` only by sampling it once, with `_MainTex`'s own sampler, at the vertex program's TEXCOORD0. That coordinate is the mesh's uv0 as it is, or uv0 through `_MainTex_ST`, which the engine requires to be the identity. The output depends on `_MainTex` only through that sample.
  - `kZeroIndependent`: the output doesn't depend on `_MainTex` while the named property is 0 in the given components.

  `radical --probe programs` lists a game's programs by SHA-256 (`programs.tsv` in the run folder; `RADICAL_PROGRAMS_SHADERS=<name>,...` narrows it).

**Why pages are tori.** A frame is in its page at its place in the source modulo the page's size, `(x mod page width, y mod page height)`, and the page is sampled with Repeat. Page sides divide source sides, so a source UV `u` is `u × (source width / page width)` in the page, and that factor is a power of two. Multiplying a float by a power of two is exact. The GPU's interpolation and texel addressing are linear, so they give the page coordinate the same bits the source coordinate gets, scaled. The page draw therefore reads the very texels the source draw would, with the very bilinear weights, at any scale, rotation or flip. An earlier layout put frames anywhere and moved UVs by an offset. There, the page and the source rounded sample positions differently near texel edges, and 47 of 48 scaled or rotated comparisons on T2D's pack differed, by up to 255 in a channel. Of the differing pixels in pack 0's ×1.37 run, 193 of 200 read a neighbouring texel and 7 read the padding. The border covers samples whose filter footprint reaches just past a frame: point sampling a texel's width, bilinear half of one.

Page texels are in the layout the device uploads as it is, with rows running bottom first, as Texture2D keeps them:

- **RGBA 4444:** one little-endian u16 per texel, in GXM's `U4U4U4U4_ABGR` order (R in bits 0-3, A in 12-15). On the Vita it is uploaded as it is (`Format::RGBA4`). On PC, D3D11 has no matching format, so each nibble n is expanded at load to n × 17, the value the GPU reads.
- **RGBA8:** bytes R G B A. Exact.

The parser checks every count against what is left of the file, and against caps, before it allocates anything for it. The caps are 4,096 sources, 65,535 pages, 1,024 passes and 2 Mi frames, plus the size of the frame index it will build (cells and entries). It refuses:
- zero sizes, and sides that aren't powers of two;
- page names that aren't plain file names;
- frames outside their source, or bigger than their page;
- pages bigger than a source with frames in them;
- borders over 16;
- unknown kinds, masks or property names in pass declarations;
- two sources with one digest, two declarations of one pair of programs;
- trailing bytes.

The tests are in `tests/core/texture_pack_manifest_test.cpp`.

## Running with one

```
radical.exe --game <game> --frames N --texture-pack <manifest> [--texture-budget <MiB>]
```

`RADICAL_TEXTURE_PACK` and `RADICAL_TEXTURE_BUDGET` set the same when the options aren't given. A relative manifest path is resolved against the launch directory, as `--game` is.

## What the engine does

All of it is in `runtime/render/texture_pack.{h,cpp}`, with the draw-side rules in `runtime/render/renderer.cpp` ("texture packs: which draws may leave the stand-in").

### Stand-ins

- **LoadImage** on bytes whose size and SHA-256 are a source's decodes nothing. The texture becomes the source's **stand-in**: the size, format and mip count LoadImage would have given it, but no pixels and no device texture. The metadata is set by the same function an ordinary LoadImage uses (`Texture2D::set_loaded_image`), so a texture created with mips keeps them.
- The texture is changed only once the bytes are known to be a source. A LoadImage that fails on a stand-in leaves it as it was.
- A stand-in keeps no copy of the encoded bytes. The engine finds the persistent TextAsset that holds them and rereads them from it if a fallback needs them. Bytes that are in no persistent TextAsset are decoded as usual instead.
- Anything that reaches a stand-in's texels other than an equivalent page draw **materializes** it: its source is decoded into it, as the game would have had it, and it is an ordinary texture from then on. That covers GL, Blit, another texture slot and every fallback below. Each source logs this once.

### Draws

Whether a pass samples `_MainTex` at the mesh's UVs can't be shown in general from its programs or from test draws. A pass may sample elsewhere for other uniforms, vertex colours, textures or matrices than a test used, and a draw that seems not to depend on the texture at one value may depend on it at another. So nothing is decided by drawing: the port, which knows its shaders, declares them. A mesh draw whose `_MainTex` is a stand-in goes to a page when, for every pass the draw runs that binds the stand-in:

1. **The reflection data agrees.** The pass binds the stand-in only as `_MainTex`, in the fragment program, which has no inline samplers. It doesn't read `_MainTex_TexelSize`, and if it reads `_MainTex_ST`, that is (1, 1, 0, 0).
2. **The port declared the pass `kSamplesUV0`**, by the SHA-256 of the variant's two programs.
3. **The mapping** (`texture_pack::map`) finds a frame for the draw:
   - It reads the UVs of the vertices the drawn submeshes use. Every sample interpolates them with weights in 0..1, so the samples lie within their bounds.
   - It finds the texels the stand-in's sampler can reach there. Point sampling reaches `floor(p)`; bilinear reaches `floor(p − ½)` and the next one, with a margin of 1/64 texel for the GPU's sub-texel rounding. With Repeat, the bounds' centre is first moved into 0..1 by whole units.
   - Those texels must lie in one frame and its border. Past the source's edge they must also be what the border holds there: Repeat's texels with `kEdgeRepeat`, Clamp's with `kEdgeClamp`.
   - The stand-in must have no mips (pages have none), and no anisotropy beyond point sampling.
4. The draw then uses a **copy of the mesh** whose UVs are scaled into the page, and binds the page for `_MainTex` with the stand-in's filter and Repeat. The draw's properties are not changed, so values derived from the texture (`_MainTex_TexelSize`) stay the original's.

A draw that can't go to a page has two ways out:

- **Declared independent.** Every pass that binds the stand-in may be declared `kZeroIndependent`, with a program that reads the declared property, and the value the draw gives it may be 0 in every declared component (an unset property reads 0, as it does on the GPU). Then the draw is made without the stand-in's texels. An example is T2D's `BitmapData.fillRect`, drawn with a colour multiplier of 0.
- **Otherwise the stand-in materializes**, and the draw uses the source mesh and the decoded source.

### Queues, copies and edits

- Camera-queue draws (`Graphics.DrawMesh`) are resolved when each camera draws them, as Unity reads a material's texture then. The queue keeps what was queued. Each camera's resolved draws hold their own mesh copies (shared pointers), so a copy lives as long as any draw still needs it, across cameras.
- Copies are cached per (mesh, revision, source, submesh, sampler). `Mesh::revision()` changes, to a value no mesh has had before, on every change of vertices, indices, base vertex, submeshes or bounds. A stale copy is never used, even when a freed mesh's address is reused.
- Sorting uses the queued mesh's own bounds.

### Pages and the budget

- A page is read at its first draw. It must be a regular file right in the pack's folder: a symbolic link, a junction or another reparse point, a folder or a device is refused without following it. Its type and size are checked on the open handle it is then read from, before anything is read or hashed. Its SHA-256 is checked against the manifest every time it is read, before it is used, and then it is uploaded.
- A page that is missing or damaged is never used: its draws fall back to the source mesh and the source texture (materialized). A page the device has no memory for is not damaged. Everything that may go is freed, and the page is tried once more. If that fails, this draw falls back, and the page is tried again at its next draw. The exception is when nothing else held memory, in which case trying again can't help.
- **The budget** (`--texture-budget`) counts what the backend allocated for the pages (`Device::texture_memory`). On GXM that includes linear textures' rows padded to 8 texels and the heap's granules. On PC, RGBA 4444 pages are expanded, so they count 4 bytes a texel. Evicted pages the GPU may still read count too, until their fence passes (`Device::release_fence`: on GXM, the last scene that used the page).
- **Pinning.** A page is pinned while a pending draw holds it: from the moment a queued draw or batch is prepared until it has been submitted. A draw to another page than the pending batch's flushes the batch first, so at most one batch's page is pinned while the next one loads.
- **The work in progress keeps its pages.** A page the device's unfinished work uses, and the device can't finish without breaking it, isn't evicted (`Device::fence_waitable`). On GXM that is the scene in progress: ending it would lose its depth, and evicting would free nothing before the scene ends anyway. So each page has at most one copy at a time, and a scene that draws A, B, A, B loads A and B once each. The scene's overshoot of the budget is at most the pages it draws beyond it, each counted once, and the `run` line reports the worst.
- **Making room** for a load evicts pages that may go, least recently drawn first. If evicted pages are still in flight, it then waits for the fences it can wait for (`Device::wait_fence`): D3D11 flushes and waits, and GXM waits only for scenes already submitted. A load that still doesn't fit goes ahead over the budget and is counted. After each submission, and at the end of every frame (`texture_pack::trim`, from the player), the pages are trimmed back within the budget as far as the device allows.
- **Unbinding.** Evicting a page unbinds it wherever the device still has it bound (`release_fence`). On D3D11, a bound SRV would otherwise keep the texture alive in its slot.
- **Closing a pack** runs what was registered for it (`texture_pack::on_close`), turns stand-ins into empty textures, and frees its pages and mesh copies. The draw check owns everything it makes.
- Every 300 frames the log has a `texture-pack` line: the pages and MiB drawn in the window, resident and in-flight MiB, and the window and run peaks. At the end it has a `run` line: loads, load and SHA-256 time, evictions, waits, the peak and the worst overshoot, loads over budget, failed allocations, unusable pages, how each draw went, mesh copies, and the sources decoded. The `mem` lines count resident pages as "texture pack pages".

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

  The cameras' targets live for the whole probe. On Vita3K, memory that was a render target is still read as that target's surface after it is freed, so a texture made later at the same address draws the old target's pixels. With targets freed between cases, 15 comparisons failed there because their decoded references were wrong. The cause was found by dumping the read-backs (failed comparisons write `failed-N-{pack,source}.png`), and turning off Vita3K's texture cache didn't change it.
- **`--probe texture-pack`** (with `--texture-pack`, `runtime/render/texture_pack_check.cpp`) is the full draw check.
  - It finds each source's bytes in the game's data by size and SHA-256. A source it can't find, or can't make a stand-in of, gives a failed result.
  - It draws every frame as quads into a 4096² target, once from the source decoded as the game decodes it and once from the stand-in, and compares the read-backs. Frames too big for the target are drawn in tiles. With RGBA 4444 pages, the source's texels are rounded the same way first.
  - There are 16 variants: the eight flips and −1 shifts at 1:1, four scaled and rotated ones with point sampling, and four with bilinear. Each must be identical, and each must have sent every draw from the stand-in to a page. Every source must pass every variant.
  - It draws with `Hidden/BlitCopy` by default, which the manifest must declare. `RADICAL_TEXTURE_PACK_CHECK_SHADER` names another shader. `RADICAL_TEXTURE_PACK_CHECK_SOURCES=n` checks the first n sources, and `RADICAL_TEXTURE_PACK_CHECK_PNG=<folder>` writes each variant's first target both ways.
- **On GXM**, the engine probe VPK's `texture-pack` step (`hosts/vita/main.cpp`) runs all the synthetic cases. That includes A, B, A, B, where GXM must load each page once, and eight draws from four pages in one camera, where GXM keeps all four for the camera's scene and the next trim brings them back to the budget. Then it runs the draw check for source 0 into a 1024² target, from `ux0:radical-data/texture-pack/manifest.bin`.
  - `bash tools/texture-pack/stage.sh <manifest>` copies the manifest and source 0's pages to green's Vita3K data. It also writes the manifest's SHA-256 to `ux0:radical-data/texture-pack.request`. A requested pack that is missing, or is another manifest, fails the step. `stage.sh --clear` removes both. Take the shared lock first (rubinite-vita's `docs/console-queue.md`).
  - `tools/texture-pack/manifest.py` reads a manifest (`summary`, `probe-pages`, `all-files`, `sha256`).

## What's left

1. **Loading ahead.** A page is read at its first draw, which stalls that frame. The engine doesn't know a game's scenes. A port could add scene keys to the manifest so pages load before a scene starts, with a background loader.
2. **A budget on the Vita** from free CDRAM, with overflow to LPDDR.
3. **More declarations.** A pass that reads `_MainTex_TexelSize` or a non-identity `_MainTex_ST` could be served by declaring and moving the derived values too. Today it decodes its source.
4. **Sources whose sides aren't powers of two** can't be in a pack: their pages couldn't be tori with exact UVs, and GXM can't repeat a linear texture that isn't a power of two.
5. **A transient allocation failure** can't be forced on PC, so that path is exercised only by reading the code.
