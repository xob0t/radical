# Texture substitution

Some games decode big texture atlases at start and keep them: a few 4096² PNGs held as RGBA32 take hundreds of MiB, more than the PS Vita has. A game port can cut the frames the game draws out of those atlases at build time and pack them into small pages. Radical then serves the game from the pages, without changing the game's code. This page describes the engine's side. A game's own layout and figures live in its port (for T2D: `xob0t/t2d-radical`, `docs/atlas-repack.md`).

## What the port gives the engine

A **texture pack**: one manifest and the page files next to it. The manifest is format 1 of `runtime/render/texture_pack_manifest.h`. It holds:

- Each **source** texture it replaces. A source is identified by the SHA-256 and the size of the encoded bytes the game hands to `ImageConversion.LoadImage`, and has the size it decodes to.
- Each source's **frames**: a rect in the source, the page that holds it, and where it is in the page.
- Each **page**: its file name (next to the manifest), its size, texel format, byte count and SHA-256.

Page texels are in the layout the device uploads as it is. Rows run bottom first, as Texture2D keeps them.

- **RGBA 4444:** one little-endian u16 a texel, in GXM's `U4U4U4U4_ABGR` order (R in bits 0-3, A in 12-15). On the Vita it is uploaded as it is (`Format::RGBA4`). On PC, D3D11 has no matching format, so each nibble n is expanded at load to n × 17, the value the GPU reads.
- **RGBA8:** bytes R G B A. Exact.

The parser checks every count against what is left of the file before it allocates anything for it. It refuses zero sizes, page names that aren't plain file names, frames outside their source or page, two sources with one digest, and trailing bytes (`tests/core/texture_pack_manifest_test.cpp`).

## Running with one

```
radical.exe --game <game> --frames N --texture-pack <manifest> [--texture-budget <MiB>]
```

`RADICAL_TEXTURE_PACK` and `RADICAL_TEXTURE_BUDGET` set the same when the options aren't given. `RADICAL_TEXTURE_PACK_STRICT=1` turns off the texture-independence shortcut below. A relative manifest path is resolved against the launch directory, as `--game` is.

## What the engine does

All of it is in `runtime/render/texture_pack.{h,cpp}`, with the draw-side rules in `runtime/render/renderer.cpp` ("texture packs: which draws may leave the stand-in").

### Stand-ins

- **LoadImage** on bytes whose size and SHA-256 are a source's decodes nothing. The texture becomes the source's **stand-in**: the size, format and mip count LoadImage would have given it, but no pixels and no device texture. The metadata is set by the same function an ordinary LoadImage uses (`Texture2D::set_loaded_image`), so a texture created with mips keeps them.
- The texture is changed only once the bytes are known to be a source. A LoadImage that fails on a stand-in leaves it as it was.
- A stand-in keeps no copy of the encoded bytes. The engine finds the persistent TextAsset that holds them and rereads them from it if a fallback needs them. Bytes that are in no persistent TextAsset are decoded as usual instead.
- Anything that reaches a stand-in's texels other than an equivalent page draw **materializes** it: its source is decoded into it, as the game would have had it, and it is an ordinary texture from then on. That covers GL, Blit, another texture slot and every fallback below. Each source logs this once.

### Draws

A mesh draw whose `_MainTex` is a stand-in goes to a page only when that draws the same. That is checked per pass, per draw:

1. **The pass, statically, from the reflection data.**
   - It binds the stand-in only as `_MainTex`, in the fragment program.
   - That program has no inline samplers.
   - It doesn't read `_MainTex_TexelSize`.
   - If it reads `_MainTex_ST`, the value is (1, 1, 0, 0).
2. **The pass, by drawing, once per pair of programs.** A 6×5 frame of a 16×16 test source is drawn from the source and from an 8×8 test page that holds it, first at 1:1 with Clamp and then moved by −1 with Repeat. The read-backs must match. A pass that doesn't sample `_MainTex` at the mesh's UVs fails this. If the pass's output doesn't depend on the texture at the draw's values, the check tells nothing about UVs and is retried at a later draw.
3. **The mapping** (`texture_pack::map`). It reads the UVs of the vertices the drawn submeshes use.
   - The bounds must lie in one frame, after moving their centre into 0..1 by whole units.
   - With Repeat, a move of k whole units is allowed when the page's side divides the source's: the page then wraps onto the same texels. Other wrap modes need every UV already in 0..1.
   - The stand-in must have no mips, since pages have none, and no anisotropy.
4. The draw then uses a **copy of the mesh** whose UVs are moved into the page, `u' = (u·W + px − x) / page width`. It is computed in double and rounded once, so UVs on whole texels stay exact. The page is bound for `_MainTex` with the **stand-in's own sampler**. The draw's properties are not changed, so values derived from the texture (`_MainTex_TexelSize`) stay the original's.

A draw that can't go to a page has two ways out:

- **Texture-independent.** If every pass that binds the stand-in gives the same output with four different constant textures at the draw's own values, the draw is made without the stand-in's texels. An example is a fill drawn with a colour multiplier of 0. The verdict is cached by programs and constants. `RADICAL_TEXTURE_PACK_STRICT=1` turns this off.
- **Otherwise the stand-in materializes**, and the draw uses the source mesh and the decoded source.

### Queues, copies and edits

