# Radical's engine on the PS Vita

Radical's C++ engine (`core`, `serialize`, `assets`, `render`, `audio`, `input`, `player`, `scripting`, and `bindings`) builds cleanly with the open `vitasdk` and drives the Vita's `sceGxm`, `sceAudioOut`, `sceCtrl`/`sceTouch`, and GXP shaders compiled on the Vita by `SceShaccCg`. This page covers the Vita platform layer, the `sceGxm` rendering backend, GXP shader precompilation and runtime compilation, and the standalone engine probe VPK (`hosts/vita/main.cpp`, title `RDCL00010`). Full game VPKs — built with `dn2cpp`, Radical's only Vita AOT backend — are documented in [vita-game.md](vita-game.md) and [aot-runtime.md](aot-runtime.md), and the GC's Vita layer in [vita-gc.md](vita-gc.md); the earlier Unity `libil2cpp` Vita track is retired.

## What is where

| Path | What |
|---|---|
| `runtime/core/platform.h`, `platform_win32.cpp`, `platform_posix.cpp`, `platform_vita.cpp` | Clocks, sleeping, process memory, display modes and directories |
| `runtime/serialize/io_vita.cpp` | `default_file_system()` on the Vita: `sceIo`, one `sceIoPread` per read, 64-bit offsets, no stdio buffer (PC keeps stdio). The loader's files share a budget of 56 descriptors (`fd_pool.h`, `pooled_fs.h`): the asset database keeps every file of the game, and a console gives a process about 64, too few for a large game's data (past them every `sceIoOpen` fails with 0x80010018, EMFILE, the shader compiler module's too). A file reopens when it is next read, the least recently read idle one closing first; a read waits when every descriptor is in use. Descriptors other code keeps open (the game's streams through the Win32 shim, the texture pack's containers) come out of the budget (`vita_open(..., held)`), and an open that still fails with EMFILE, the pool's or another's (`vita_open`, the shader compiler's module), gives back an idle descriptor and tries again. Small serialized-file reads share a multi-stream block cache (`block_cache.h`, `std::malloc`-backed so failed resizes never trip the Vita `new_handler`: 12 MiB at start-up on the Vita via `set_initial_blocks()` / 16 MiB on PC, shrunk to 1 MiB at frame 0 end, temporarily raised up to 8 MiB during scene loads or post-startup `Resources.Load`/miss bursts with 4-frame quiet hysteresis when at least 24 MiB of free C heap headroom remains, and dropped non-blockingly under OOM; `RADICAL_IO_CACHE_BLOCKS` and `RADICAL_IO_CACHE_POST_STARTUP_BLOCKS` override them). The log's `descriptors at frame 0 end` line has the counts. `RADICAL_IO_FD_CAP` overrides the budget and `RADICAL_IO_FD_LIMIT` fakes a process limit, on PC too, where the cap turns the pool on (see `pooled_fs.h`) |
| `runtime/gfx/gxm/device_gxm.cpp` | The `sceGxm` backend of `gfx::Device` |
| `runtime/gfx/gxm/shader_compiler.cpp` | Cg to GXP at run time through `SceShaccCg`, with a validated on-disk cache |
| `runtime/gfx/gxm/gxm.h` | Backend extensions: memory figures, GPU-wait time, RGBA4444 packing, shader compiler |
| `runtime/render/program_source.{h,cpp}` | Where a pass's device programs come from: DXBC on PC, Cg on the Vita from the registry ([vita-shaders.md](vita-shaders.md)) |
| `runtime/render/builtin_cg.cpp` | Radical's Cg programs for Unity's built-in shaders; a game's own come from its port |
| `runtime/audio/output_vita.cpp` | `sceAudioOut` output, clamped to 16 bits; reopens on error and falls back to wall-clock mixing so `dspTime` never stops |
| `runtime/input/input_vita.cpp` | `sceCtrl` and `sceTouch` in Unity's PSP2 layout, plus mouse simulation |
| `runtime/scripting/stubs_arm.{S,cpp}` | ARM icall thunks carrying the icall's index ([vita-game.md](vita-game.md)), and a no-op icall trace (`trace.cpp` is Win64-only) |
| `hosts/vita/main.cpp`, `vita.cmake` | The standalone engine probe host and its VPK (title `RDCL00010`, safe eboot) |
| `tools/vita-engine/build.sh` | Builds the probe VPK on the Vita host ([docs/local-config.md](local-config.md)) in `vitasdk/vitasdk` |
| `tools/vita-engine/emu.sh` | Runs the probe VPK on Vita3K: a thin wrapper over `tools/recovered/vita_emu.sh --probes`, Radical's one Vita3K runner (locks, results) |

## Repeat it

```
bash tools/vita-engine/build.sh [--cg <port>/recovered/cg]   # VPK, ELF and map in work/vita-engine/out
bash tools/vita-engine/emu.sh --data <name>                  # results in work/vita-engine/emu/<run>/
bash tools/vita-engine/emu.sh --keep-cache                   # the same, reading GXP from the previous run's cache
```

