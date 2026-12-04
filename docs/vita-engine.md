# Radical's engine on the PS Vita

Milestone 4 is T2D on the Vita. This page covers its first part: Radical's own engine built with the open vitasdk, with a sceGxm rendering backend, and proven by engine-only probes on Vita3K. T2D's game code does not run here yet. That needs the recovered-IL ARM build (PR #15) and the libil2cpp port from [vita-il2cpp.md](vita-il2cpp.md).

Status (2026-11-30):
- The whole engine builds for the Vita with no warnings: core, serialize, assets, render, audio, input, player, scripting and bindings.
- On Vita3K, the probe VPK reads T2D's data with our loader. It compiles the game's shaders' Cg ports to GXP with the console's own compiler and draws a T2D-like frame through the renderer: batched sprites into a 398x224 render texture, then blitted to the screen. It reads frames back to PNGs and plays the game's clips through sceAudioOut.
- All 30 probe checks pass: the first 25, plus 5 added for the review fixes (below).
- The PC build is still clean: no warnings, nothing changed in behaviour that the build can show.
- On a console (2026-11-30), without the game's data, the probes pass up to the asset database: SceShaccCg loaded from `ur0:data`, the GXM device, the first scene's fence, the GXP cache check (compiling with the console's compiler) and the 32-bit line strip ([vita-il2cpp.md](vita-il2cpp.md), "The engine probes on the console"). The VPK is safe now, not UNSAFE: a console gives VM threads only to a safe eboot, and a safe one still loads the compiler module and reads `ux0:radical-data`.

## What is where

| Path | What |
|---|---|
| `runtime/core/platform.h`, `platform_win32.cpp`, `platform_vita.cpp` | Clocks, sleeping, process memory, display modes and directories. The PC code moved here from timing, stats, screen, player and the render probe. |
| `runtime/serialize/io_vita.cpp` | `default_file_system()` on the Vita: sceIo, one `sceIoPread` per read, 64-bit offsets, no stdio buffer. PC keeps stdio. |
| `runtime/gfx/gxm/device_gxm.cpp` | The sceGxm backend of `gfx::Device` |
| `runtime/gfx/gxm/shader_compiler.cpp` | Cg to GXP at run time through SceShaccCg, with a cache |
| `runtime/gfx/gxm/gxm.h` | What the backend adds: memory figures, GPU-wait time, RGBA4444 packing, the compiler |
| `runtime/render/program_source.{h,cpp}` | Where a pass's device programs come from: the game's DXBC on PC, a Cg program on the Vita, from the registry ([vita-shaders.md](vita-shaders.md)) |
| `runtime/render/builtin_cg.cpp` | Radical's Cg programs for Unity's built-in shaders; a game's own come from its port |
| `runtime/audio/output_vita.cpp` | sceAudioOut output, clamped to 16 bits. On an output error it reopens the port, and if that fails it mixes on the wall clock, so dspTime never stops |
| `runtime/input/input_vita.cpp` | sceCtrl and sceTouch in Unity's PSP2 layout |
| `runtime/scripting/stubs_arm.{S,cpp}` | ARM icall thunks that carry the icall's index ([vita-game.md](vita-game.md)), and a no-op icall trace (`trace.cpp` reads Win64 registers, so it is PC-only) |
| `hosts/vita/main.cpp`, `vita.cmake` | The probe host and its VPK (title RDCL00010) |
| `tools/vita-engine/build.sh` | Builds on green in `vitasdk/vitasdk` |
| `tools/vita-engine/emu.sh` | Runs the VPK on Vita3K under the instance lock and fetches the results |

## Repeat it

```
bash tools/vita-engine/build.sh --cg <t2d-radical>/recovered/cg   # VPK (with T2D's Cg programs as app0:cg/), ELF and map in work/vita-engine/out
bash tools/vita-engine/emu.sh --data t2d    # results in work/vita-engine/emu/<run>/ (log.txt, PNGs, vita3k.log, shots)
bash tools/vita-engine/emu.sh --keep-cache  # the same, reading GXP from the previous run's cache
```

The probes need a game's `_Data` (without `il2cpp_data` and `Plugins`) in `ux0:radical-data/<name>/Data`, and the type-tree schemas in `ux0:radical-data/typetrees`, on green: `/opt/vita3k/data/Vita3K/ux0/radical-data/`, outside any repository and not copied with each run's `ux0:data`. The game's port stages them from the user's own install, after its build identity check (T2D: `scripts/vita/stage_data.py` in t2d-radical). `emu.sh --data <name>` checks they are there. The probe host still reads `t2d` (`kData` in `hosts/vita/main.cpp`): a follow-up makes it a parameter.

The build is plain CMake: `cmake -G Ninja -B build-vita -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake`. The toolchain file sets `VITA`, and the root `CMakeLists.txt` then takes the Vita sources and `hosts/vita/vita.cmake`. FetchContent gets stb, Wuffs, libogg and libvorbis as it does on PC.

## Building for vitasdk: what had to change

- **Windows-isms moved into the platform layer.**
  - `timing.cpp`: QueryPerformanceCounter and the waitable timer.
  - `stats.cpp`: GetProcessMemoryInfo and GetProcessTimes.
  - `screen.cpp`: EnumDisplaySettings and the work area.
  - `player.cpp`: MsgWaitForMultipleObjects.
  - The render probe: QPC and CreateDirectoryA.
  - `test_calls.cpp` keeps its Windows path canonicaliser. Other targets get a lexical one for `ux0:` paths.
  - `_stricmp` became `strcasecmp`, which MinGW has too.
- **One file system for the engine.** `assets` and `audio` used a local `StdFileSystem`. They now use `serialize::default_file_system()`.
- **No managed runtime.**
  - `managed::find_class` returns null when no libil2cpp is loaded.
  - `assets::load` refuses only when a runtime exists and isn't up yet.
  - So the engine works on its own, which the probes rely on.
- **newlib.**
  - `_GNU_SOURCE` for `fseeko` and `strnlen` under strict `-std=c++17`.
  - vitasdk's newlib printf has no C99 length modifiers: `%zu` prints `zu` and shifts the remaining arguments. `logf` rewrites the format on the Vita: `z` and `t` are dropped, since `size_t` is 32-bit, and `j` becomes `ll`. `%lld` and `%llu` work as they are.
  - A few non-log `snprintf` calls still use `%zu`: the value dumper and the PC-only probes. `report.cpp` and `managed_fields`, which a game run on the Vita reaches, no longer do.
- **Threads.**
  - libstdc++'s `std::thread` needs pthread linked whole (`--whole-archive`). Without it, it throws "Enable multithreading to use std::thread".
  - vitasdk's pthreads get a tiny default stack, so the probe host wraps `sceKernelCreateThread` (`--wrap`) and raises every stack to at least 256 KiB. This is gate 1's fix too. In a game build, where libil2cpp is linked in, gate 1's wrap (which adds `SCE_KERNEL_THREAD_ATTR_VM`) is the only one and raises stacks to 256 KiB ([vita-game.md](vita-game.md)).
  - The engine's own threads (audio output, the mixer's streamer, the texture pack's loader) are `platform::NativeThread`s (`runtime/core/native_thread.h`). They call `__real_sceKernelCreateThread`, past either wrap, with ordinary attributes and 256 KiB of stack. Every Vita link that has them wraps that call.
- **32-bit.** Nothing needed changing: the loader already keeps 64-bit offsets, and the build has no warnings with `-Wall -Wextra`.
- **The D3D11 device interface** gained `ProgramLayout` (below) and `Format::RGBA4`, which is GXM only and unknown to D3D11.

## The GXM backend

`runtime/gfx/gxm/device_gxm.cpp`, about 1,650 lines. Its pieces:

- **Memory.** There are two heaps of kernel memory blocks. Each block is mapped for the GPU once and suballocated first-fit with coalescing.
  - CDRAM, in 16 MiB blocks, holds render targets and textures. Textures go to LPDDR when CDRAM is full.
  - LPDDR (`USER_RW_UNCACHE`, 4 MiB blocks) holds vertex and index buffers and depth.
  - An allocation of half a block or more gets a block of its own. A 64 MiB atlas page is one CDRAM block.
- **Display.** Three 960x544 A8B8G8R8 buffers in CDRAM sit on GXM's display queue, at most two pending. The queue's callback flips on the next vblank and waits `vsync` vblanks, so `present(1)` paces at 60 Hz. With `vsync` 0 it still waits until the new buffer has latched (`sceDisplayWaitSetFrameBuf`), because GXM gives the old buffer back for rendering when the callback returns. The front and back buffers only move on when the queue took the entry. The time `present()` spends blocked in the queue is reported as a wait. The back buffer has an S8D24 depth surface.
- **Scenes.** A scene starts at the first clear or draw after `set_render_target`. It ends at a target change, a read-back or `present`.
  - Colour is kept across scenes.
  - Depth is not: GXM keeps it on chip, and its background value is 0, the far plane of Unity's reversed Z. The renderer clears depth at each camera anyway.
  - Render targets are linear A8B8G8R8 surfaces with a 32-pixel stride alignment. The same memory is a strided linear texture.
  - One `SceGxmRenderTarget` is made per size.
- **Clear.** GXM has no clear command, so `clear` draws a triangle with an internal program: the colour inside the viewport, depth and stencil over the whole target, as D3D's ClearDepthStencilView does. The stencil clear is the triangle with stencil Always/Replace and the clear value as the reference. It runs only when it changes something: the surface's stencil may hold values other than 0, or the clear value isn't 0. Cameras ask for stencil 0 on every clear, so without a stencil user it is skipped. The device doesn't come up without its clear programs. A clear whose uniform buffer can't be reserved draws nothing.
- **Programs.**
  - GXP blobs are registered with the shader patcher.
  - Vertex programs are patched per vertex layout: attribute formats, offsets, streams and strides. Fragment programs are patched per blend state. Both are cached; the probe scene needs 5 and 4.
  - The device's binding model, "slot n of stage s", reaches GXP by name. `create_program` gets a `gfx::ProgramLayout`, built in `render/shader.cpp` from the game's own reflection data: each constant-buffer member's slot, offset and size, and each texture's slot.
  - The backend matches every GXP uniform and sampler to it by name. `set_constants` keeps each slot's bytes. A draw copies what its programs read into GXM's default uniform buffers with `sceGxmSetUniformDataF`.
  - A GXP uniform that the reflection data lacks reads 0, and a sampler reads white, each with one warning.
- **Vertex input.**
  - GXP attributes carry their semantics: POSITION, TEXCOORDn, COLOR and so on. They are matched to the draw's mesh channels as D3D11 matches input-layout semantics.
  - A channel the mesh lacks reads a constant stream with stride 0: zeros, or white for colours.
  - GXM has no base vertex, so the stream addresses are moved instead.
  - Non-indexed draws use a fixed 0..65535 index buffer.
  - Line strips are expanded to lines, since GXM has no line strip. The expansion keeps the indices' width (32-bit stays 32-bit). It takes its transient memory before the scene starts, since getting it may end the scene in progress.
- **Pipeline state** comes from ShaderLab's values:
  - blend factors and operations, including min and max, and the write mask;
  - depth test and write;
  - cull, with the winding flipped while drawing into a texture, as the renderer asks;
  - depth bias;
  - scissor, through the region clip;
  - stencil (`PipelineState::stencil`): the test, the fail, depth-fail and pass operations, the reference, and the read and write masks. Unity's CompareFunction and StencilOp values are GXM's order, so they map one to one (GXM's `INCR`/`DECR` saturate, `INCR_WRAP`/`DECR_WRAP` wrap). The faces are set two-sided only when the pass gives them different state; D3D's front face (the winding `front_ccw` names) then goes on the GXM state that reaches that winding, which the stencil probe checks. Stencil needs a depth surface with stencil bits: the back buffer's and D24S8 (and D32FS8, drawn as S8D24) depth targets. On a colour target with no depth target, or a D16 or D32F one, stencil state changes nothing, as D3D11 does with no stencil view. A draw without stencil makes no stencil call until a draw with stencil has run; it then sets the default back once (`stencil_dirty_`), so a game that never uses stencil (T2D) pays nothing. The end-of-run `gxm` log line counts stencil state calls, the scenes that kept depth and stencil (and how many loaded them), the scenes that ended dropping depth or stencil, and the draws that tested what was dropped. T2D's stencil calls, kept scenes and dropped tests are 0.
  - **Depth and stencil across scene splits.** GXM keeps depth and stencil on chip, and each scene starts from the background (depth 0, far with reversed Z; stencil 0), so a target change or a read-back would lose depth and masks that D3D11 keeps. Each depth surface has a `SurfaceKeep` record: whether its depth and its stencil may differ from the background (`depth_live`, `stencil_live`: a depth write or a clear to a value other than 0; a stencil write), and whether a scene that didn't store dropped them (`depth_lost`, `stencil_lost`). Clears reset them.
    - A surface stores (`sceGxmDepthStencilSurfaceSetForceStoreMode`) from its first stencil use (a stencil draw, or a clear to a value other than 0), or from the first draw that tests depth, or reads stencil, that a split dropped. That draw is counted (`lost tests`) and logged once per surface. A storing scene force-loads only while depth or stencil may differ from the background, so a scene after a clear loads nothing.
    - GXM reads both modes at `sceGxmBeginScene`, so a scene already running at a surface's first stencil use can't store. If its depth is still the background, it ends there and a storing scene begins, losing nothing (the stencil was all 0). If it holds depth (opaque geometry before a world-space mask), it keeps running: the mask and the draws after it test that depth on chip, as on D3D11. Only a split before the surface's next clear drops them then, once per surface, and the draws that test them are counted.
    - Surfaces whose scenes are cleared before they're tested keep GXM's defaults and make no setter call. T2D's run (2026-12-04) has 0 kept scenes and 0 lost tests.
- **Textures.**
  - RGBA8 and BGRA8, R8, RG8, R16F, RG16F, RGBA16F, R32F and RG32F, and RGBA4444, all linear, mip 0 only.
  - BC1, BC3, BC4 and BC5 as UBC1 to 5, swizzled. The swizzle needs power-of-two sides and is checked for square textures.
  - No GXM format: RGBA32F and BC7.
  - A block format the device can't sample (`Device::texture_supported`: BC7, or BC1 to BC5 with sides that aren't powers of two) is decoded to RGBA8 on the CPU when it is first uploaded, mip 0 only (`render/bc_decode.h`, bcdec), and logged once per texture.
  - The device's size limit (4096 on GXM) is checked first, before anything is allocated. A texture over it starts at the first of its own mips that fits. A non-readable one reads its data from that mip on: the larger mips are skipped in the file, and block formats (and other formats the device takes as stored) move into the texture's pixels without a second copy. A readable one reads its whole chain, for `GetPixels`. Shaders see the uploaded size in `_TexelSize` (`Texture::sampled_size`); `Texture.width`, sprite rects and UVs keep Unity's logical size. With no fitting mip in its data, a block format is downscaled while it is decoded (a box filter), so only the fitting size is allocated. An 8192x8192 BC7 texture takes 64 MiB of RGBA8 at 4096x4096, not 256 MiB. A non-readable texture's block data is freed as soon as it is decoded; a readable one keeps its block data and decodes again on its next upload. An uncompressed texture over the limit with no mip that fits logs once and isn't drawn. That costs four times BC7's memory (eight times BC1's): Rubinite's TitleMenu decodes eight BC7 textures and two NPOT DXT5 ones this way, about 20 MiB in all.
  - Samplers set the filter and wrap per draw. A texture that isn't power-of-two clamps, since linear NPOT textures can't repeat.
- **Buffers.**
  - Static buffers are written in place. The geometry pool fences its spans, as `BufferUsage` requires.
  - A dynamic buffer that starts over (offset 0) while a draw in flight still reads it gets fresh memory. The old memory goes back to the heap when its fence passes.
  - `update_buffer` copies into a 1 MiB transient ring that is fenced per frame. GL immediate mode and Blit use it.
  - So no write waits for the GPU, except a full transient ring, which never happened.
- **Fences.** Every scene ends with a fragment notification that writes the scene's number to one word of the notification region. `insert_fence` returns the scene in progress, or the last scene ended. The geometry pool's reuse rule works unchanged.
  - Scene 1 is a sentinel that is complete from the start (the word starts at 1). Real scenes are numbered from 2, so nothing the first scene uses can look finished early.
  - A fence beyond the last scene ended is never done.
- **Losing the device.** If `sceGxmEndScene` fails, or the GPU doesn't finish within 5 s (`finish`, or a wait for transient memory), the device is lost. That scene's fence stays pending for good, `insert_fence` returns a fence that never passes, and nothing more is drawn or presented. Memory the GPU may still own is never reused.
- **Programs going away.** A program's patched variants and its registration are released once no scene in flight can use them. That covers variants where it is the vertex program, the fragment program, or the vertex program a fragment variant was patched against. The patch caches are keyed by a per-program serial number, not by address.
- **Teardown.** The device owns everything it maps: memory blocks (with their USSE mappings), sync objects, render targets, the patcher, the context. A failed init, or the device's destructor, releases them in reverse order.
- **Read-back.** `read_pixels` finishes everything and copies rows out, swapping BGRA where needed. Between a present and the next draw, the back buffer means the frame just presented, as a screenshot would expect. Only render targets and the screen get Vita3K's sync scenes (below); a plain texture is read as uploaded. Sync scenes on the presented buffer run without the display's sync object and don't count as drawing the next frame, so read-backs in a row all see the presented frame.
- **Not done yet:**
  - mip chains: linear mip layout, and GXM has no `GenerateMips`;
  - MSAA;
  - depth that survives scene splits (force-store);
  - cube and 3D textures;
  - instancing;
  - `TextureSetMinFilter` returns UNSUPPORTED once per run on Vita3K, cause not found.

## Shaders: the route and what it needs from the user

The game ships only D3D11 DXBC, so every Vita program is Cg. Where it comes from is in [vita-shaders.md](vita-shaders.md).
- Radical's built-in programs (`runtime/render/builtin_cg.cpp`) cover Unity's built-in shaders. A game's own shaders come from its port, through the game pack's `vita.cg_programs`.
- T2D's three shaders follow the T2D Vita port's hand-written Cg (MIT). They are standalone Cg, with uniform names from the game's reflection data. They now live in T2D's port (xob0t/t2d-radical, `recovered/cg`), and the probe VPK gets them from `tools/vita-engine/build.sh --cg <that folder>`.
- Matrices are declared as four `float4` columns, which is how the constant buffer's column_major registers hold them. The object transform is written in the FXC form the batcher's DXBC check proves: `c0*x + c1*y + c2*z + c3`.
- Each port is compiled with the variant's keywords defined, plus `HAS_<name>` for every constant the game's program has. Hidden/BlitCopy, for example, multiplies by `_Color` only when the game's BlitCopy has it, which Unity 6000.0.60f1's does.
- The DXBC still decides batching: `canonical_object_transform` reads the game's program, and the port computes the same thing. A shader without a port draws nothing and logs one warning.

Investigated, in the brief's order:

1. **The console's SceShaccCg works on Vita3K.**
   - green already has the module at `ur0:data/libshacccg.suprx`. It was copied from the user's Vita on 2026-11-21 for the SDL2 sample (vita3k-debug skill).
   - `sceKernelLoadStartModule` loads it, and vitasdk's `SceShaccCg_stub` binds to it.
   - It reports `SDK 3.0.0, shacc r13225`.
   - All ten programs compile, plus the device's two clear programs. Compile times on Vita3K are 46 to 136 ms per program, and 550 ms for CRTShader's eight-read fragment program.
   - Programs are cached in `ux0:data/radical-engine/shader-cache/` by a hash of the cache schema, the compile options, the profile, the source and the defines. A cached load takes 0.0 to 0.7 ms, and all four shaders load in 64 ms.
   - Each entry has a header: the schema, its key, the compiler's identity and the GXP's size and FNV-1a checksum. The identity is the module file's path, size and time, read without loading the module.
   - An entry is used only if all of that matches and the GXP's layout passes `gxm::validate_gxp`. That checks the header's size against the blob, and that every table the header points at lies inside it: parameters and their names, varyings, code, literals, buffers, containers, samplers. The check is needed because Vita3K's `sceGxmProgramCheck` only looks at the magic, and the patcher walks the offsets unchecked. With no compiler installed, an entry from any compiler is accepted.
   - A bad entry is deleted and compiled again. A cached program the device still rejects is compiled again once (`compile(..., recompile = true)`).
   - **This is the route.** No Sony SDK is involved at build time, and no GXP is committed or shipped: the console compiles our MIT source.
2. **No open GXP compiler or assembler exists that could replace it.** Vita3K translates GXP to SPIR-V; it doesn't go the other way. vitaGL and SDL2 use SceShaccCg too.
3. **The one step left for the user: a console needs `libshacccg.suprx` in `ur0:data`.**
   - It is the standard vitaGL requirement, extracted on the console with the usual homebrew tool.
   - On Vita3K, nothing is needed: the copy is already on green.
   - Without the module, `gxm::compile` fails with a message naming the path, and only cached GXP can be used.
   - The probe's cache folder could be pre-filled from a Vita3K run if the user wants to avoid installing the module. But those blobs are compiler output and stay out of the repo.

The T2D port's `T2D_CRT_FAST` CRT variant is in the Cg too. The game's own CRTShader has no such keyword, though, so nothing selects it; T2D doesn't draw with CRTShader anyway.

## The probes, and what the images showed

`hosts/vita/main.cpp` drives the engine's C++ API directly. There is no managed code. The checks, all passing on the last runs (`work/vita-engine/emu/20261129-202908-i42`, and `-203041-i42` with the cache):

- **GXM device.**
- **Asset database** on T2D's `_Data`: 7 files and 2,049 objects, with the 6000.0.60f1 schema (6000.0.51f1 for the built-in resources).
- **Shaders.** The three T2D shaders and Hidden/BlitCopy load, each with GXP programs for pass 0. Each logs that its vertex program "transforms the position only by unity_ObjectToWorld" (the DXBC check).
- **Atlas.** The `texturepack/texturepack0` TextAsset (1.5 MB of PNG) goes through `Texture2D::load_image` (4096x4096) and onto the GPU. The CPU copy is then dropped.
- **Scene.**
  - 240 sprites go through `queue_mesh` with a MaterialPropertyBlock texture. Each is a quad mesh built as T2D builds them, showing a 512x512 cell of the page.
  - Two ColorTransformShader fills follow: red called first but nearer, green second but farther.
  - A RenderCamera draws them into a 398x224 RenderTexture. The main camera's image effect blits that to the screen with NormalShader, as `UnityMain.OnRenderImage` does.
  - Frame 0: 242 DrawMesh calls became 4 device draws (1 batch of 240, the 2 fills, the blit).
- **BlitCopy.** `Graphics.Blit` with no material copies cam_rt into a second target: 0 bytes differ.
- **CRT.** CRTShader over the 960x544 screen.
- **RGBA4444.** A 256x256 corner of the page, packed to RGBA4444, drawn and read back: 0 channel values off the expected rounding.
- **BC1.** A 64x64 BC1 texture, uploaded swizzled, drawn 1:1: all 256 blocks have their colour. The first run had x and y swapped in the swizzle, which this probe caught (it is now y-first Morton).
- **Audio.** The engine starts on sceAudioOut, and 4 of the game's clips play: 2 PCM, 2 Vorbis, one of them the 122 s level loop. The Vorbis setup is rebuilt with libvorbis on the Vita.
- **Read-back.** PNGs of each step are written.
- **Review checks** (2026-11-30, runs `work/vita-engine/emu/20261130-011103-i42`, and `-010608-i42` with the cache):
  - The device's first scene: its fence (2) is pending while it draws, and a target destroyed in it keeps its memory.
  - The GXP cache: a truncated entry and one with a flipped byte are each deleted and compiled again. `validate_gxp` refuses a truncated GXP and one whose parameter table points outside it. The device refuses a truncated GXP.
  - A 32-bit line strip with indices 65536 and 65537 draws its horizontal line (58 pixels), not the vertical one that indices 0 and 1 would.
  - Two read-backs of the presented frame in a row agree (0 pixels differ).
  - Multi-touch phases and the simulated mouse, driven through the input module, because headless Vita3K has no touch input.
- **Stencil** (2026-12-04, run `work/vita-engine/emu/20261204-032314-i42`, 458 passed, 0 failed): on a 64x64 target with a D24S8 depth target, UI.Mask's push, child and pop passes nested two deep as `MaskUtilities`/`StencilMaterial` make them (Replace under Always and under Equal with read and write masks, then Zero), a stencil-only clear in the middle of a scene, IncrWrap and Invert, two-sided state (front Replace, back Zero, on a clockwise and a counter-clockwise triangle), and a colour target with no depth target, where a Never test still draws. Each quadrant's centre is read back and compared. Since the review fix, also: a camera clear (stencil 0) and plain draws on a depth target no stencil draw has used make no stencil state call; that target's first mask begins mid-scene, survives a switch to another target and back, and survives a read-back. Since the second review fix, also: on a third D24S8 target, opaque geometry writes depth, the target's first mask begins in that scene, and a farther masked quad must fail the depth test where the geometry is; after a split the draw testing the dropped depth and stencil is counted once, and in the second round depth and stencil survive the split. On a D16 target, depth written before a split fails a later test in the second round, after one counted loss.

The images of the last runs, and what each showed, are in the game's port (T2D: t2d-radical `docs/vita-engine.md`). Each step writes a PNG (`frame0-screen.png`, `frame0-cam_rt.png`, `crt-screen.png`, `formats-bc1.png`), and Vita3K's own screenshots (`shot1/2.png`) show the display.

Input: the pad is joystick 1 "PS Vita" and the front panel is a touch screen. They are read every frame and changes are logged. Presses weren't driven in these runs; the headless `shot` mode has no key input.

- **Touch.** Each panel contact, by its `SceTouchReport` id, is a finger with Unity's lowest free `fingerId`. `Input.touchCount`, `GetTouch` and `touchSupported` report them with Unity's legacy phases: Began, Moved, Stationary, Ended (for one frame), and Canceled on focus loss. Each touch has its position, raw position, delta and delta time.
- **Mouse simulation** follows Unity's `simulateMouseWithTouches`, which is on by default (T2D's binary has no setter icall). The finger that starts a gesture moves the mouse and holds Mouse0. A second finger never takes the mouse over, so lifting the first gives a clean Mouse0 up and the pointer stays where it was.

### Vita3K settings the read-back needs

Emulator artefacts, set by `emu.sh` in our instance's own config only:

- **`disable-surface-sync: false`, `memory-mapping: double-buffer` and `async-pipeline-compilation: false`.** Vita3K keeps rendered surfaces in host memory. It copies one back to guest memory only:
  - with memory mapping on;
  - after the guest touched a page of the surface;
  - and after a later scene on that surface ended, asynchronously.
- **Read-back therefore touches every page first**, then runs two empty scenes on the target, each followed by finish and a 20 ms pause.
- **`finish()` also waits for the last scene's notification.** Vita3K's `sceGxmFinish` returns before its renderer thread has drawn.
- **On a console** the extra scenes cost a tile load and store, and the GPU writes memory directly. Read-back is test tooling, never in a frame.

## Measurements

What the probe log reports, on Vita3K on green (dynarmic JIT on x86 with lavapipe, so not console numbers): binary sizes, process start to `main`, GXM device start, asset database open, shader load from the cache and compiled, an atlas page's read, decode and upload, frame CPU time and pacing over 600 frames, device draws and GXM program variants per frame, audio clamping, and memory: kernel user memory, CDRAM and phycont at start, GXM's fixed memory, the C heap's peak and settled size, and CDRAM and LPDDR in use at the end. The figures from a game's data are in that game's port (T2D: t2d-radical `docs/vita-engine.md`).

## Texture memory

A game that keeps big decoded atlases can't fit them in the Vita's memory as the game makes them. Radical's answer is texture substitution ([texture-pack.md](texture-pack.md)). It is an engine-side rule behind `Texture2D`/LoadImage that serves a game port's pages from a manifest, with no game patch. On Vita3K (2026-11-30, run `work/vita-engine/emu/20261130-064533-i42`, 152 checks passed, 0 failed), the probe's `texture-pack` step runs its 105 synthetic checks on GXM. With radical#26's review cases (`reclaim`, `zero`, `digest`) it is 162 passed, 0 failed (`20261130-093409-i42`). With loading ahead's `preload` cases, and the draw check from a format 4 pack with page groups, it is 186 passed, 0 failed (`20261130-115806-i42`). The draw check stages only source 0's pages, so the loader's reads of other sources' pages that share their groups find no file: they fail on the worker and are never used. In `reclaim`, with CDRAM held full, a render texture evicts pages and is made in CDRAM (LPDDR unchanged), and pages that may only go in CDRAM then fail to load and are drawn from the fallback. They include A, B, A, B under a one-page budget, which loads each page once with no eviction in the scene, and a declaration whose Cg digests aren't the programs GXM runs, whose draws decode their source. It then draws all 197 frames of a staged pack's source 0 from RGBA 4444 pages in 16 variants (scaled, rotated, point and bilinear), byte-identically to the source uploaded as RGBA 4444. A game's memory plan, its page layout and its per-level figures are in its port (T2D: t2d-radical `docs/vita-engine.md`, "The memory plan for T2D", and `docs/atlas-repack.md`).

## Not done, and next

1. **A full console run** of this VPK, with the game's data staged on the console (2.3 GB for T2D), for the game's shader compile and cached load times. A run without data passed everything before the asset database.
2. **The managed side**: done in [vita-game.md](vita-game.md). libil2cpp is linked, `il2cpp_api` is bound statically, the ARM icall thunks carry the icall's index, and a game build has one thread-creation wrap.
3. **Texture substitution's next steps** ([texture-pack.md](texture-pack.md), "What's left"): loading a group's pages before the group's own first draw. A group's other pages are read ahead since loading ahead (texture-pack.md, "Loading ahead"). The Vita game host opens a port's texture pack with a budget from free CDRAM ([vita-game.md](vita-game.md), "The texture pack").
4. **GXM features T2D doesn't need yet:** mip chains, MSAA, BC7 decode, non-square swizzle check, instancing.
5. **Batch rings.** The renderer's batch rings are 4 + 1 MiB; T2D writes at most 28 KiB a frame into them. Sizing them per platform would save about 4.5 MiB of LPDDR.
6. **Audio peaks.** The audio output clamps. A limiter would keep T2D's 2x peaks from clipping audibly.
7. **Input presses** on Vita3K's VNC mode (`vita3k key`), and on a console.
8. **The rest of the `%zu` uses** outside the log (the value dumper, the probes), if those paths get used on the Vita.
