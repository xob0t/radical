# T2D's atlases, repacked for the Vita

T2D decodes twelve 4096×4096 PNG atlases ("packs") into RGBA32 textures at start and keeps all twelve: 768 MiB. The Vita has about 240 MB for the whole game, roughly 160 MB of main memory and 80 MB of CDRAM. Every scene draws from all twelve packs, so loading packs per scene saves nothing.

The T2D Vita port (`t2d-no-fate-vita`, MIT) solved this: it repacks every frame at build time into small pages grouped by the scenes that use them (its `docs/textures.md`, scheme d of its `tools/assess/atlas-usage` report). Radical uses the port's scheme, packer and scene data. The game-side change is different: Radical's engine does it, and the game's code is not changed.

Measured on 2026-11-30 from main at acc9d44. T2D is Steam build 24040403, with Valve's `steam_api64.dll` in place.

## What is where

| Path | What |
|---|---|
| `tools/vita-pack/pack.py` | The build step: frame table, packs, pages, manifest, read-back check. Adapted from the port's `tools/downgrade/atlas/repack.py`. |
| `tools/vita-pack/frametable.py`, `il.py`, `packs.py` | The port's frame-table reader (the IL of Rewind's `Assembly-CSharp.dll`) and its pack reader (`resources.assets`), copied with credit. |
| `tools/vita-pack/levels.py` | Texture memory per level, from a run's `report.json`. |
| `tools/vita-pack/stage.sh` | Copies pages to green for the Vita probe. |
| `tools/vita-pack/tests/test_pack.py` | Encodings, packing, manifest and check, on synthetic packs. |
| `runtime/render/atlas.{h,cpp}` | The engine side: stand-ins, redirect, page residency. |
| `runtime/render/atlas_check.cpp` | The draw check (`radical --probe atlas`, and the Vita probe's `pages` step). |

## The build step

```
python -I tools/vita-pack/pack.py [--format rgba4444|rgba8] [--asm <Rewind>/Assembly-CSharp.dll]
python -I tools/vita-pack/levels.py work/vita-pack/rgba4444/report.json
```

1. **Ownership check.** Before it reads the game, it runs `tools/recovered/build.py`'s `check_game`: `steam_api64.dll` must pass `radical.exe --check-steam-api`, and `GameAssembly.dll` and `global-metadata.dat` must be Steam build 24040403's.
2. **Frame table.** It reads `AssetsPack`'s static initialisers in Rewind's `Assembly-CSharp.dll`: 1,211 image rows and 60,324 frames. The default input is `build.py`'s recover output (`work/recovered/rewind/assemblies`); the port's `work/recover/assemblies` is the same.
3. **Packs.** It reads the twelve `TexturePackN` TextAssets from the game's `resources.assets`.
4. **Scene data.** It reads the port's `tools/downgrade/atlas/scenes.json` in place: which images each scene draws, from the port's static analysis. It names game members only, but it stays in the port.
5. **Packing**, as in the port:
   - Distinct frames are sorted by the set of scenes that use them.
   - They go into 1024×1024 pages with 2 transparent texels around each rect.
   - A frame too big for a page gets a power-of-two page of its own.
6. **Output**, in `work/vita-pack/<format>/`:
   - `atlas.bin`, the manifest (format in `pack.py`'s docstring);
   - `pNNN.bin`, the pages;
   - `report.json` and `memory.md`.
7. **Read-back check.** Every rect of every pack is read back through `atlas.bin` and the written pages and compared byte for byte with its pack, rounded for RGBA 4444, transparent border included. Any difference stops the run.

Result (both formats): 25,952 distinct rects, no two of which overlap in a pack, in 107 pages (22 oversize). That is 514 MiB as RGBA 4444 and 1,028 MiB as RGBA8, with 68% fill. The check compared 25,952 rects: 0 differ, 0 border problems. A run takes about 60 s; a second run rewrites nothing. The per-scene table equals the port's, page for page.

### Page formats

- **RGBA 4444 (default, for the Vita).** One little-endian u16 per texel in GXM's `U4U4U4U4_ABGR` layout: R in bits 0-3, A in 12-15. Rows run bottom first, as Radical keeps Texture2D rows, so the GXM backend uploads a page as it is (`Format::RGBA4`, linear). Each channel is rounded to nearest, `(v * 15 + 127) / 255`, the same rounding as `gxm::pack_rgba4444`. On PC, where D3D11 has no matching format, a page is expanded at load to RGBA8 with each nibble × 17, the value the GPU reads.
- **RGBA8 (`--format rgba8`).** Exact. Used for render checks against the unmodified packs.
- **RGBA 4444 is lossy for this art.** The port's console test judged it visually lossless, but the art isn't 4-bit: rounding changes 24% to 99.5% of the visible pixels in a pack. Byte-for-byte checks of 4444 pages therefore compare against the pack rounded the same way.
- **DXT (UBC)** was not taken. The port saw artifacts with DXT5.

### Why every page side divides 4096

Two of the four meshes `BitmapData.CreateMultiMeshFrames` bakes per frame use every UV minus 1.0, and read the right texels only because the packs wrap with Repeat.

A page side W always divides 4096: pages are 1024, or a power of two up to 4096. A UV moved into the page (below) is therefore off by a whole number of page widths at most, and Repeat lands it on the same texel.

## The engine side

`radical.exe --atlas work/vita-pack/rgba4444 [--atlas-budget <MiB>]` (`RADICAL_ATLAS_STRICT=1` for the strict fallback below).

- **Stand-ins.** `ImageConversion.LoadImage` checks the bytes it is given against the manifest's packs, by size and CRC-32. On a match it decodes nothing. The Texture2D becomes that pack's stand-in: 4096×4096, with no pixels and no device texture.
- **Redirect.** A mesh draw whose `_MainTex` is a stand-in goes to the page:
  - The rect holding the mesh's UVs is looked up in a 64-texel grid index of the pack. First the bounds' centre is moved into 0..1 by whole units.
  - The draw then uses a copy of the mesh whose UVs are moved into the page: `u' = (u·4096 + px − x) / W`, and the same for v. It is computed in double and rounded once, so UVs on whole texels stay exact.
  - The page becomes the draw's texture, with the stand-in's filter and wrap modes.
  - Copies share every other channel's interned blob with the source. They are made once per mesh and dropped with it, or remade if its data changes.
- **Where redirect happens.** Camera-queue draws (`Graphics.DrawMesh`) are redirected when the camera draws them, because a material's own texture is read then, as in Unity. `Graphics.DrawMeshNow` draws are redirected at the draw, from `SetPass`'s properties.
- **Residency.**
  - A page loads at its first draw: read from the folder, then uploaded.
  - Pages stay while they fit `--atlas-budget`, counted at their size in the manifest, so the figure means the same on PC.
  - Past the budget, the least recently drawn pages go first. Pages bound in the camera queue being drawn are kept until the queue is flushed, because a batch holds their device textures until then.
  - With no budget, pages stay once loaded.
- **Draws that map into no rect.** There is one in T2D: `BitmapData.fillRect`. It is a quad with UVs 0..1, drawn with ColorTransformShader at `_Color` 0, so its output is `_Coloff` whatever it samples. It draws with whatever texture the material held last.
  - Such a draw gets the shader's default texture, and is logged once per pack with its UV bounds.
  - With `RADICAL_ATLAS_STRICT=1`, it decodes the whole pack instead (below), to check that nothing visible depends on it.
- **Anything else that reaches a stand-in's texels** decodes its pack, as the game would have, and says so once per pack. That covers GL, `Blit`, another texture slot, `Apply`, and unmapped draws under strict mode. Drawing is then the same, and only memory differs. In the runs below, no pack was decoded.
- **Stats.** Every 300 frames the log has an `atlas` line: pages and MiB drawn in the window, resident pages, peak, loads and evictions. At the end it has a `run` line: loads and their time, evictions, peak, redirected draws, mesh copies, unmapped draws, packs decoded whole.

### Why the engine and not code rules

The port changes the game's IL. R1 to R6 replace the frame table, the pack loading and the draws' texture lookup, and add scene hooks into its `T2DCompat.Atlas` class. Radical does it in the engine instead, for these reasons:

- **It is exact by construction.** Every draw either maps into one rect, whose texels are moved without resampling, or falls back to the pack itself. Nothing depends on the port's static scene analysis being complete. A frame the analysis missed only costs a page load at its first draw. In the port, such a frame logs a miss and loads late.
- **It doesn't touch the recovered code.** `build.py`, `RecoveredRepairs.cs` and `gate.txt` are unchanged. There is no new assembly to compile, root and link, and no Unity 2018.2 or PS Vita API to port (the port's `Atlas.cs` uses `UnityEngine.PSVita.Diagnostics`, `Resources.LoadAsync` and tiles).
- **Both builds draw the same.** The shipped `GameAssembly.dll` and the recovered one make the same calls, so `compare.py`'s call-by-call comparison stays meaningful with the repack on.
- **The draw check can run without the game.** It is an engine probe: `--probe atlas` on PC, and the `pages` step on Vita3K.

What it costs: the engine does not know the game's scenes. Pages load at their first draw, not when a scene starts as in the port. Loading ahead of a scene (below) is left for later.

## Memory per level

Pages each level draws from, by the scene data: the static figure the port's table gives. Levels are in `docs/coverage.md`'s order. Made by `levels.py`.

| # | Level (id) | Scene | Pages | Oversize | MiB as RGBA 4444 | Port's table (MB) | MiB as RGBA8 |
|---|---|---|---|---|---|---|---|
| 0 | Desert Town (11) | L11 Desert Town | 17 | 2 | 36 | 36 | 72 |
| 1 | Cyberdyne Research (13) | L13 | 24 | 1 | 78 | 78 | 156 |
| 2 | Cyberdyne Factory (12) | L12 | 22 | 3 | 110 | 110 | 220 |
| 3 | Future War 1 (0) | L00/16 | 22 | 2 | 80 | 80 | 160 |
| 4 | Future War 2 (4) | L04/17 | 24 | 1 | 78 | 78 | 156 |
| 5 | Biker Bar (1) | L01 | 16 | 2 | 32 | 32 | 64 |
| 6 | Truck Chase (2) | L02 | 18 | 2 | 40 | 40 | 80 |
| 7 | Hospital (3) | L03 | 22 | 1 | 58 | 58 | 116 |
| 8 | Cyberdyne HQ (level 5) (5) | L05-07 | 21 | 1 | 72 | 72 | 144 |
| 9 | Cyberdyne HQ (level 6) (6) | L05-07 | 21 | 1 | 72 | 72 | 144 |
| 10 | Cyberdyne HQ (level 7) (7) | L05-07 | 21 | 1 | 72 | 72 | 144 |
| 11 | Freeway Chase (8) | L08 + Tanker Chase | 26 | 2 | 72 | 72 (with Tanker Chase) | 144 |
| 12 | Steel Mill (9) | L09 | 24 | 1 | 78 | 78 | 156 |
| 13 | Police Station (14) | L14 | 20 | 1 | 46 | 46 | 92 |
| 14 | Future War 4 (15) | L15 | 23 | 2 | 82 | 82 | 164 |
| 15 | Future War 3 (10) | L10/18 | 24 | 1 | 78 | 78 | 156 |
| 16 | Future War 1 (story) (16) | L00/16 | 22 | 2 | 80 | 80 | 160 |
| 17 | Future War 2 (story) (17) | L04/17 | 24 | 1 | 78 | 78 | 156 |
| 18 | Future War 3 (story) (18) | L10/18 | 24 | 1 | 78 | 78 | 156 |

- Against the 768 MiB of RGBA32 packs today, every level fits in 32 to 110 MiB as RGBA 4444. The worst is the Factory, whose three oversize layers are 72 MiB of it.
- As RGBA8 the Factory would be 220 MiB, which doesn't fit. RGBA 4444 is the Vita's format.
- With residency driven by draws, a level holds what it has drawn since the budget last evicted, at most the budget. Its working set is what it actually draws, at most the figure above plus pages the analysis doesn't place in the level.

**The levels have not been run with the repack.** The recovered PC build doesn't tick yet: InControl's set-up throws in `UnityMain.OnEnable` (`docs/recovered.md`, gap 9), and `UnityMain.FixedUpdate` then throws a `NullReferenceException` every frame, so the game stays on its first splash. The shipped DLL quits at frame 0 (`SteamAPI_Init() failed`), and `--ignore-quit` isn't used to get past that.

So the measured working sets per level (the `atlas` lines), and the screenshots with the repack on and off in the levels, wait on the InControl fix (branch `recovered/incontrol`). The commands are below.

## Verification

### The draw check (PC, D3D11)

```
RADICAL_WINDOW=hidden RADICAL_AUDIO=null build/radical.exe --game "<T2D folder>" --probe atlas --atlas work/vita-pack/rgba8
```

For every rect of every pack (25,952), in each variant, the check draws the rect as a T2D frame quad twice into a 4096×4096 render texture: once with the pack decoded by `LoadImage` as the game decodes it, and once with the stand-in, so from the page. It reads both back and compares them.

- It uses `Unlit/NormalShader`, point filtering and Repeat, through `Graphics.DrawMeshNow`'s path.
- The variants are all eight flips and −1 shifts at 1:1, then 1.37×, 1.37× with hflip and −1, 0.61× rotated 30°, and 1.5× rotated −17° with vflip and −1.
- With 4444 pages, the pack's texels are rounded the same way first.
- `RADICAL_ATLAS_CHECK_PNG=<folder>` writes the first target of each variant both ways.

| Pages | 1:1, 8 variants × 12 packs | Scaled and rotated, 4 variants × 12 packs | Probe |
|---|---|---|---|
| RGBA8 | 96 of 96 identical, 0 pixels differ | 0.00% to 0.05% of drawn pixels differ | 145 passed, 0 failed, 18.5 s |
| RGBA 4444 | 96 of 96 identical, 0 pixels differ | the same range | 145 passed, 0 failed, 21.3 s |
| RGBA 4444, `--atlas-budget 24` (113,547 page loads and 113,535 evictions during the check) | 96 of 96 identical | the same | 145 passed, 0 failed |

- Under the 24 MiB budget, the 200 loads of the 32 MiB pages go over it. A page bigger than the budget still loads; the run line counts these as "loads over budget".
- At 1:1 a quad samples texel centres, and the page draws are byte-identical to the pack draws in every flip and shift. That includes the −1 shifts that depend on Repeat.
- Scaled and rotated quads sample anywhere in a texel. There, 0 to 9,118 pixels of 0.2 to 20 million per pack and variant fall on the other side of a texel edge: the UV's float rounding differs between pack and page coordinates. The worst pass is pack 8 at 1.37× with hflip and −1: 9,118 of 16.6 million, 0.055%.
  - At a rect's edge the neighbour is the page's transparent border instead of the pack's neighbour, so the difference can be a whole pixel (max 255).
  - The port measured the same effect for its tiles: 0.016% at 1.37×.
  - These figures are reported, not required.

### On GXM (Vita3K on green)

```
bash tools/vita-pack/stage.sh            # atlas.bin and the 31 pages pack 0's rects use, to ux0:radical-data/atlas
bash tools/vita-engine/build.sh && bash tools/vita-engine/emu.sh --seconds 240
```

The probe VPK's new `pages` step:

- It opens the staged manifest, makes pack 0 a stand-in, and uploads the pack itself as RGBA 4444 (`gxm::pack_rgba4444`).
- It runs the same check into a 1024×1024 target. 195 of pack 0's 197 rects fit.
- It runs before the probe's own atlas decode, because two 4096² decodes in one run don't both find 128 MiB of contiguous C heap.

Runs `work/vita-engine/emu/20261130-020333-i42` and `-021759-i42` (the final code):

- **Results:**
  - All 8 variants at 1:1 are identical: 561,289 pixels each, 0 differ.
  - Scaled and rotated: 11 to 1,560 of 0.2 to 1.3 million pixels differ (0.005% to 0.15%).
  - All 43 probe checks pass.
- **Loads:**
  - 31 RGBA 4444 pages loaded from ux0 and uploaded to CDRAM: 62 MiB in 167 ms, 13 to 14 ms at worst for a 2 MiB page.
  - That is on the emulator, not a console.
- So GXM samples the pages as the manifest lays them out: nibble order, row order, linear stride and Repeat on 1024² and smaller pages.

### In the game (PC, recovered build)

The recovered build from main runs, with the level-1 input script, for 3,100 frames, with `RADICAL_FIXED_DT=1`, hidden and silent. It runs three ways: repack off, RGBA8 pages, and RGBA 4444 pages. The game never gets past its first splash (above). In each frame:

- One draw maps into a rect: the splash's frame from pack 1, adopted at `LoadImage`. It is drawn from one page (2 MiB as RGBA 4444) through one mesh copy.
- One `fillRect` takes the default texture.
- 3,099 of each in all. No pack is decoded whole.
- The screenshots at frames 60, 119, 600, 1,200, 2,000 and 3,050 (back buffer and `cam_rt`) are black in all three runs. In each format, all 12 are byte-identical to the run with the repack off. That says little, since the splash never fades in.

Once the recovered build ticks, the same runs give the title screen and level 1, and `run_levels.py` gives all 19 levels:

```
build/radical.exe --game "<T2D>" --frames N --game-assembly work/recovered-build/x64/GameAssembly.dll \
    --il2cpp-data work/recovered-build/x64/Data/il2cpp_data --atlas work/vita-pack/rgba8      # and without --atlas
```

`run_levels.py` would need `--atlas` passed through, like `--game-assembly`.

## What's left

1. **Runs in the game**, after the InControl fix: the title screen and level-1 screenshots on and off (RGBA8 must be byte-identical; RGBA 4444 differs by the rounding), and `run_levels.py` with `--atlas` for each level's measured working set, loads and evictions. Then compare those with the table above.
2. **Loading ahead.** On the Vita a page loaded at its first draw stalls that frame. On Vita3K a 2 MiB page took up to 14 ms; on the console, the port measured about 100 ms a MB for texels read at the draw. The port's answer is scene keys: the App class, `Game.loadScriptByLevelID` and `GameMap.loadFile`, with a prefetch during the briefing and loads during fades. The engine can read `Main.app`'s class each frame, as the progress lines do, and could then load that scene's pages from the scene data. That needs the scene keys in the manifest (the port's `scenes.bytes` has them) and a background loader.
3. **A budget on the Vita**, from free CDRAM as the port does, with overflow to LPDDR. Pages are uploaded whole: the port's 1024² tiles for oversize pages, which spread the Factory's 32 MiB layers, aren't needed while pages load at once, but would be for background loads.
4. **The stand-in keeps a copy of its pack's PNG** (1.2 to 1.5 MiB each, 18 MiB for twelve) for the fallback. On the Vita it could be read again from `resources.assets` instead.
5. **Mesh copies** are engine Mesh objects (about 240 bytes each plus a UV blob), one per frame mesh drawn. A level draws a few thousand at most. T2D's 154,000 baked meshes are untouched.