The probes can run against staged game `_Data` in `ux0:radical-data/<name>/Data` with type-tree schemas in `ux0:radical-data/typetrees` (on the Vita host: `<root>/data/Vita3K/ux0/radical-data/`, staged by each game's port after its build identity check). `emu.sh --data <name>` verifies the staged folder is present.

The build is plain CMake: `cmake -G Ninja -B build-vita -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake`. The toolchain file sets `VITA`, and the root `CMakeLists.txt` selects the Vita sources and `hosts/vita/vita.cmake`. `FetchContent` supplies stb, Wuffs, LZ4, xxHash, bcdec, Box2D, libogg and libvorbis.

## Building for vitasdk: platform details

- **OS abstraction (`runtime/core/platform.h`):** Timers (`QueryPerformanceCounter` / waitable timers), process memory/times, display modes, message pump waiting, and path canonicalization are isolated behind the platform layer. `_stricmp` uses `strcasecmp`, and `assets` / `audio` use `serialize::default_file_system()`.
- **Managed-free engine mode:** `managed::find_class` returns null when no managed runtime is loaded, and `assets::load` refuses only when a runtime exists and isn't initialized yet, allowing the C++ engine probes to run standalone.
- **newlib:**
  - `_GNU_SOURCE` enables `fseeko` and `strnlen` under strict `-std=c++17`.
  - `vitasdk`'s newlib `printf` does not support C99 length modifiers (`%zu` prints `zu` and shifts remaining arguments). `logf` rewrites formats on the Vita (`z` and `t` are dropped since `size_t` is 32-bit; `j` becomes `ll`; `%lld`/`%llu` work natively). Game-reachable paths (`report.cpp`, `managed_fields`) avoid `%zu`.
- **Threads:**
  - `libstdc++`'s `std::thread` requires `pthread` linked whole (`--whole-archive`).
  - `vitasdk`'s pthreads get a tiny default stack, so the probe host wraps `sceKernelCreateThread` (`--wrap`) to raise stacks to at least 256 KiB. In a game build (`dn2cpp`), Boehm GC's thread wrap is the single wrap: it sets `SCE_KERNEL_THREAD_ATTR_VM` and enforces the 256 KiB minimum stack ([vita-game.md](vita-game.md)).
  - Engine worker threads (audio output, mixer loader/streamer, texture-pack loader, async log writer) are `platform::NativeThread`s (`runtime/core/native_thread.h`). They call `__real_sceKernelCreateThread` past the GC wrap with ordinary attributes and 256 KiB stacks, so GC world stops never suspend them.
- **32-bit safety:** The serialized loader keeps 64-bit offsets throughout, and the Vita build compiles cleanly under `-Wall -Wextra`.

## The GXM backend

`runtime/gfx/gxm/device_gxm.cpp` implements `gfx::Device` on raw `sceGxm`:

- **Memory:** Two heaps of kernel memory blocks, each GPU-mapped once and suballocated first-fit with coalescing:
  - CDRAM (16 MiB blocks) holds render targets and textures; textures spill to LPDDR when CDRAM is full unless marked `fast_memory_only`.
  - LPDDR (`USER_RW_UNCACHE`, 4 MiB blocks) holds vertex/index buffers and depth.
  - Allocations of half a block or more get a dedicated block.
- **Display:** Three 960×544 A8B8G8R8 buffers in CDRAM on GXM's display queue (at most two pending). The display callback flips on vblank and waits `vsync` vblanks (`present(1)` paces at 60 Hz; `vsync == 0` still waits for `sceDisplayWaitSetFrameBuf` before returning the old buffer). The time `present()` blocks in the queue is tracked as GPU wait time. The back buffer carries an S8D24 depth surface.
- **Scenes:** A scene begins at the first clear or draw after `set_render_target`, and ends on target change, read-back, or `present`. Colour is preserved across scenes; depth is on-chip (background value 0, the far plane of Unity's reversed Z). Render targets are linear `A8B8G8R8`, `RGBX8` (backing `R11G11B10` HDR effect targets so sampled alpha reads 1), or native `R8` (`SCE_GXM_COLOR_FORMAT_U8_R`) surfaces with 32-pixel stride alignment, readable directly as strided linear textures. One `SceGxmRenderTarget` is cached per size.
- **Clear:** GXM has no native clear command, so `clear` draws a fullscreen triangle with internal clear programs (colour clipped to the viewport, depth and stencil over the full target, matching D3D11's `ClearDepthStencilView`). The stencil clear is the triangle with stencil Always/Replace and the clear value as the reference; it runs only when it changes something (the surface's stencil may be non-zero, or the clear value isn't 0), so cameras' stencil-0 clears cost nothing without a stencil user. A clear updates the surface's depth/stencil tracking only once its triangle is submitted.
  - **Lazy clears** (`RADICAL_GXM_LAZY_CLEARS=1`, off by default). A clear whose result nothing observes draws no triangle, and a pass that only clears makes no scene. The rules:
    - A full-target colour clear is pending until the scene's first draw, a partial colour clear, or the scene's end draws it. A later full clear before any of those replaces it. Two cameras that clear the screen one after the other, with nothing drawn between them, cost one clear.
    - A render target that already holds the colour from its last full clear, with nothing drawn, copied or uploaded into it since, skips the clear. A camera that clears its target and draws nothing makes a scene only on its first frame.
    - A depth or stencil clear to the background (depth 0, stencil 0) that doesn't ride on a full colour clear draws nothing. Outside a scene, the next scene starts from the background because it loads only live depth and stencil. Inside a scene it is pending (`gxm_surface_keep.h`, `defer_background_clear`): the first draw that tests or writes depth, or uses stencil, draws it first. A scene that stores while the other part is still live draws it before it ends, so a later load can't bring back what the clear replaced. If no draw uses it before the scene ends, it is dropped.
    - Output is the same as with every clear drawn. The end-of-run `gxm` log line `clears:` counts scenes that only cleared, deferred depth/stencil clears (and how many were drawn later), colour clears skipped because the target already held that colour, and colour clears replaced by a later one.
- **Programs:**
  - GXP blobs are registered with the shader patcher; vertex programs are patched per vertex layout and fragment programs per blend state, cached by per-program serial number.
  - `create_program` receives a `gfx::ProgramLayout` built in `render/shader.cpp` from Unity's serialized reflection data, mapping constant-buffer members and samplers by name. `set_constants` retains each slot's bytes and draws push uniform data via `sceGxmSetUniformDataF`. Missing uniforms read 0 and missing samplers bind white, each with one warning.
- **Vertex input:** GXP attribute semantics (`POSITION`, `TEXCOORDn`, `COLOR`, etc.) match mesh channels like D3D11. Missing channels read a stride-0 constant stream (zeros, or white for colours). Base vertex is applied by offsetting stream addresses. Non-indexed draws use a fixed `0..65535` index buffer. Line strips are expanded to line lists (preserving 16/32-bit index width) before starting the scene.
- **Pipeline state:** Maps ShaderLab blend factors/ops (including min/max) and write mask, depth test/write, cull (with winding flipped for render-to-texture), depth bias, scissor (`region clip`), and stencil.
  - **Stencil** (`PipelineState::stencil`): test, fail/depth-fail/pass ops, reference, read and write masks. Unity's CompareFunction and StencilOp values are in GXM's order, so they map one to one. Faces are set two-sided only when the pass gives them different state; D3D's front face (`front_ccw`) goes on the GXM state that reaches that winding. GXM's front state reaches the triangles that are clockwise on the target (y down), the ones `SCE_GXM_CULL_CW` removes; `front_ccw` already carries the render-to-texture flip, as it does for culling, so the back buffer and render targets need nothing else. The stencil probe checks it for both targets, both windings, and culling alongside (measured on a console, 2026-12-11). Stencil needs a depth surface with stencil bits (the back buffer's, D24S8, and D32FS8 drawn as S8D24); on a colour target with no depth target, or a D16/D32F one, stencil state changes nothing, as on D3D11 with no stencil view. A draw without stencil makes no stencil call until a stencil draw has run (`stencil_dirty_` then resets the default once), so a game that never uses stencil pays nothing.
  - **Depth and stencil across scene splits:** GXM keeps depth and stencil on chip and starts each scene from the background (depth 0, stencil 0), so a target change or read-back would lose what D3D11 keeps. Each depth surface has a `SurfaceKeep` record: whether depth/stencil may differ from the background (`depth_live`, `stencil_live`) and whether a non-storing scene dropped them (`depth_lost`, `stencil_lost`); clears reset them. A surface switches to force-store (`sceGxmDepthStencilSurfaceSetForceStoreMode`) from its first stencil use, or from the first draw that tests depth or reads stencil a split dropped (counted as a `lost test` and logged once per surface). A storing scene force-loads only while depth or stencil may differ from the background. GXM reads both modes at `sceGxmBeginScene`, so a scene already running at a surface's first stencil use ends there if its depth is still the background (nothing lost), and otherwise keeps running so the mask tests depth on chip. Surfaces cleared before they're tested keep GXM's defaults and make no setter call. The end-of-run `gxm` log line counts stencil state calls, kept/loaded scenes, scenes that dropped depth or stencil, and lost tests.
    - **What a kept surface's store costs.** Once kept, a surface's scenes store its depth and stencil whether or not a later scene loads them: the store mode is fixed at `sceGxmBeginScene`, before the device knows whether the scene will be split, and a scene that ends with live depth or stencil the renderer still uses must have stored them. On its own, a store and load costs a 960×544 scene about 1 ms (the GPU bench's "stencil kept" scene, `hosts/vita/gpu_bench.cpp`). In a real frame it overlaps the scene's fragment work. An upper bound measured on a console (2026-12-11, Rubinite's `RubFightBench`, `RADICAL_GPU_PROFILE=gpu`, A B B A), with every store and load turned off by a temporary test switch (wrong whenever a split needs them, so it only bounds the gain): `PlagueRootLevel` 14.49 → 14.32 ms of GPU time per frame (Main Camera 9.84 → 9.80 ms, the back buffer's scene 4.00 → 3.88 ms), and fps unchanged (34.16 → 34.38, within run-to-run spread); `EyesTreeLevel` within its run-to-run spread (11.1–13.2 ms either way). Storing exactly when a later scene loads would mean recording each scene in a GXM deferred command list and choosing its store mode when the scene is submitted, which is a large change to the device for at most ~0.2 ms here, so it isn't done.
- **Textures:** Linear mip-0 support for RGBA8, BGRA8, R8, RG8, R16F, RG16F, RGBA16F, R32F, RG32F, and RGBA4444; swizzled power-of-two UBC1/3/4/5 for BC1/BC3/BC4/BC5 (y-first Morton, staged in L1 tiles for sequential CDRAM writes). Power-of-two uncompressed textures can also use swizzled storage. Square power-of-two cubemaps use `sceGxmTextureInitCube` (`create_cubemap`, selecting the first supplied mip within a preferred side limit of 256 uncompressed / 512 block-compressed, overridable via `RADICAL_VITA_CUBEMAP_MAX_SIZE`; cubemaps without sufficiently small supplied mips can exceed that preference up to the device limit). Paletted textures support `P4_ABGR` and `P8_ABGR` at mip 0. Samplers configure filter and wrap per draw (NPOT linear textures clamp).
- **Copying into CDRAM** (`RADICAL_GXM_COPY_BENCH=1` logs these at init; a console, 4 MiB): `memcpy` from the C heap 17 ms (240 MB/s), `sceClibMemcpy` 11–17 ms, `sceDmacMemcpy` from the C heap 13 ms (the kernel cleans the source from the caches; the bytes arrive intact), `sceDmacMemcpy` from an uncached main-memory block 6 ms (700 MB/s). Swizzling 4 MiB of DXT1 takes 46–50 ms whether it writes CDRAM or cached memory: its cost is the CPU's, not CDRAM's. A staged texture image (texture-subst.md, "Staging ahead of first use") is therefore swizzled on the read-ahead thread into an uncached block and DMA-copied (`upload_device_image`; `RADICAL_GXM_IMAGE_COPY=memcpy` or `clib` to compare).
  - **Mip chains:** a swizzled texture (power-of-two sides: the block formats, and uncompressed ones of at least 8×8) holds the mip chain its data carries: the asset's own (its import settings made it), or a port's substitution pack's. Levels follow each other in GXM's layout (`gfx/gxm/gxm_mips.h`), down to where the shorter side reaches 1. GXM samples the levels written from 0 on, without a gap, so a texture made with mips whose data has mip 0 only samples mip 0 as before. Unity's filter picks the mip filter: Trilinear blends two levels, Point and Bilinear take the nearest. Nothing makes mips on the Vita at run time (`generate_mips` does nothing): a texture imported without mips stays one level, and making a chain for one is the port's choice, at pack time. A chain costs a third more of the texture's memory; `texture_memory_for` counts it, so the texture budget and the prewarm reserve see it. Linear and tiled textures (sides that aren't powers of two, render targets) hold mip 0 only.
  - **When a chain pays.** The console's GPU bench (`hosts/vita/gpu_bench.cpp`, "minified 512x512 sources") draws a 512×512 source repeated across a 960×544 target, so each target pixel covers 0.9 to 7.5 source texels, without a chain and with one. Measured on a console at 222 MHz (2026-12-11), as ms per full-screen Sprites/Default pass:

    | Source | 0.9:1 | 1.9:1 | 3.8:1 | 7.5:1 |
    |---|---:|---:|---:|---:|
    | RGBA8, no mips | 0.58 | 0.59 | **1.98** | **6.83** |
    | BC3 (DXT5), no mips | 0.58 | 0.58 | 0.58 | **1.51** |
    | BC1 (DXT1), no mips | 0.58 | 0.58 | 0.58 | **0.81** |
    | any of them with its chain (Bilinear: the nearest level) | 0.58 | 0.58 | 0.58 | 0.58 |

    Trilinear costs 0.61 ms at 3.8:1 for RGBA8, and the same as Bilinear for the block formats. So a chain pays for an uncompressed texture drawn at about 3:1 or smaller, and for a block-compressed one only from about 6:1 on. Up to 4:1 a DXT texture without mips costs the GPU nothing more. A texture drawn at 2:1 or less gains nothing from a chain, whatever its format, and its chain costs a third more memory. A port makes a chain at pack time only for textures its game draws that small. For example, Rubinite's DarkRubyLevel draws its arena at under 2:1 even in the slice screen's double-width view, and its pack is DXT almost throughout, so mips would buy that scene nothing (Rubinite's `docs/vita.md`, "The slice screen's water", measures it).
  - **Dependent reads.** A read whose coordinates the fragment program computes costs a full-screen pass 0.36 ms more than the same read with the coordinates straight from the vertex stage (0.94 against 0.58 ms), with or without a chain, at every ratio. That cost is per read, so it adds up in programs with several, such as a water program that scrolls two textures by a computed wave.
  - A block format the device can't sample (`Device::texture_supported`: BC7, or BC1 to BC5 with non-power-of-two sides) is decoded to RGBA8 on the CPU at first upload, mip 0 only (`render/bc_decode.h`, bcdec), and logged once per texture.
  - The device's size limit (4096 on GXM) is checked before anything is allocated. A texture over it starts at its first mip that fits: a non-readable one skips the larger mips in the file (block formats move into the texture's pixels without a second copy); a readable one reads its whole chain for `GetPixels`. Shaders see the uploaded size in `_TexelSize` (`Texture::sampled_size`); `Texture.width`, sprite rects and UVs keep Unity's logical size. With no fitting mip, a block format is box-downscaled while it is decoded, so only the fitting size is allocated (an 8192×8192 BC7 texture takes 64 MiB of RGBA8, not 256 MiB). A non-readable texture's block data is freed once decoded. An uncompressed texture over the limit with no fitting mip logs once and isn't drawn. CPU-decoded textures cost 4× BC7's memory (8× BC1's).
- **Buffers:** Static buffers write in place with span fencing (`render/ring_space.h`). Dynamic buffers restarting at offset 0 while in flight allocate fresh memory and retire the old memory after its fence passes. `update_buffer` uses a per-frame fenced 1 MiB transient ring for immediate-mode draws and blits.
- **Fences & device loss:** Every scene ends with a fragment notification writing its sequence number (scene 1 is an already-complete sentinel; real scenes start at 2). If `sceGxmEndScene` fails or the GPU does not finish within 5 s, the device transitions to a lost state where pending fences never complete and GPU memory is never reused.
- **Read-back:** `read_pixels` finishes pending work and copies rows (swapping BGRA where needed). Between `present` and the next draw, reading the back buffer returns the frame just presented.

### Vita3K settings for read-back

Emulator-only settings configured by `emu.sh` in our test instance:
- `disable-surface-sync: false`, `memory-mapping: double-buffer`, and `async-pipeline-compilation: false`.
- Because Vita3K keeps rendered surfaces in host memory until the guest touches a page and ends a later scene, `read_pixels` touches every page of render targets / the screen and runs two empty sync scenes (each followed by `finish()` and a short wait). `finish()` also waits on the last scene's fragment notification.
- On a real console, the GPU writes memory directly; read-back is test tooling only and never runs during normal gameplay.

## Shaders: the route and what it needs from the user

Shipped PC games carry D3D11 DXBC, so every PS Vita pass runs Cg compiled to GXP by `SceShaccCg` ([vita-shaders.md](vita-shaders.md)).

- **Program registry:** Radical's built-in programs (`runtime/render/builtin_cg.cpp`) cover Unity's built-in shaders and TMP SDF. A game's custom shaders come from its port via `vita.cg_programs` (and `tools/vita-engine/build.sh --cg <dir>` for the probe VPK). Each program is compiled with the variant's keywords defined plus `HAS_<name>` for each constant in the game's reflection data.
- **Batching check:** The game's DXBC still governs `canonical_object_transform` batching eligibility; matrices are declared as four `float4` columns (`c0*x + c1*y + c2*z + c3`).
- **Shader preparation and runtime fallback (`shader_cache.cpp`, `shader_compiler.cpp`):**
  - Nothing compiled goes into the repository: no Sony SDK is involved at build time and no GXP blobs are committed.
  - Release builds compile on the Vita. With `--first-launch-shaders`, the host reads `app0:cg-jobs.bin`, resumes interrupted work and prepares a writable `ready.bin` before gameplay. See [Vita shaders](vita-shaders.md) for worker selection and cache reuse.
  - For local development, `SceShaccCg`'s output is device-independent. `tools/recovered/precompile_shaders.py` (or `tools/recovered/build.py --arch armv7 --precompile-shaders`) enumerates every needed variant from the game's data (`radical.exe --export-cg-jobs`, covering all built-in and game Cg variants, cross-variant pair alternates, and GXM's internal clear / deferred / shadow programs), compiles them natively on PC via an optional local `psp2cgc` executable when available (`--backend auto`, falling back to `SceShaccCg` in Vita3K on the Vita host), validates them against `gxm::validate_gxp()`, and packs the resulting RGXC blobs into a single indexed `RGXP` pack shipped in the build output and VPK as `app0:shader-cache.bin` (avoiding per-file PFS open latency on `app0:` and keeping VPK installation fast).
  - At run time, `gxm::compile()` checks `app0:shader-cache.bin` (or an `app0:shader-cache/` folder) first (verifying magic, cache schema, key, FNV-1a checksum, and `gxm::validate_gxp`), keeping the small pack (~0.4 MiB) resident in memory so post-frame-0 scene loads resolve without PFS opens on the main thread, then checks the writable runtime cache in `ux0:data/radical-game/<title>/shader-cache/` (which also checks the local compiler identity). The `package` stage stamps the digest of Radical's shader sources into `build-info.json` and provenance so the `vpk` stage refuses stale packs.
  - `ur0:data/libshacccg.suprx` is loaded lazily via `sceKernelLoadStartModule` when preparation or a runtime cache miss requires compilation, and every miss is logged with its key, shader, pass, stage, and defines so the build's variant list can be kept complete. When a game has zero runtime compiles, `libshacccg.suprx` is never loaded at all, saving its module memory on the console.
  - Every cached GXP passes `gxm::validate_gxp` (verifying header size and every internal table offset against the blob length, because Vita3K's `sceGxmProgramCheck` only checks the magic). Corrupt or rejected runtime-cache entries are deleted and recompiled once.
- **Console requirement & testing discipline:** Install `libshacccg.suprx` in `ur0:data/` or `ur0:data/external/` for releases. Never run exhaustive shader-compilation sweeps on a real console — bulk shader compilation runs on PC / Vita3K and the console is reserved for real game frame-time, memory, and audio checks (`AGENTS.md`).

## Engine probes and measurements

`hosts/vita/main.cpp` drives the C++ engine directly (no managed runtime) to validate Vita subsystems in isolation:
- **Core GXM & shaders:** device init, first-scene fence semantics, `builtin-cg` compilation of built-in shaders, GXP cache validation and corruption recovery (`validate_gxp`), render-target + blit + sprite batching, RGBA4444 packing and swizzled BC1 upload, 32-bit line-strip expansion, and deterministic back-buffer read-back.
- **Assets, audio & input:** `AssetDatabase` open with type-tree schemas, `sceAudioOut` PCM and runtime-rebuilt Vorbis playback, and multi-touch phase + mouse-simulation (`simulateMouseWithTouches`) state transitions.
- **Stencil:** on 64×64 targets with D24S8 depth, `UI.Mask`'s nested push/child/pop passes as `MaskUtilities`/`StencilMaterial` build them, a stencil-only clear mid-scene, IncrWrap and Invert, two-sided state and Cull Back/Front on both windings (render target and back buffer, `front_ccw` false and true), and a colour-only target where a Never test still draws; camera clears and plain draws on a target no stencil draw has used make no stencil call; a first mask begun mid-scene survives a target switch and a read-back; opaque depth written before a target's first mask still rejects a farther masked quad; and on D24S8 and D16 targets a split's dropped depth/stencil is counted once, then survives the next round. Each quadrant's centre is read back and compared.
- **Synthetic texture-pack checks:** budget enforcement, CDRAM reclaim (`gfx::set_reclaim_handler`), zero-budget fallback, digest verification, and background group preloading ([texture-pack.md](texture-pack.md)).
- **Measurements:** The probe log reports binary sizes, init timings, shader compile vs. cached load times, per-frame CPU work and pacing, device draw/variant counts, audio clamping, and kernel/C-heap/CDRAM/LPDDR memory usage. Note that Vita3K numbers (dynarmic + lavapipe) are not console numbers.

Per-game probe runs, screenshots, shader timings, and memory plans live in each game port repository's `docs/` (for example, `t2d-radical/docs/` and `rubinite-radical/docs/`).

## Unity 2018 and Radical CPU benchmark

On one PS Vita (2026-12-14), running 2,000 `Update` callbacks and updating 1,536 transforms took **7.47 ms on Radical
and 11.24 ms on Unity 2018** at the median. In that combined workload, Radical spent 50.0% less time in the callbacks
and 23.6% more in the transform loop. Together the two operations took **33.6% less time**.

The benchmark built a blank scene with a black camera and created the objects at runtime. It ran each workload alone,
then both in the same frame.

- **Callbacks.** Each of 2,000 components ran 96 xorshift steps per `Update`. The timer spanned the first callback's
  entry through the last callback's checksum, including dispatch between calls.
- **Transforms.** In `LateUpdate`, the script wrote `localPosition` and immediately read world `position` on each
  of 1,536 children under 48 parents. The timer included the world-coordinate checksum.

Times in milliseconds. The combined total adds the two timers **per sample** before taking percentiles.

| Workload | Timer | Player | Median | p95 | p99 | Max |
|---|---|---|---:|---:|---:|---:|
| Combined | Total | Unity 2018 | 11.2365 | 11.420 | 11.579 | 11.850 |
| Combined | Total | Radical | 7.4660 | 8.363 | 8.712 | 8.887 |
| Combined | Callbacks | Unity 2018 | 8.7300 | 8.907 | 8.993 | 9.225 |
| Combined | Callbacks | Radical | 4.3665 | 4.774 | 4.985 | 5.181 |
| Combined | Transforms | Unity 2018 | 2.4870 | 2.602 | 2.688 | 2.775 |
| Combined | Transforms | Radical | 3.0730 | 3.573 | 3.772 | 3.941 |
| Callbacks alone | Callbacks | Unity 2018 | 8.6350 | 8.797 | 8.834 | 9.204 |
| Callbacks alone | Callbacks | Radical | 4.3350 | 4.540 | 4.895 | 5.195 |
| Transforms alone | Transforms | Unity 2018 | 2.3780 | 2.521 | 2.585 | 2.636 |
| Transforms alone | Transforms | Radical | 3.0480 | 3.285 | 3.595 | 4.168 |

**Setup.** A was Unity 2018.2.19f1's Vita IL2CPP player. B was Radical `894bb8af` running Unity 6000.3.23f1 Mono
assemblies compiled by dn2cpp. The scripts differed only in the output path. Runs followed A B B A at 333 MHz CPU
and 222 MHz bus. The reported stopwatch frequencies were 10 MHz for A and 1 MHz for B.

Each run had four phases (idle, callbacks, transforms, combined), each with 90 warmup frames and 360 measured frames.
All 5,760 samples matched an independent model of the callback count, random state checksum and world-coordinate sum.
Each row pools 720 samples from two runs, with nearest-rank percentiles and no trimming. The combined medians for
the individual runs were 11.239 and 11.2305 ms on Unity, 7.537 and 7.389 ms on Radical.

**Frame pacing.** Both players requested 60 fps with `vSyncCount = 0`. Unity used its native display loop and Radical
used the screen-off black buffer. Even at idle the median interval between successive ends of `LateUpdate` was
3.236 ms on Unity and 16.668 ms on Radical. The table excludes display waits and the rest of the frame.
These timings cannot predict gameplay fps or isolate the compiler's contribution.

## Where a sprite's CPU time goes on the console

Measured 2026-12-11 on a real console in Rubinite's `EyesTreeLevel`, the fight whose rendering costs the most CPU (`RubFightBench`, `RADICAL_FIXED_DT=50`, VPK with `--precompile-shaders`, 0 shaders compiled at run time). Window f300–950, `RADICAL_PROFILE=1 RADICAL_PROFILE_ICALLS=0`, with temporary counters inside `render_camera_scene_components` (`runtime/render/sprite.cpp`). In bench #5's profile (port `docs/vita.md`), `scene_sprites` and `cull_and_sort` together cost 4.1 ms a frame.

What a frame holds: the cull visits about 370 sprites over 2.5 camera passes, and about 230 pass the frustum. Of those, about 105 are drawn from promoted static batches (9 to 11 runs), 50 to 75 from dynamic batches (8 to 11 runs), and about 40 one at a time. The single draws are high-vertex sprites (over 64 vertices) and sprites whose material or texture differs from both neighbours.

| Stage | ms a frame | Per item |
|---|---:|---|
| Sprite cull loop | 1.26 | 3.4 µs per sprite visited |
| …of which the transform cache's check of the sprite's chain (at most; timed as a separate pass that also read each renderer's first fields) | ≤ 0.9 | ~1.45 transforms checked per sprite |
| Sort + the rest of `cull_and_sort` | 0.29 | |
| Batching scan: batch keys, mask tests (`scene_sprites` self) | 0.60 | |
| Static batch check: hash, member compares | 0.48 | ~4.5 µs per member |
| Dynamic batch vertex build | 0.31 | |
| Submission: single sprite draws | 0.97 | ~22 µs a draw |
| Submission: batches | 0.41 | ~21 µs a draw |

- **GXM's CPU share of a draw** (`RADICAL_GPU_PROFILE=1`, whose timers add to it) is 15.8 µs: patch 1.8, state 2.2, uniforms 4.7, textures 1.9, streams and draw 5.2. The rest of a sprite draw's ~22 µs is the draw plan (`execute_pass_draw_plan`) and the sprite's own path. Each of the profile's six timers costs 0.84 µs, so about 5 µs of the 15.8 is the profiler's ("What a draw submission costs", below).
- **On PC the cull costs the same cycles per sprite** (~1,500). A cycle-counter split on PC: the transform cache 43%, the bounds cache checks 18%, the frustum test 14%, sort key and push 15%, identity checks 10%. The PC visits 536 transforms a frame for about 370 sprites.

### Tried, measured, not kept

All are generic, and all kept the gate's screenshots byte-identical (17 of 17 routes). The code is on the branch `render/static-sprite-tracking-experiment`.

- **Replaying unchanged static runs.** A promoted run whose members, and the item after it, were unchanged since its last full check was submitted from its buffers without batch keys, hash or member compares. About 6.5 runs a frame replayed. `scene_sprites` went from 2.46 to 2.69 ms in EyesTree and from 1.35 to 1.44 ms in PlagueRoot: the attempt at every list position and the cheaper member checks cost more than they saved.
- **Checking a transform by `transform_version` instead of its pose.** This makes the cache's hot entry 40 bytes instead of 68 on ARMv7. The cull went from 1.26 to 1.20 ms, within run-to-run spread. Every local pose write already goes through `mark_transform_changed()`.
- **Skipping the transform cache for unmoved sprites, with an eager subtree stamp.** Marked transforms were logged, and each pass stamped their whole subtrees before the cull. PlagueRoot got far worse: frame p50 16.8 → 19.9 ms, 263 → 700 dropped frames a minute. A pose change high in a hierarchy re-stamped tens of thousands of transforms each pass.
- **The same skip with per-transform rounds.** Each write stamps the transform with the current round, each pass starts a round, and the cull walks a sprite's ancestors. `cull_and_sort` went from 1.53 to 1.44 ms in EyesTree. The scoreboard A/B (main `b33ebcc` against it, 2 to 3 runs each, A B B A) shows no gain:
  - EyesTree: 58.18 → 58.19 fps, 104 → 101 dropped a minute.
  - Nestling: 58.97 → 58.68 fps, 58 → 74 dropped a minute.
  - PlagueRoot: 57.51 → 57.33 fps, 162 → 173 dropped a minute.
  - The C heap peak rose 0.8 MiB in PlagueRoot: 4 bytes on each of 62k transforms, 8 on each of 17k sprite renderers.

What follows from these:
- An unchanged sprite's cull cost is not its transform chain. It is reading the renderer itself (about 300 bytes, its cull cache at the end) and the per-sprite logic.
- The draw side's largest cost is submission, ~22 µs a draw, half of it in GXM.
- So the next candidates are:
  - the per-draw cost of single sprite draws (the draw plan and GXM state);
  - a dense per-renderer cull record that the renderer's setters keep current. That needs every SpriteRenderer field write to go through a setter.

## What a draw submission costs on the console

Measured 2026-12-11 on a real console (444/222/166 MHz), base `86c9a74`. Two tools:

- **The submission benchmark** (`hosts/vita/submit_bench.cpp`; `tools/vita-engine/build.sh --submit-bench`, then `tools/vita-console/run.py probes`). It times 400 draws of 4×4-pixel quads in a scene and takes the median of 9 repeats. The cases: the device's `draw()` with one thing changing between draws, raw `sceGxm` calls, and GXM's precomputed states. The "mixed" cases change the vertex layout, blend, texture and transform on every draw, as a game's single sprite draws do. The "game-like" cases cycle through eight program pairs, textures and vertex buffers, with the vertex uniforms from three constant slots and a half-precision fragment uniform. Each runs twice, once with the caches warm and once with 32 KiB of other data read between draws ("thrashed", that read's own time subtracted).
- **Scenes in `RADICAL_GPU_PROFILE=gpu-split`.** The split ends a scene when the pass label or the profile stage changes, so each pass gets its own scene. A scene that has only cleared so far goes on with the next pass instead, and its first draw names it after that pass and stage. A camera's buffer is cleared before the camera's label is set (`init_temp_from_screen`), and before this change the split gave that clear its own 960×544 scene under the previous camera's name, with a full load and store a run without the profile doesn't make. In Rubinite those showed up as 2.2–2.9 ms "clear-only" `LightMaskCamera`, `CharacterMaskCamera` and `(unlabeled)` scenes, all of them Main Camera's own clear.
- **What a group of draws costs: `RADICAL_GXM_SKIP_DRAWS=<part>[,<part>...]`.** A diagnostic: draws whose fragment program's name (`<shader>#<pass>`, as the dump prints it) contains one of the parts aren't submitted, and the run logs how many it skipped. A GPU profile of the same window with and without it gives what those draws cost the GPU, including their vertices. The picture is wrong by design; never ship it in a run that's measured for anything else.
- **The profile**: `RADICAL_GPU_PROFILE=1` with `RADICAL_GPU_PROFILE_WINDOW=<first>-<last>` (a fight's `RUB_PERF_SEG` window) logs the per-draw stage times, what each draw changes, a histogram of draw times, and `sceGxmBeginScene`/`sceGxmEndScene` per scene. Each stage timer costs 0.84 µs (`platform::now()`, a syscall).

What the calls cost the CPU, warm caches (µs a draw):

| Case | µs |
|---|---:|
| `sceGxmDraw` alone | 0.35 |
| + `SetVertexStream` | 0.67 |
| + `SetFragmentTexture` | 1.02 |
| + `ReserveVertexDefaultUniformBuffer` and a 144-byte copy | 1.01 |
| + `SetVertexDefaultUniformBuffer` (our own memory) and the copy | 0.98 |
| + `Set{Vertex,Fragment}Program` (same programs) | 0.46 |
| A sprite: reserve and copy, texture, stream, draw | 2.02 |
| The same as a precomputed vertex/fragment state and draw, built ahead | 0.71 |
| The device, nothing changing | 1.34 |
| The device, a sprite (transform, texture and buffer change) | 4.45 |
| Mixed, through the device / raw calls / precomputed states built per draw | 5.66 / 2.41 / 3.11 |
| Mixed, thrashed: device / raw / precomputed built per draw / raw, recorded then replayed together | 15.5 / 7.7 / 9.2 / 4.4 |

In a game, `RADICAL_GPU_PROFILE=1` over the fight window, Rubinite's `RubFightBench`:

| Fight | Draws / frame | Scenes / frame | GXM µs a draw (profiled) | Changes per draw: vertex program, fragment program, textures, streams | Uniform bytes packed per draw (vertex, fragment) | `sceGxmBeginScene`, `sceGxmEndScene` µs a scene |
|---|---:|---:|---:|---|---|---|
| `EyesTreeLevel` | 89 | 2.5 | 15.6 | 0.64, 0.58, 0.78, 1.07 | 163, 11 | 29, 124 |
| `NestlingLevel` | 48 | 2.0 | 17.4 | 0.64, 0.57, 0.93, 1.07 | 162, 20 | 35, 123 |
| `PlagueRootLevel` | 59 | 2.9 | 18.1 | 0.71, 0.60, 1.07, 1.31 | 161, 18 | 28, 119 |

What follows:
- **Nothing of note is redundant.** The device already skips unchanged programs, state, uniform buffers, textures and streams (#402). In a fight nearly every draw changes its programs, uniforms, texture and stream: the draws that stay single are the ones whose material or texture differs from both neighbours. Without the profile's ~5 µs of timers a draw costs about 10–13 µs in a game, against 5.7 µs for the same changes with warm caches. Of the 10–13 µs, `sceGxmDraw` takes about 3.5 µs and each uniform reserve about 0.8 µs. The device's own bookkeeping is most of the rest.
- **No GXM call waits.** In 59k draws of `EyesTreeLevel`, 119 calls of `sceGxmDraw` or a reserve took over 20 µs, 8.4 ms in all: GXM's rings never filled.
- **A scene's begin and end cost about 150 µs.** With the GPU idle, the bench's scene takes 30 µs to begin (with its clear) and 80 µs to end, on a 64×64 and a 960×544 target alike. In a fight that is 0.32–0.43 ms a frame. It doesn't wait for the GPU: 1700 of `EyesTreeLevel`'s 1727 `sceGxmEndScene` calls took 100–200 µs, and 15 took longer. It is a fixed cost per scene, so only fewer scenes would cut it.

### Tried, measured, not kept

- **Precomputed states** (`sceGxmPrecomputedVertexState`, `...FragmentState`, `sceGxmDrawPrecomputed`). They are cheap when built ahead (0.71 µs against 2.02). But a game's draw changes its uniforms, texture and stream, so the states would be built per draw in GPU-visible memory, and that costs more than the plain calls: 3.11 against 2.41 µs warm, 9.2 against 7.7 thrashed.
- **Uniform buffers in our own memory** (`sceGxmSet*DefaultUniformBuffer`): the same cost as GXM's reserve (0.98 against 1.01 µs), as #402 found.
- **Deferred submission.** In the bench, recording draws and replaying their `sceGxm` calls together at the scene's end cut a thrashed draw from 7.7 to 4.4 µs. The experiment made the device do that for every draw. `draw()` kept only what can't wait (the scene, its depth and stencil tracking, the streams' memory) and recorded the rest, with the constants, textures and samplers set between draws. The recorded commands went through the device's caches and the same `sceGxm` calls when the scene ended, or before anything that reads or changes what they use. The code is on the branch `gxm/deferred-submission-experiment`. It was never merged: `RADICAL_GXM_DEFER` below exists only on that branch, and `main` reads no such variable. With it, the bench's thrashed mixed draw through the device went from 16.1 to 10.6 µs in that run, and the console's screenshots stayed byte-identical. In the game it gained nothing (one VPK, `RADICAL_GXM_DEFER=0` against the default, A B B A, `RADICAL_FIXED_DT=50`; CPU is `work_ms` without `gpu_wait_ms`):

  | Fight | fps A → B | CPU ms a frame, mean A → B | p90 A → B | Dropped a minute A → B |
  |---|---|---|---|---|
  | `EyesTreeLevel` | 57.45 → 57.50 | 15.43 → 15.68 | 18.98 → 19.43 | 154 → 146 |
  | `NestlingLevel` | 59.03 → 58.74 | 13.40 → 14.10 | 17.62 → 18.75 | 54 → 72 |
  | `PlagueRootLevel` | 56.08 → 56.19 | 16.73 → 16.73 | 19.95 → 19.66 | 242 → 236 |

  The CPU profile shows the time moving, not going away. In `EyesTreeLevel`, the zones that make draws lost 0.98 ms a frame (`scene_sprites` 2.69 → 1.95, `overlay_canvases` 0.93 → 0.69), and the zones where the replay ran gained 1.05 ms (`player: render` 0.80 → 1.54, `present` 0.72 → 1.02). The replayed draw cost 16.8 µs in the profile, against 18.6 µs for one made at once, so replaying draws back to back barely warmed anything. A game's draw is slow because each one touches different programs, textures and uniform layouts, not because the renderer's work between draws evicts GXM's.
- **The device's per-draw data in fewer cache lines** (2026-12-12, base `034fb1d`; the code is on the branch `gxm/draw-data-layout-experiment`, never merged). The A9's L1 lines are 32 bytes, and a draw's device data was spread over many of them:
  - each constant slot's size and content key sat behind its 1 KiB of bytes, one line per slot;
  - a program's draw fields were spread across the object and four heap vectors;
  - a texture's draw fields were split between its first and its sixth line;
  - the scene state cache, and the four counters every draw updates, each spanned several lines.

  The experiment changed only how that data is laid out and read:
  - it put each of those groups in one or two lines;
  - it gave each program a pack recipe, one pass front to back over its uniform buffer with no per-uniform bounds checks;
  - it skipped the guarded static the texture loop read on every draw.

  The GXM calls and their arguments were unchanged. The console's engine probes passed (8/8), and the PC gate was 18/18 identical. The submission benchmark gained a game-like case: eight program pairs, eight textures and eight vertex buffers, a draw using the next of each. Its vertex uniforms come from three slots, as Unity's cbuffers give them, with the transform changing every draw, and it has a half-precision fragment tint. µs a draw on the second console, A B B A, two runs each:

  | Case | Base | Experiment |
  |---|---|---|
  | Game-like | 8.62, 8.63 | 7.63, 7.58 |
  | Game-like, 32 KiB read between draws (less the read's 6.9) | 20.5, 20.7 | 18.6, 18.6 |
  | Mixed (one program, layout and blend change) | 5.47, 5.43 | 5.68, 5.68 |
  | Device, nothing changes | 1.31, 1.30 | 1.39, 1.40 |
  | Vertex constants change (versioned) | 2.96, 2.99 | 3.08, 3.04 |

  So a game-like draw got about 1 µs cheaper (2 µs with the caches cold). The single-program cases got 0.1–0.2 µs dearer; moving the recipe back inline in `draw()` didn't change that. In the fights, the base and experiment VPKs differed only in `eboot.bin`, run A B B A (B is the experiment) with `RADICAL_FIXED_DT=50` and unprofiled bench windows. CPU is `work_ms` − `gpu_wait_ms`, in ms a frame, mean and p90. EyesTree, Nestling and GuardianLevel2 had two rounds, eight runs per state in all; PlagueRoot and Ghost one round, two runs per state, because the console went offline. The first round's B had the recipe out of line, the second's inline (`7429a65` on the branch):

  | Fight | A: mean, each run | B: mean, each run | A, B: p90 range | A, B: dropped a minute |
  |---|---|---|---|---|
  | `EyesTreeLevel` | 14.83, 15.84, 14.66, 14.52 | 15.15, 15.18, 15.13, 14.68 | 17.6–19.7, 17.8–18.8 | 36–116, 44–68 |
  | `NestlingLevel` | 13.34, 14.24, 13.29, 14.33 | 12.99, 13.21, 13.03, 14.22 | 17.4–19.1, 17.3–18.6 | 32–76, 32–48 |
  | `GuardianLevel2` | 13.48, 13.04, 13.09, 13.18 | 12.58, 13.36, 13.74, 13.74 | 18.3–19.7, 18.3–19.6 | 52–96, 48–92 |
  | `PlagueRootLevel` | 16.19, 16.19 | 16.17, 16.10 | 19.2–19.3, 19.2–19.2 | 164–168, 160–164 |
  | `GhostLevel` | 9.46, 9.42 | 9.41, 9.54 | 11.6–11.8, 11.5–12.3 | 0, 0 |

  Every difference is inside the spread between two runs of the same state. PlagueRoot, the steadiest, moved 0.05 ms. At 50–100 draws a frame, 1 µs a draw is 0.05–0.1 ms, too little to see. So the device's bookkeeping is not where a fight's frame goes either: making it about 10% cheaper bought nothing a fight shows.

What's left:
- Fewer scenes (each costs ~150 µs of CPU), and fewer draws: batching, which is the renderer's work ("Which draws could still merge", below: they would save little).
- The device's own share of a draw: about 1 µs of it can come out (the layout experiment above), but that is under 0.1 ms a frame. The rest is GXM's work for what each draw changes.

## Which draws could still merge

Counted on PC on 2026-12-12 (base `9b36923`) with a temporary draw trace that wasn't kept. For every device draw, the trace logged:
- its camera and the renderer it was for;
- its programs, state, textures and samplers;
- every item of the camera's sorted scene list, with its material, texture, mask interaction, property block and vertex count.

The runs used Rubinite's `RubFightBench` with `RADICAL_FIXED_DT=50`, 8 frames inside each fight's bench window. A temporary build reported the Vita as the target, so the port's Vita cuts and quality ran on PC. Its draw counts are within ~10% of bench #6's console counts for `EyesTreeLevel`, `NestlingLevel` and `GhostLevel`.

| Fight | Draws / frame | SpriteMask draws | Device-identical to the draw before | Unity-mergeable sprite runs drawn as several draws |
|---|---:|---:|---:|---:|
| `EyesTreeLevel` | 86 | 8.9 | 13 | 11.5: 6 of sprites over 256 vertices, 2.5 of 79-vertex sprites, 3 of sliced sprites whose shader can't be moved to the CPU |
| `NestlingLevel` | 54 | 20 | 20 (19 of them masks) | 0 |
| `GuardianLevel2` | 64 | 0.8 | 5 | 2 (sprites over 256 vertices) |
| `PlagueRootLevel` | 66 | 2 | 3.5 | 3.5 (sprites over 256 vertices) |
| `GhostLevel` | 57 | 2 | 5 | 0 |

- **Sprites already batch.** Consecutive SpriteRenderers with the same material and texture are already merged up to 64 vertices each, so few same-material runs are left.
- **The large runs that are left are one sprite.** `2048light_fade_circle` is a 1,023-vertex tight mesh used by the beams' light sprites, in the main camera and the LightMask target. Merging them would move ~1,000 vertices per sprite through the CPU, which costs more than the draw it saves. Their draws already share everything but their constants, so merging them would save little CPU anyway (the mask test below). A full-rect mesh for that sprite in the port would cut the GPU's vertex work (3,063 indices per light).
- **SpriteMasks didn't batch at all.** Each mask is its own draw before the scene, though all of a camera's masks write only their stencil bit. `NestlingLevel`'s 20 a frame are a third of its draws.
- **The LightMask target's draws aren't dearer.** Its ~42 µs "a draw" on its frames (port `docs/vita.md`) is the camera pass divided by its draws: its own cull of the scene (~0.5 ms, "Where a sprite's CPU time goes"), a scene begin and end (~0.15 ms), and ~40 draws at the usual ~20 µs. The device patches a fragment program per program and blend state, not per target format, so a render target adds nothing per draw.

### Tried, measured, not kept: batching SpriteMasks

A mask draw is stencil Always/Replace with its bit as reference and write mask, and no colour, so two mask draws give the same stencil in either order unless one writes depth. The experiment drew the masks that share a material, texture, alpha texture, cutoff and bit as one draw. Their vertices were moved to world space on the CPU, as the sprite batcher does. When no mask on the camera wrote depth, a mask joined the first earlier batch it matched. Masks over 128 vertices kept a draw of their own. The code is on the branch `render/sprite-mask-batch-experiment` (`RADICAL_SPRITE_MASK_BATCH`); `main` reads no such variable.

- **PC.** The full gate was 15/15 identical. The `nestling-win` route with the port's Vita settings kept its screenshots and state hash byte-identical, at 43 → 27 draws a frame.
- **Console.** One VPK (radical `86e6b6a`, port `22af3c9`, `--precompile-shaders`) on the second console, `RubFightBench` `NestlingLevel`, `RADICAL_FIXED_DT=50`, unprofiled, `RADICAL_SPRITE_MASK_BATCH=0` (A) against `=1` (B), A B B A. The fight's masks are drawn only in its first ~550 frames, so the table splits the run there. CPU is `work_ms` − `gpu_wait_ms`; each cell gives A's two runs, then B's.

  | Frames | Draws a frame, A → B | CPU ms a frame, mean, A | B | CPU p90, A | B |
  |---|---|---|---|---|---|
  | 120–530 (masks drawn) | 52.0 → 32.8–33.2 | 12.06, 12.11 | 11.86, 12.15 | 14.36, 14.63 | 14.21, 16.40 |
  | 600–1200 | 46.2–49.2 either way | 12.94, 13.26 | 13.28, 14.81 | 16.84, 16.80 | 16.72, 19.35 |

  Over the bench's window (`RUB_PERF_SEG`, f331–1221): A 59.34 and 59.27 fps, 36 and 40 dropped a minute; B 59.48 and 58.54 fps, 28 and 84 dropped a minute. The second B run is slower all through the masks' absence, so it is run-to-run spread.

Taking 19 draws a frame out moved the CPU by 0.08 ms at most, about 4 µs a draw, inside the spread. The masks' draws change nothing but their constants from one to the next, and the device skips the rest (#402), so a draw like that costs the console little. The ~10–13 µs of a game's draw ("What a draw submission costs") comes from what changes: programs, textures, streams and uniform layouts. So merging pays only for draws that would change state between them. Every run the trace found still unmerged shares its material and texture, so its draws already change only their constants, and merging them won't buy a fight its frame time. The draws that do change state are neighbours in sorting order with different materials or textures, which Unity's batching keeps apart too.

## Trigger pairs in a FixedUpdate catch-up

A hit-stop's catch-up runs 15–30 FixedUpdate steps in one frame. Unity runs them too, so the step count stays, and every result must stay the same. Rounds 1–3 (#478, #488, #496) cut the per-step costs. After them, PlagueRoot's 30-step frame (Rubinite's `RubFightBench`, f583) costs about 55 ms on the console unprofiled and 62 ms profiled. `physics2d: trigger_pairs` is the largest single counter there, at about 10.5 ms.

### Where `trigger_pairs` goes (2026-12-11)

Measured with cycle counters on PC, on the bench's 24-step frame with the Vita's fixed step (port benchmark env var `RADICAL_GAME_FIXED_STEP=auto`, read by the port's bench harness rather than Radical). That frame is the same catch-up as the console's 30-step one.
- **Per step:** 110 colliders, 103 of them moved. 100 dirty triggers query, and 174 candidates pass the AABB test.
- **Verdicts:** 125 of about 126 narrow-phase verdicts per step come from #488's overlap certificates, and about 1 is a miss. The misses cost 2% of the time.

So the certificates work. The time is in the machinery around them, which runs again on every step for every moved collider:

| Part of a step | Share |
|---|---:|
| Building the scan's buckets (every collider's AABB, `ensure_step_aabb`) | 27% |
| The certificate hits (the pair's hash lookup, both motions, the margins) | 31% |
| The scans themselves (AABB tests, layer and body filters, pushing pairs) | 30% |
| Carrying unchanged pairs, collecting the dirty colliders, the dirty solids' scan | the rest |

### Tried, measured, not kept: motion certificates

The idea: a certificate per collider, on top of #488's per pair, so that a collider that has barely moved isn't tested at all.

**How it worked.**
- **An epoch's first step** tests every moved collider's pairs, as any step does, and the colliders on awake bodies that didn't move. Each of those colliders keeps where its body was and its slack:
  - the least room among its pairs: certified_overlap's room, or the AABB gap for colliders it skipped, less both colliders' rounding allowances twice;
  - capped at what a 0.5-unit gap gives, since gaps that wide aren't noted.
- **Close pairs:** its 4 pairs with the least room are checked by motion relative to the other collider's body. The worm's segments move together, so their absolute motion is far larger than their relative motion.
- **Later steps:** a collider that moved less than half its slack, and less than each close pair's room relative to the other body, counts as unchanged. Its pairs with other unchanged colliders are carried from the last step, and the scan's buckets bound its AABB from the one it had at the epoch's start.
- **Failing:** a collider that fails a check is tested on every step until the epoch ends. An epoch ends when its checks start costing more than they save.
- **The code** is on the branch `physics2d/burst-step-cost-4` (`RADICAL_PHYSICS2D_MOTION_CERTS`). It was never merged, and `main` reads no such variable.

**Checks.** Each was run on the first version, rebased onto #509:
- The full gate: 18/18 identical.
- The per-step state hash against main: identical on plague-root-win, eyes-tree-win and MRB `check`.
- A temporary build that compared every carried verdict with the full test found 0 mismatches over 7.3M pair checks (plague-root-win, eyes-tree-win).
- A unit test, which fails when any of the three rules above is broken.

**Console.** One VPK (radical `d3c3221` with the branch, port `e2ab2bf`, `--precompile-shaders`), `RADICAL_PHYSICS2D_MOTION_CERTS=0` against `=1`, A B B A, `RADICAL_FIXED_DT=50`.
- In PlagueRoot's catch-up, 94–103 of about 103 moved colliders count as unchanged on each step after the epoch's first.
- The table gives A / B for each pair of runs:

| | A (off) | B (on) |
|---|---:|---:|
| PlagueRoot 30-step frame, unprofiled (ms) | 56.0 / 56.9 | 53.8 / 52.6 |
| PlagueRoot dropped frames a minute, unprofiled | 175 / 183 | 192 / 187 |
| PlagueRoot 30-step frame, profiled (ms) | 61.9 / 63.3 | 59.4 / 58.7 |
| ↳ `trigger_pairs` | 10.9 / 10.5 | 6.1 / 6.1 |
| ↳ `step colliders` (the checks) | 2.7 / 2.7 | 4.0 / 3.9 |
| ↳ `make_events` | 4.5 / 4.7 | 4.6 / 4.6 |
| EyesTree 15-step frame, unprofiled (ms) | 30.3 / 32.6 | 31.9 / 32.5 |
| ↳ `trigger_pairs`, profiled | 0.89 / 0.79 | 1.20 / 1.23 |

A build with temporary sub-counters split PlagueRoot's `trigger_pairs`:

| Part | A (ms) | B (ms) |
|---|---:|---:|
| Dirty triggers' scans | 7.7 / 8.1 | 3.3 / 3.4 |
| Buckets | 1.9 / 2.0 | 1.1 / 1.1 |
| Dirty solids' scan | 0.6 / 0.6 | 0.5 / 0.5 |
| Carrying pairs | 0.5 / 0.5 | 1.3 / 1.3 |

**Why it isn't kept.**
- **Dropped frames don't change.** The burst frame takes about 3 ms off a ~55 ms frame, but it still spans more than three vsyncs, and its next vsync boundary is 50 ms.
- **EyesTree gets slightly worse.** Its catch-up has few colliders, so the epoch's first step costs more than the later steps save.
- **Correctness surface.** It adds a second layer of certificates to keep correct, on top of #488's.

### What's left

- **Colliders rebuilt every step.** `Pusher_*` is rebuilt as it moves relative to its worm segment, and a rebuild clears its overlap certificates (`build_seq`). So each step tests its pairs in full, including the 17-fixture wall, and then builds certificates that the next rebuild discards. These rebuilt colliders are most of the 3.3 ms left in B's dirty-trigger scans.
  - A certificate could survive a rebuild that moves the shape only a little: the collider's own shape is unchanged (`shape_version`), and only its collider-to-body affine changed. The points move by at most the affine's change times their reach, plus the radius's change, and that could be counted as motion.
- **`make_events`: ~4.5 ms per 30 steps.** It builds a TriggerStay for each of the ~80 pairs on every step.
- **Carrying pairs forward: ~0.5 ms, ~1.3 ms with motion certificates.** Each step copies each carried `Pair` (about 100 bytes with its `Event`) into a new list.

## The Animator pass in a fight

Measured 2026-12-12 on a real console, base `a210c51` (Rubinite's `RubFightBench`, `RADICAL_FIXED_DT=50`, VPK with `--precompile-shaders`, `RADICAL_PROFILE=1 RADICAL_PROFILE_ICALLS=0`, window f300–1000). `anim: animators` costs 0.90 ms a frame in `EyesTreeLevel`, 1.17 ms in `NestlingLevel` and 1.20–1.28 ms in `GuardianLevel2`. In each of the three it is one of the three largest engine counters, with the sprite cull and the sprite draws.

What the pass does, counted on PC in the same fights with the port's Vita settings on:

| Fight | Animators evaluated a frame | On the single-clip fast path | Same clip time as last frame | Slots written | Slots that changed | State machines / sampling / writes / the rest |
|---|---:|---:|---:|---:|---:|---|
| `EyesTreeLevel` | 25 | 21 | 13 | 435 | 6 | 12% / 22% / 45% / 21% |
| `GuardianLevel2` | 16 | 10.5 | 5.6 | 718 | 12.5 | 6% / 16% / 57% / 21% |
| `NestlingLevel` | 8–19 | 6–12 | 5–6 | 450–750 | 3–55 | 7–8% / 9–18% / 47–61% / the rest |

- **Most of the time is the write pass, and nearly every write changes nothing.** About 98% of the slots written already hold the value. Unity writes every bound property every frame, so a script's change to an animated property is undone. The pass must still find out whether the target differs, and that means reading the target.
- **GameObject active curves are the largest kind.** In `EyesTreeLevel`, 176 active-state slots a frame (0.8 change) take 34% of the time spent in `write_slot`. Next come float fields (65 slots), script fields (70) and Transform pose (67).

### Tried, measured, not kept: prefetching the write pass's targets

The write pass prefetched each slot's cached target ahead of it: the object's header and the field the slot writes. As in the sprite cull, this ran in two stages (slots and their blend results eight ahead, targets four ahead). The experiment was never merged: `RADICAL_ANIM_PREFETCH` existed only on that experiment branch, and `main` reads no such variable. Measured with one VPK, `RADICAL_ANIM_PREFETCH` off (A) and on (B), A B B A, on the second console:

| | A | B |
|---|---|---|
| `GuardianLevel2`, profiled: `anim: animators` µs a frame | 1201, 1277 | 1124, 1203 |
| `EyesTreeLevel`, unprofiled: CPU ms a frame (`work_ms` − `gpu_wait_ms`), mean / p90 | 14.86 / 18.28 | 14.85 / 18.04 |
| `NestlingLevel`, the same | 12.90 / 16.95 | 13.63 / 17.82 |
| `GuardianLevel2`, the same | 12.64 / 18.27 | 12.92 / 18.71 |
| `GhostLevel` (control), the same | 9.51 / 12.01 | 9.43 / 11.76 |

The pass got about 6% (0.08 ms) cheaper, less than the spread between two runs of one state, and the fights' frame times didn't move. Target cache misses are not what makes the pass slow. The cost is the work per slot, repeated on values that don't change.

The engine now skips unchanged writes in supported property domains when it can rule out external writes, shared targets and binding changes. See [`RADICAL_ANIM_SKIP_UNCHANGED`](engine-switches.md#animation) for coverage and the comparison switch. The measurements above predate this optimization.

## Pose sync after the step's own writes

After every step, `write_pose` moves each moved body's Transform to the body's pose, and every Transform move used to make the next `pose_sync` check the body and every collider on it again: about 34 bodies and 110 colliders a step in PlagueRoot (PC count), of which about 1.5 colliders a step had really moved on their body. Now a body whose Transform chain is unchanged since its own write (the same world version) is skipped, and its colliders compare the body's version and pose sequence from before those writes, so only a change below the body, or a script moving the body or its parents, checks them again. A write counts as the body's own only if nothing else changed the body's Transform chain since `pose_sync` last looked (an edit made between a step and the frame's interpolation write is still seen), and never under a parent with non-uniform scale or a tilt, or on a tilted body, where a turn moves the colliders on the body.

The skipped checks used to rebuild a few colliders for nothing. `write_pose` leaves the Transform where it is when it is within 1e-6 of the coordinate (1e-4 at x = 100), while a collider at its body's origin is rebuilt when it seems 1e-5 off it. So the player's colliders were sometimes remade up to 8.4e-5 units off their body (counted over gate routes: 18 such rebuilds in eyes-tree-win, 30 in nestling-win, 18 in plague-root-win, 1630 in MRB `check`, none more than 8.4e-5 off). Those rebuilds are gone. The routes' traces part late (nestling-win from f3211, eyes-tree-win from f5023, MRB `check` from f4991), with the same deaths.

Console, on the first version (before those two conditions; the PC sync zone is the same with them: 5.4–5.6 ms before, 5.3–5.8 after, against main's 12.0–12.3 over the same window). Second console, one VPK with a temporary A/B switch, A = main's sync, `RADICAL_FIXED_DT=50`, unprofiled, A B B A A B; 2026-12-12):

| | A (3 runs) | B (3 runs) |
|---|---|---|
| PlagueRoot fps | 57.03, 57.01, 56.61 | 57.34, 57.27, 57.31 |
| PlagueRoot dropped a minute | 184, 188, 216 | 164, 172, 168 |
| PlagueRoot 30-step frame (ms) | 55.5, 55.2, 55.9 | 51.5, 52.1, 51.8 |
| PlagueRoot CPU a frame, mean (ms) | 16.47, 16.47, 16.63 | 16.27, 16.26, 16.21 |
| GuardianLevel2 fps (control, A B B A) | 58.82, 58.68 | 59.14, 58.05 |

## A Physics2D query on the console

Rubinite's `ColliderTrigger` asks `Collider2D.Overlap` (`overlap_collider`) two or three times a frame with a wide box
and a `ContactFilter2D` of a few layers and triggers. On the console that cost about 190–210 µs a query, against 5–6 µs
on PC (`BeastLevel` p1, the 10-notch loadout `BloodFire,BloodFly,WichiHat`). Nothing in it allocates, rebuilds the tree
or takes a slow float path: a query is bound by cache misses. A cold query (the cache as the frame left it) costs 2.7
times a warm one (230 µs against 86). Box2D's tree handed each query about 80–107 candidates of 130–190 fixtures. 75–80
of them were then rejected for their layer alone, each after a chain of dependent loads (tree leaf, `b2FixtureProxy`,
`b2Fixture`, its filter) that costs the console about a microsecond. On PC the same chain is cheap.

The class fix is Box2D's tree itself (`physics2d.cmake`, "Layer-pruned queries"). Each node keeps the layers of the
solid and of the sensor fixtures below it, and every Physics2D query (`Overlap*`, `Collider2D.Overlap`, `Cast*`,
`Raycast`, `OverlapPoint`, `GetRayIntersection`) hands the walk its filter's layer mask and triggers. A subtree with
nothing the filter takes is never entered. The results and their order are the same (unit test: 3600 queries against
brute force through moves, layer and trigger changes and `SetActive`; conformance probe `physics2d-query`).
`RADICAL_PHYSICS2D_QUERY_LAYERS=0` turns it off for A/B.

Second console, one VPK, `RADICAL_FIXED_DT=50`, `BeastLevel` p1 with the 10-notch loadout (2026-12-13):
- Candidates per query: 107 → 26 (PC: 78 → 17); the tree walk alone, cold: 92 → 51 µs.
- The same queries timed cold within one run, pruning off and on alternately (a temporary diagnostic, two runs, 1400
  samples): 280 → 215 µs and 248 → 150 µs a query. The profile's `overlap_collider` (`RADICAL_PROFILE=1`, frames
  400–1800, one run each): 208 µs off; 132 and 194 µs on. The fight is not the same from run to run (1650–2680 queries,
  15–23 results each), so these runs spread widely.
- Unprofiled, A B B A: p1 fps 58.70 / 54.47 off, 59.39 / 59.25 on; dropped frames a minute 70.5 / 327.1 off, 30.9 /
  40.3 on; own work p50 14.09 / 15.23 ms off, 13.94 / 13.83 on. The query saves about 0.2 ms a frame. The second off
  run's drop is mostly the fight's spread, not this.

### What's left

What a query costs now is mostly what it keeps. That is the shape tests on the 15–25 fixtures that pass the filter
(about 5 µs each, cold: fixture, shape, body) and the sort of the results by Transform z (about 3.5 µs a result: each
one's GameObject, Transform and parents). A z-only walk with no quaternion math measured the same, so the cost is the
loads, not the math. Caching each collider's world z would need Unity's answer to when a query sees a Transform's new
z with `autoSyncTransforms` off. The step's own tree walks (`trigger_pairs`, `step colliders`) don't use the layer bits.

## What PlagueRoot's worms cost

Rubinite's phase-complete bench (bench #7, the port's `docs/vita.md`) drives `PlagueRootLevel` through its three worm stages. Each stage adds worms, and the console's frame rate falls with them: one worm 57.7 fps, two 51.7, three 44.3 (940 dropped frames a minute), CPU-bound. Measured 2026-12-12 on the second console with bench #7's VPK (radical `e552b2f` + #573, `--precompile-shaders`), `RADICAL_FIXED_DT=50`, and port benchmark env var `RADICAL_GAME_BENCH_PHASES=30:5` (read by the port's bench harness rather than Radical).

None of the three phase windows has a FixedUpdate catch-up: every frame runs one step, so "Trigger pairs in a FixedUpdate catch-up" above isn't what grows here. The main thread's own work (`work_ms` − `gpu_wait_ms`, mean) goes from 15.2 ms (one worm) to 18.6 (two) and 22.1 (three).

### On the main thread

`RADICAL_PROFILE=1 RADICAL_PROFILE_ICALLS=0`, windows f800–2200 (one worm) and f4300–5700 (three worms), 1,401 frames each: 17.95 → 23.95 ms of work a frame. Counts of what was drawn are from a PC run of the same bench with `RADICAL_DRAW_LOG=1`.

| Counter | One worm (ms a frame) | Three worms | What grows |
|---|---:|---:|---|
| `render: scene_sprites` | 1.38 | 2.14 | sprites drawn 52 → 83 a frame |
| `render: overlay_canvases` | 0.83 | 1.39 | overlay canvases 1 → 3 (a boss bar per worm), replayed from the canvas cache |
| `render: scene_particles` + `particles: update` | 2.00 | 2.67 | particle systems drawn 12.5 → 36; quads 376 → 1,101; single particle draws 7 → 21 |
| `player: Update dispatch` (self) | 0.54 | 1.07 | `Update` calls 208 → 398 a frame (mostly the profiler's own per-call timers) |
| `anim: animators` | 0.67 | 1.00 | |
| `render: cull_and_sort` | 0.84 | 1.09 | |
| FMOD: `RuntimeManager.Update`, `Fmod_DistancePanObjects.Update`, `FmodHost.LateUpdate` (the port's shim) | 0.34 | 1.01 | event instances and their distance pans |
| `BezierPoint.Update` (game) | 0.11 | 0.47 | 59 → 205 calls a frame |
| The worms' other scripts (`ColliderTrigger`, `ProjectileCore`, `FocusItem`, `PlagueRootBodyManager`, `HighSpeedTrigger`, `PoisonWaterLifecycle`) | 0.66 | 1.80 | |
| `physics2d`: step prep/post, pose sync, its rebuilds, `trigger_pairs` | 0.73 | 1.24 | |

The growth is spread over about 25 counters, none above 0.8 ms. Counters that do the same work in every phase still grow 5–10% (`InControlManager.Update` 0.375 → 0.403 ms, `player: PlayerLoop systems` 0.27 → 0.29).

### Off the main thread: decoding Vorbis

Every FMOD sound in Rubinite is Vorbis kept compressed in memory, and each voice decodes its clip as it plays, on `radical_audio_mem`. The three-worm stage plays 20 to 30 voices at once, and 721 plays of 54 clips in its 30 s. Most of those plays are short sounds played again and again (`PlagueSource.bank#30`, 0.5 s, 124 times).

- **The decoder's thread takes most of a core.** Its CPU time over frames 2324–4074 was 34.2 s of 37.2 s of wall time (92%), against 64% over the frames before them (the load and the one-worm stage); `radical_audio_out` took 27% and the main thread 96%. The thread reports come from the slow frames' lines in `radical.log`. Vitacompanion's load per core over the fight read 57%, 96% and 84%.
- **The mixer's time grows too:** `au_mix_ms` 2.3 → 5.2 → 6.7 ms a frame.
- **What decoding costs the main thread is small.** The main thread ran 96% of the wall time, about its share of work, so the audio threads, though at a higher priority (143 and 151 against the main thread's 159), don't take its core. A diagnostic build whose Vorbis decoders returned silence without decoding (`RADICAL_AUDIO_DIAG_NO_DECODE=1`, on the branch below) shows what is left, the shared caches and memory: in the three-worm stage, main-thread work 21.9–22.2 → 20.8–21.0 ms a frame and 44.0–44.6 → 46.3–46.8 fps. That is the most audio could give this stage, before anything else is done.

### Decoding a short clip once

Each voice of a compressed clip runs its own Vorbis decoder, and on the console one stereo 48 kHz voice takes 4.5% of
a core: a fight's 20 to 30 voices fill the decoder thread. So a short clip that plays again is decoded once and kept
(`ClipAudio::decode_once`, `runtime/audio/clip.h`).

- **What.** A compressed clip (Vorbis or IMA ADPCM) whose bytes are all in memory, up to 3 s on desktop / 5.5 s on
  PS Vita (`RADICAL_AUDIO_DECODE_SECONDS`), is decoded in full on the mixer's loader thread when it repeats within a
  15 s window (`kDecodeRepeatWindowSeconds`), into 16-bit samples with full scale at 2.0 (6 dB of headroom, so a
  decoder's overshoot isn't clipped; each sample within half a step, 3e-5, of the decoder's float). Later voices of
  the clip read those samples; the mixer fills them itself, as it does PCM clips. Frame-driven runs (a WAV, a
  deterministic null mixer) decode at the Play, so their output differs from main's by that rounding after a clip
  repeats; `RADICAL_AUDIO_DECODE_CACHE=0` gives main's output.
- **Core isolation & cooperative yielding.** On PS Vita (`runtime/core/native_thread.h`, `runtime/audio/mixer.h`),
  Core 0 is dedicated to the main gameplay/render thread (`hosts/vita/game_main.cpp`), Core 1 runs the
  `Priority::Realtime` output thread (`radical_audio_out`) plus utility threads whose steady-state loops are
  allocation-free (`radical_log`, `radical_console`, `radical_resume`; thread exit deletes the callable during
  teardown), and Core 2 runs the equal-priority `Priority::Low` gameplay background workers (`radical_audio_stream`,
  `radical_audio_mem`, `radical_audio_load`, `radical_tp_preload`, `radical_first_use`, `radical_frames`). Isolating
  `radical_audio_out` (prio 143) from the `Priority::Low` (prio 167) workers eliminates prio-143 → prio-167 → prio-159
  priority inversions on vitasdk newlib's global non-PI `__malloc_lock`, while equal priority plus cooperative
  `platform::yield_thread()` between decode/open/fill chunks prevents any one worker from FIFO-starving its peers on
  Core 2. The loader decodes 4096 frames at a time (about 4 ms on the console), yields between pieces, and immediately
  re-checks its queues so a play's read or full-cache upgrade goes first.
- **Memory.** The budget is 8 MiB on desktop / 20 MiB on PS Vita (`RADICAL_AUDIO_DECODE_CACHE=<MiB>`, 0 off). It counts
  every buffer of samples that lives, also one a clip has let go while a voice still reads it. A decode that finds no
  room lets go of unpinned clips no voice started for 2 s, coldest first by exponentially decayed play heat (12 s
  half-life, tie-breaking least recent first), and only when colder victims can cover the newcomer's size (otherwise
  admission is declined with a 0.5 s backoff so cold bursts don't thrash hot combat SFX). When the C heap is below its
  reserve, every clip not played in the last second is let go unconditionally (checked twice a second). A clip let go
  must repeat within 15 s again before re-entering the cache.
- **Locks.** The samples and decoded-clips registry are guarded by `platform::Mutex` (`core/mutex.h`, 4 bytes and zero
  kernel objects on the Vita), and the loader reads a fully cached clip's bytes without the clip's `data_mutex_`. An
  earlier version ran before #591 replaced `std::mutex` with `platform::Mutex`, and took `data_mutex_` on both sides;
  on the console 4 of 6 cached runs ended in `std::terminate` with `std::system_error` 22 (EINVAL) from that lock on
  `radical_audio_mem`, found with the game host's throw-site log (below). vitasdk's `std::mutex` has no destructor, so
  every mutex locked once and then destroyed leaked its kernel semaphore (made at the first lock, unchecked), exhausting
  kernel semaphores across scene changes. That led to #591 (`platform::Mutex` and `core/kernel_objects_vita.cpp`). On PC
  under AddressSanitizer, a stress test of the cache (24 sources, 6 clips played, stopped and dropped in real time)
  found nothing.
- **Rings & Vorbis DSP pool.** A compressed clip in memory is decoded 1 s ahead on desktop / 0.5 s ahead on PS Vita
  (`RADICAL_AUDIO_MEMORY_BUFFER_MS`), not the 3 s (1.5 s on PS Vita) a file's stream needs: what a voice cut off early
  had decoded ahead was 16% of all decoding in PlagueRoot's bench. Stream float rings are recycled through a bounded
  `RingBufferPool` (up to 24 buffers / 4 MiB, freed/allocated outside mutexes), and initialized libvorbis decode states
  (`vorbis_dsp_state`, `vorbis_block`, packet/window/seek buffers) are recycled per shared setup through a bounded
  `VorbisDspPool` (`runtime/audio/decoder.cpp`, up to 16 slots, LRU cross-setup eviction) to eliminate the hundreds of
  per-voice `res0_look`/`mdct_init`/`floor_look` `_ogg_malloc`/`_ogg_free` calls and `__malloc_lock` churn on open/close.
- **Shared setups.** A Vorbis setup header's codebooks are unpacked and their decode tables built once and shared by
  every decoder of it (`RADICAL_AUDIO_VORBIS_SHARED=0`: per decoder). A voice's decoder is made in 1.1 ms instead of
  9–12.

**What it measured** (console, `RubFightBench` phase mode, `RADICAL_FIXED_DT=50`, one VPK, A = `RADICAL_AUDIO_DECODE_CACHE=0`
with 3 s rings, B = 6 MiB with 3 s clips; the first version, with the lock). The decoder thread's share of a core over a
phase, from `RADICAL_THREAD_CPU_EVERY=50`'s lines:

| Phase | A | B |
|---|---|---|
| PlagueRoot, three worms (p3) | 99.7%, 99.9% (14,623 underruns in a run) | (crashed) |
| Ghost, final phase (p2) | 75.2%, 59.6% | 51.0% |
| Guardian2, stage two (p2) | 75.7% | 14.1% |
| Guardian2, stage three (p3) | 82.2% | 43.0% |

The workers decoded 990–1,420 s of audio a run against 1,770–2,140 s, and 35–46 clips filled the 6 MiB. The frame rate
and the main thread's work didn't move beyond the runs' spread.

**What didn't help.** On the console (a bench of every Vorbis sound of five Rubinite banks, 191 s of audio, 444 MHz):
libvorbis 4.55% of a core per voice, Tremor (Xiph's integer decoder) 4.41%, libvorbis built with `-ffast-math` (NEON)
4.54%; the VFP already flushes subnormals (FPSCR `0x23000010`). Tremor matched libvorbis to 85–97 dB. The hardware
decoder (`sceAudiodec`) takes at most 8 MP3 or AAC streams, or 16 ATRAC9 channels, and there is no ATRAC9 encoder the
port could use. The code is on the branch `audio/vorbis-decode-experiments`.

**What's left: the long loops.** PlagueRoot's worms play loops of 10–30 s (`Move_SwimStroke`, `Move_GroundScrape`,
`Attack_PoisonRelease`) and two 20 s beds; they are over the cache's longest clip and are most of what is still
decoded. FMOD plays as many: the events have no instance limit, or 1 (which the port's shim keeps). They aren't a short
pattern repeated (the best match of each with itself shifted is 0.04–0.20), so they can't be cut short without changing
them.

**The throw-site log.** The game host wraps libstdc++'s `std::__throw_system_error` (`hosts/vita/game_main.cpp`,
`--wrap` in `game.cmake`): a failed `std::mutex`, `std::thread` or `std::condition_variable` call logs its error, the
thread's name and the stack where it was thrown, which `std::terminate`'s backtrace can't reach. An uncaught
exception's own text is logged too.

### What's left

- **No single per-worm cost is big enough.** Three worms add about 6 ms to the main thread, over two dozen counters. The largest ones (sprite and particle draws, the boss bars, the animators) are the work Unity does too, and "Where a sprite's CPU time goes" and "What a draw submission costs" above found little left in a single draw.
- **Moving work off the main thread** (the multicore plan: a render thread, then particle and animation jobs) is what the three-worm stage needs. Particle jobs were tried on a worker next to the main thread and gave nothing on the console: "Tried, measured, not kept: particle and Animator jobs" below.
- **The port's FMOD shim:** about 0.7 ms a frame of its growth is on the main thread.
- **Audio decoding:** a cheaper decoder could take some of the 1.1 ms bound above, at most. Decoding short clips once
  frees part of the decoder thread's core ("Decoding a short clip once" above).

### Tried, measured, not kept: particle and Animator jobs

A fork-join worker pool (draft #313's idea, written again on 2026-12-12's main) stepped particle systems on worker threads. The code is on the branch `core/worker-jobs-experiment`; `main` has none of it.

**The pool.** `platform::NativeThread` workers (outside the collector, never running managed code) wait on `WakeSignal` (a kernel semaphore on the Vita, never `condition_variable::wait_for`). The main thread hands out a batch of independent items, takes part in it, and returns when every item is done. Items are claimed one chunk at a time with a compare-exchange on one word (batch generation, next chunk, chunk count), so the main thread only ever waits for a chunk a worker has already started. `RADICAL_WORKER_THREADS=<n>` (default 0) and `RADICAL_WORKER_PRIORITY=low|normal|high|realtime`.

**Particles on it.** `particles::update` ran in three passes:
1. Main thread, in the frame's order: every system's work before its steps (activity, Play On Awake, prewarm, the emitter's path); and the whole step of each system tied to sub-emitters (it has a sub-emitter module, is one, has sub-emitter instances, or is named in a sub-emitter module of any system that frame).
2. The pool: the other systems' steps, in any order on any thread. Such a step reads and writes only its own system and reads Transforms nothing writes in that pass.
3. Main thread: the changes the steps made to the three shared lists (active systems, systems with particles, stop actions), system by system in the frame's order.

While the passes run, each system's list changes go to its own log, and a system reads its own place in a list through the log. So pass 3 makes the same calls in the same order as single-threaded stepping, and the results don't depend on the worker count. The checks:
- the gate's `plague-root-win`, `ghost-win` and `guardian2-win` with 2 workers against `main` without them: PASS (state hash and screenshots byte for byte);
- a unit test of 42 systems (looping and finite, local and world space, bursts, a stop action, two death sub-emitters, moving emitters) over 300 frames: the same particles and list order with 0, 1 and 3 workers. Applying the logs in reverse order fails it.

**PC.** `PlagueRootLevel`'s phase bench with 1 worker: `particles: update` 97.7 → 42.7 µs a frame over the run, the worker taking 46% of the chunks.

**Console.** One VPK (radical `9087a6d6`, port `41a216f`, `--precompile-shaders`, 1,116 of 1,116), `RADICAL_FIXED_DT=50`, port benchmark env var `RADICAL_GAME_BENCH_PHASES=30:5`, unprofiled, sandboxed saves cleared; A = `RADICAL_WORKER_THREADS=0`, B = `1`; A B B A, one process a run. Each cell lists the runs in the order they ran (A1, A2 or B1, B2). Own work is `work_ms − gpu_wait_ms`, p50.

`PlagueRootLevel`, the worker at the main thread's priority:

| Phase | A fps | B fps | A dropped / min | B dropped / min | A own work (ms) | B own work (ms) | A `frame_ms` p99 | B `frame_ms` p99 |
|---|---|---|---|---|---|---|---|---|
| p1, one worm | 56.53, 57.62 | 57.49, 57.54 | 206, 141 | 150, 145 | 15.85, 14.83 | 14.94, 14.84 | 28.7, 29.0 | 28.7, 28.4 |
| p2, two worms | 50.22, 50.66 | 50.53, 49.99 | 581, 553 | 562, 594 | 18.79, 18.83 | 18.83, 18.98 | 33.1, 32.3 | 31.9, 31.9 |
| p3, three worms | 44.19, 43.13 | 43.07, 43.46 | 942, 1005 | 1012, 987 | 22.03, 22.01 | 22.23, 21.88 | 35.5, 34.8 | 36.0, 36.7 |

Again with B's worker at the Vorbis decoder's priority (`RADICAL_WORKER_PRIORITY=high`):

| Phase | A fps | B fps | A own work (ms) | B own work (ms) |
|---|---|---|---|---|
| p1 | 57.61, 56.58 | 56.17, 56.23 | 14.79, 16.00 | 16.13, 16.11 |
| p2 | 51.14, 49.97 | 49.42, 50.16 | 18.55, 19.29 | 19.30, 18.69 |
| p3 | 43.35, 44.42 | 43.49, 44.12 | 22.02, 21.51 | 21.92, 21.95 |

`GhostLevel` and `GuardianLevel2`, the worker at the main thread's priority:

| Phase | A fps | B fps | A own work (ms) | B own work (ms) | A `gpu_wait` p50 (ms) | B `gpu_wait` p50 (ms) |
|---|---|---|---|---|---|---|
| Ghost p1 (First) | 59.85, 59.73 | 59.78, 59.77 | 9.25, 9.27 | 9.35, 9.30 | 7.11, 7.08 | 7.04, 7.09 |
| Ghost p2 (Final, GPU-bound) | 25.11, 22.33 | 29.61, 28.21 | 16.89, 17.23 | 15.66, 17.54 | 18.54, 19.98 | 11.61, 11.61 |
| Guardian2 p2 (StageTwo 230–150) | 49.79, 57.79 | 50.71, 50.06 | 16.71, 11.87 | 16.25, 16.91 | 0.05, 4.41 | 0.06, 0.04 |
| Guardian2 p3 (StageTwo 150–0) | 50.98, 50.69 | 53.82, 52.82 | 16.06, 15.45 | 14.90, 13.21 | 0.06, 0.10 | 0.10, 2.20 |

**What the worker did.**

| | PlagueRoot | PlagueRoot, `high` | Ghost | Guardian2 |
|---|---|---|---|---|
| Chunks the worker ran | 10.6%, 10.1% | 24.5%, 23.3% | 6.2%, 4.8% | 5.2%, 4.6% |
| Main thread waiting for it, whole run (ms) | 195, 166 | 370, 354 | 2, 2 | 26, 17 |

**Why it isn't kept.**
- **PlagueRoot, where particles cost the most, gained nothing.** In 8 runs the three-worm stage's frame rate and main-thread work are the same with and without the worker, at either priority. The most it could have given is part of the 0.96 ms a frame of `particles: update` (above); the worker took a tenth of it.
- **The worker gets no core.** The Vita runs the game on 3 cores. In the fights the main thread takes one and the Vorbis decoder (`radical_audio_mem`, priority 151) most of another: 32.9–33.5 s of CPU over the 35 s of frames 2323–4074 in every run, A or B. The output thread (`radical_audio_out`, 143) takes 9.7–10.0 s more. Both outrank the worker (159). At their priority the worker ran more chunks, the main thread waited longer for them, and the frame rate didn't move. The audio threads' time was the same in every run, so the worker took nothing from them.
- **The differences in Ghost and Guardian2 aren't the worker's.** The worker ran 5–6% of their particle chunks, at most a few hundredths of a millisecond a frame, while B's Ghost p2 waited 7–8 ms less for the GPU and B's Guardian2 p3 did 1–3 ms less main-thread work. In this A B B A order the B runs were always second and third. A B A A B batch to check that, and the control fight (`BeastLevel`), didn't run: the console's installer dropped the connection on every install of this VPK after another session had installed its own.

**Animators weren't moved.** `PlagueRootLevel`'s three-worm window on PC (1,501 frames, 28 Animators evaluated a frame) split `anim: animators` into the writes to the scene 46%, sampling and blending the clips 17%, the state machines and culling 14%, the loop around them 16% and binding 6%. Only the sampling and blending is free of scene writes, managed calls and Unity's ordering: about 0.17 ms a frame of the console's 1.00. Moving it would take #313's speculate-and-roll-back machinery for that.

**Where it could pay.** A free core: a game whose audio doesn't decode on the CPU, or a decoder that takes less of a core ("Off the main thread: decoding Vorbis" above). Larger independent work: `render: scene_particles`, building the particles' vertices, is 1.71 ms a frame in the three-worm stage against 0.96 for stepping them, but it runs inside the camera's draw order and would move with the render thread's work.

## `Resources.UnloadUnusedAssets` at a scene change

Rubinite's `LevelLoader` calls `Resources.UnloadUnusedAssets` at every level change. On the Vita that one call took
2.0–2.3 s at each level's load, and 2.8 s at the scene change after a boss's execution: most of the single 3.2–3.7 s
frame bench #8 measured when `MasterLevel` and `Witch_FirstRunLevel` leave for the next scene (the rest is the scene
change itself, behind the transition mask). The log line gives where the time goes: `UnloadUnusedAssets(...): ...
(<n> objects; classify, mark, gc, retire ms)`.

- **classify / mark:** reachability over ~80,000 live objects with `unordered_set`s of pointers. The marks are now an
  array indexed by the objects' registry slots (`RADICAL_UNLOAD_SLOT_MARKS=0` puts the sets back).
- **gc:** the wrapper probe ran two full stop-the-world collections. The first only finished the incremental cycle in
  progress, which the second does itself: Boehm's `GC_gcollect` (`GC_try_to_collect_inner`) finishes a cycle in
  progress, then clears every mark and marks the heap again before it clears weak links. One collection now
  (`RADICAL_UNLOAD_SINGLE_GC=0` brings the first back).
- **retire:** each retired sprite swept every SpriteRenderer, SpriteMask, SpriteShapeRenderer, tilemap and static batch.
  They are swept once for all of them now (`render::RenderForgetBatch`, `RADICAL_UNLOAD_BATCH_FORGET=0`).

Measured 2026-12-12 on a console, Rubinite's phase bench with the death segment (`RADICAL_FIXED_DT=50`, VPK with
`--precompile-shaders`, A B B A, one VPK, the switches as the A side; ms, A / B):

| | Old | New |
|---|---:|---:|
| `MasterLevel`'s load: the call | 2169 / 1938 | 1120 / 1123 |
| ... classify, mark, gc, retire | 316, 904, 873, 76 | 147, 596, 319, 58 |
| After the execution: the call | 2779 / 2776 | 1902 / 1895 |
| ... classify, mark, gc, retire | 353, 974, 715, 737 | 164, 649, 369, 720 |
| ... the scene-change frame | 3515 / 3487 | 2470 / 2464 |
| `Witch_FirstRunLevel` after the execution: the scene-change frame (one run each) | 3018 | 1980 |

The sprite sweep alone (`RADICAL_UNLOAD_BATCH_FORGET`, A B B A on `MasterLevel`, after the execution): retire 763 /
808 → 651 / 660 ms, the scene-change frame 2537 / 2551 → 2405 / 2420 ms. The fight's phases didn't change (own work
p50 11.3–12.8 ms in p1, 15.2–15.5 in p2, in all four runs of the first A/B).

### Remaining costs in that measurement

Later work batched retirement across rendering, animation and audio and added a cached managed-field scan. The figures below describe the original measurement. For the current paths see [`RADICAL_UNLOAD_BATCH_FORGET` and `RADICAL_UNLOAD_FAST_REF_SCAN`](engine-switches.md#assets-and-audio).

- **retire, ~650 ms:** the other ~1,700 assets the call unloads at that scene change (242 textures, 318 clips, 1,097
  others).
- **mark, ~600 ms:** mostly the walk of serialized managed fields of every wrapped MonoBehaviour
  (`assets::for_each_managed_object_ref`).
- **gc, ~320–550 ms:** one full collection of a 40 MiB heap.

## Known GXM & Vita engine gaps

- **Vita3K's two-sided stencil is the console's mirror.** Vita3K gives GXM's front stencil state to the counter-clockwise triangles, the console to the clockwise ones (2026-12-11, the stencil probe's back-buffer two-sided cases: they pass on Vita3K with the faces swapped and fail with them right, and the reverse on a console). The device follows the console, so those cases fail on Vita3K. Trust a console for two-sided stencil.
- **GXM features not yet implemented:** mips of linear textures (non-power-of-two sides) and run-time `GenerateMips`, MSAA, 3D textures, non-square BC swizzle validation, and hardware instancing.
- **Memory tuning:** platform-sized renderer batch rings (currently 4 + 1 MiB).
- **Minor cleanup:** remaining `%zu` format strings in debug-only dumpers/probes if invoked on Vita.