- Camera-queue draws (`Graphics.DrawMesh`) are resolved when each camera draws them, as Unity reads a material's texture then. The queue keeps what was queued. Each camera's resolved draws hold their own mesh copies (shared pointers), so a copy lives as long as any draw still needs it, across cameras.
- The resolution, and any pass check, happens before the camera binds its target. Checks draw into their own small targets. `Graphics.DrawMeshNow` resolves at the draw and puts the target and viewport back after a check.
- Copies are cached per (mesh, revision, source, submesh). `Mesh::revision()` changes, to a value no mesh has had before, on every change of vertices, indices, base vertex, submeshes or bounds. A stale copy is never used, even when a freed mesh's address is reused.
- Sorting uses the queued mesh's own bounds.

### Pages and the budget

- A page is read at its first draw. Its size and SHA-256 are checked against the manifest every time it is read, before it is used, and it is then uploaded.
- A page that is missing, damaged or can't be uploaded is never used. Its draws fall back to the source mesh and the source texture (materialized).
- **The budget** (`--texture-budget`) counts the device bytes the pages take on this device. On PC, RGBA 4444 pages are expanded, so they count 4 bytes a texel. Evicted pages the GPU may still read count too, until their fence passes (`Device::release_fence`: on GXM, the last scene that used the page).
- **Pinning.** A page is pinned only while a pending draw holds it: from the moment a queued draw or batch is prepared until it has been submitted. A draw to another page than the pending batch's flushes the batch first, so at most one batch's page is pinned while the next one loads. After each submission the pages are trimmed back within the budget.
- **Making room** for a load evicts unpinned pages, least recently drawn first. If evicted pages are still in flight, it then waits for their fences (`Device::wait_fence`). D3D11 flushes and waits. GXM waits only for scenes already submitted: ending the scene in progress would lose its depth. A load that still doesn't fit goes ahead over the budget and is counted. Only a page bigger than the budget, or a GXM scene that draws from more pages than the budget holds, can do that.
- Every 300 frames the log has a `texture-pack` line: the pages and MiB drawn in the window, resident and in-flight MiB, and the window and run peaks. At the end it has a `run` line: loads, load and SHA-256 time, evictions, waits, peak, loads over budget, how each draw went, mesh copies, checks, and the sources decoded. The `mem` lines count resident pages as "texture pack pages".

## Checks

- **`--probe texture-pack-synthetic`** (`runtime/player/probe_texture_pack.cpp`) needs a game only for its built-in shaders. It writes its own pack under the run folder (four 64×64 sources, 16 frames, 8 RGBA8 pages, and a damaged copy). It then draws each case with stand-ins and with the decoded sources, and compares them byte for byte:
  - one mesh from two sources in one camera, and the same queue drawn by a second camera;
  - quads over two frames and over the Repeat seam;
  - a pass that ignores the texture at the draw's values (`Sprites/Default` at `_Color` 0), and the same pass at `_Color` 1;
  - a base-vertex change with the same indices, a bounds change that reorders two transparent draws, and a new mesh in place of a deleted one;
  - two stand-ins of one page, one with Repeat and one with Clamp, in one camera, and a non-identity `_MainTex_ST`;
  - a failed LoadImage on a stand-in, and a mipped stand-in;
  - a damaged page and a missing one;
  - eight draws from four pages under a one-page budget;
  - the draw check on sources the game's data doesn't hold.
- **`--probe texture-pack`** (with `--texture-pack`, `runtime/render/texture_pack_check.cpp`) is the full draw check.
  - It finds each source's bytes in the game's data by size and SHA-256. A source it can't find, or can't make a stand-in of, gives a failed result.
  - It draws every frame as a quad twice into a 4096² target, once from the source decoded as the game decodes it and once from the stand-in, and compares the read-backs. With RGBA 4444 pages, the source's texels are rounded the same way first.
  - The variants are the eight flips and −1 shifts at 1:1, which must be identical, and four scaled and rotated ones, which are reported.
  - It draws with `Hidden/BlitCopy` by default; `RADICAL_TEXTURE_PACK_CHECK_SHADER` names another. A source whose stand-in decoded during the check fails it. `RADICAL_TEXTURE_PACK_CHECK_SOURCES=n` checks the first n sources, and `RADICAL_TEXTURE_PACK_CHECK_PNG=<folder>` writes each variant's first target both ways.
- **On GXM**, the engine probe VPK's `texture-pack` step (`hosts/vita/main.cpp`) runs the same check for source 0 into a 1024² target, from `ux0:radical-data/texture-pack/manifest.bin`.
  - `bash tools/texture-pack/stage.sh <manifest>` copies the manifest and the pages that check needs to green's Vita3K data. Take the shared lock first (rubinite-vita's `docs/console-queue.md`).
  - `tools/texture-pack/manifest.py` reads a manifest (`summary`, `probe-pages`).

## What's left

1. **Loading ahead.** A page is read at its first draw, which stalls that frame. The engine doesn't know a game's scenes. A port could add scene keys to the manifest so pages load before a scene starts, with a background loader.
2. **A budget on the Vita** from free CDRAM, with overflow to LPDDR.
3. **Shaders the static rules refuse.** A pass that reads `_MainTex_TexelSize` or a non-identity `_MainTex_ST` could be served by moving the derived values too. Today it decodes its source.
