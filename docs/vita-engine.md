# Radical's engine on the PS Vita

Milestone 4 is T2D on the Vita. This page covers its first part: Radical's own engine built with the open vitasdk, with a sceGxm rendering backend, and proven by engine-only probes on Vita3K. T2D's game code does not run here yet. That needs the recovered-IL ARM build (PR #15) and the libil2cpp port from [vita-il2cpp.md](vita-il2cpp.md).

Status (2026-11-30):
- The whole engine builds for the Vita with no warnings: core, serialize, assets, render, audio, input, player, scripting and bindings.
- On Vita3K, the probe VPK reads T2D's data with our loader. It compiles the game's shaders' Cg ports to GXP with the console's own compiler and draws a T2D-like frame through the renderer: batched sprites into a 398x224 render texture, then blitted to the screen. It reads frames back to PNGs and plays the game's clips through sceAudioOut.
- All 30 probe checks pass: the first 25, plus 5 added for the review fixes (below).
- The PC build is still clean: no warnings, nothing changed in behaviour that the build can show. It could not be run, because the game's `steam_api64.dll` currently fails AGENTS.md's check.
- Nothing has run on a console.

## What is where

| Path | What |
|---|---|
| `runtime/core/platform.h`, `platform_win32.cpp`, `platform_vita.cpp` | Clocks, sleeping, process memory, display modes and directories. The PC code moved here from timing, stats, screen, player and the render probe. |
| `runtime/serialize/io_vita.cpp` | `default_file_system()` on the Vita: sceIo, one `sceIoPread` per read, 64-bit offsets, no stdio buffer. PC keeps stdio. |
| `runtime/gfx/gxm/device_gxm.cpp` | The sceGxm backend of `gfx::Device` |
| `runtime/gfx/gxm/shader_compiler.cpp` | Cg to GXP at run time through SceShaccCg, with a cache |
| `runtime/gfx/gxm/gxm.h` | What the backend adds: memory figures, GPU-wait time, RGBA4444 packing, the compiler |
| `runtime/render/program_source.{h,cpp}` | Where a pass's device programs come from: the game's DXBC on PC, a Cg port on the Vita |
| `runtime/render/vita_programs.cpp` | The Cg ports: T2D's three shaders, Hidden/BlitCopy and Hidden/Internal-Colored |
| `runtime/audio/output_vita.cpp` | sceAudioOut output, clamped to 16 bits. On an output error it reopens the port, and if that fails it mixes on the wall clock, so dspTime never stops |
| `runtime/input/input_vita.cpp` | sceCtrl and sceTouch in Unity's PSP2 layout |
| `runtime/scripting/stubs_generic.cpp` | Icall thunks for targets without generated ones (see "Not done"), and a no-op icall trace (`trace.cpp` reads Win64 registers, so it is PC-only) |
| `hosts/vita/main.cpp`, `vita.cmake` | The probe host and its VPK (title RDCL00010) |
| `tools/vita-engine/build.sh` | Builds on green in `vitasdk/vitasdk` |
| `tools/vita-engine/stage_data.sh` | Copies the user's T2D data and schemas to green |
| `tools/vita-engine/emu.sh` | Runs the VPK on Vita3K under the instance lock and fetches the results |

## Repeat it

```
bash tools/vita-engine/stage_data.sh        # once: T2D's _Data (no il2cpp_data, no Plugins) and the 6000.0.60f1/51f1 schemas
bash tools/vita-engine/build.sh             # VPK, ELF and map in work/vita-engine/out
bash tools/vita-engine/emu.sh               # results in work/vita-engine/emu/<run>/ (log.txt, PNGs, vita3k.log, shots)
bash tools/vita-engine/emu.sh --keep-cache  # the same, reading GXP from the previous run's cache
```

The data goes to green's `/opt/vita3k/data/Vita3K/ux0/radical-data/` (`ux0:radical-data` on every instance). That is outside any repository, and it is not copied with each run's `ux0:data`.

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
  - A few non-log `snprintf` calls still use `%zu`: `managed_fields` error text, `report.cpp`, the value dumper. None of them runs in the probes.
- **Threads.**
  - libstdc++'s `std::thread` needs pthread linked whole (`--whole-archive`). Without it, it throws "Enable multithreading to use std::thread".
  - vitasdk's pthreads get a tiny default stack, so the host wraps `sceKernelCreateThread` (`--wrap`) and raises every stack to at least 256 KiB. This is gate 1's fix too. Once libil2cpp is linked in, this wrap and gate 1's (which adds `SCE_KERNEL_THREAD_ATTR_VM`) must become one.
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
- **Clear.** GXM has no clear command, so `clear` draws a triangle with an internal program: the colour inside the viewport, depth over the whole target, as D3D's ClearDepthStencilView does. The device doesn't come up without its clear programs. A clear whose uniform buffer can't be reserved draws nothing.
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
  - scissor, through the region clip.
- **Textures.**
  - RGBA8 and BGRA8, R8, RG8, R16F, RG16F, RGBA16F, R32F and RG32F, and RGBA4444, all linear, mip 0 only.
  - BC1, BC3, BC4 and BC5 as UBC1 to 5, swizzled. The swizzle needs power-of-two sides and is checked for square textures.
  - No GXM format: RGBA32F and BC7.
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
  - stencil state;
  - depth that survives scene splits (force-store);
  - cube and 3D textures;
  - instancing;
  - `TextureSetMinFilter` returns UNSUPPORTED once per run on Vita3K, cause not found.

## Shaders: the route and what it needs from the user

The game ships only D3D11 DXBC, so every Vita program is a Cg port.
- `runtime/render/vita_programs.cpp` holds them.
- T2D's three shaders follow the T2D Vita port's hand-written Cg (MIT, credited in `THIRD_PARTY_NOTICES`). They are rewritten as standalone Cg, with uniform names from the game's reflection data.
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

I looked at every image:
- **`frame0-screen.png`.** The 398x224 frame, scaled to 960x544 by point sampling.
  - The rows of sprites show T2D's level art (blue-grey tiles, orange and yellow lights) on the 0.22 grey clear.
  - The red fill is over the green one, as the sorting requires.
  - It is the right way up, matching the PC render probe's `probe1-cam_rt.png`.
- **`frame0-cam_rt.png`** is the same at 398x224.
- **`crt-screen.png`** shows the scanlines and the RGB aperture mask, with the beam's softening.
- **`formats-bc1.png`** is a smooth two-axis gradient: red to the right, green upward.
- **Vita3K's own screenshots** (`shot1/2.png`) show the same frame on the display at 60 fps.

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

## Measurements (Vita3K on green: dynarmic JIT on x86 with lavapipe, not console numbers)

| | |
|---|---|
| Binary | eboot.bin 1.49 MB, VPK 1.48 MB; `.text` 2.38 MB (the whole engine, with libvorbis, Wuffs and stb), `.bss` 0.32 MB |
| Process start to `main` | 223 to 249 ms |
| GXM device up | 62 ms; 600 ms on the first run, which loads SceShaccCg and compiles the two clear programs |
| Asset database open (globalgamemanagers and its files) | 54 to 115 ms |
| Four shaders with eight programs | 64 ms from the cache; about 1.2 s compiled |
| Atlas page | 1.5 MB PNG read from resources.assets in 9 to 10 ms; decoded (Wuffs) in 560 to 690 ms; uploaded to CDRAM in 53 to 59 ms |
| Frame CPU time, 240 sprites + 2 fills + blit, 600 frames | p50 2.17 to 2.31 ms, p90 2.43 to 2.52, p99 2.7 to 3.1 (one run's max 11.6) |
| Pacing | frame interval p50 16.67 ms, p99 16.8 to 16.9 ms: 60.0 fps on the vblank; the rest of each frame waits in the display queue (p50 14.4 ms) |
| Device draws per frame | 4: 1 batch of 240 sprites, 2 fills, 1 blit, plus the clears. GXM: 5 vertex and 4 fragment program variants, about 3.75 scenes a frame |
| Audio | 48 kHz, 256-frame grain (5.3 ms); in about 38 s, 2,300 samples clamped to 16 bits from four clips at once |

Memory, as the probe logs it:

- **At start** the kernel has 64 MiB of user memory free beside the 192 MiB newlib heap the host reserves, plus 112 MiB of CDRAM and 26 MiB of phycont.
- **GXM's fixed memory is 11.5 MiB:**
  - three display buffers (6.4 MiB of CDRAM);
  - the back buffer's depth (2.1 MiB);
  - GXM's rings (2.6 MiB);
  - the patcher (0.75 MiB);
  - fixed geometry.
- **The C heap** peaks at 69.3 MiB while the atlas page is decoded: the 64 MiB of RGBA plus the PNG and the loader. It falls to 5.6 to 7.2 MiB afterwards. The objects, the serialized files' metadata and the mixer are the rest.
- **At the end, GXM uses:**
  - CDRAM: 67.1 MiB in 80 MiB of blocks. That is the atlas page (64 MiB, one block), cam_rt and the probe targets, inside a 16 MiB heap block.
  - LPDDR: 10.0 MiB in 12 MiB. That is the geometry pool's pages, the renderer's 4 + 1 MiB batch rings and the transient ring.

## The memory plan for T2D

The PC build holds 769 MiB of Texture2D: twelve 4096² RGBA32 atlases and one more (docs/performance.md). The Vita has 112 MiB of CDRAM and about 256 MiB of user main memory (more with the SFO's extended-memory attributes). The atlases can't be resident as the game makes them. The plan, per Codex's review in plan.md:

1. **The port's frame-level repack.**
   - The T2D port measured its repacked pages at 40 to 114 MB per level.
   - They live in CDRAM, with overflow to main memory, and frame time stays the same in the overflow levels (`t2d-no-fate-vita/docs/textures.md`).
   - Radical needs the same: pack per level, page in at level start.
   - In Radical this is texture substitution ([texture-pack.md](texture-pack.md)): an engine-side residency rule behind `Texture2D`/LoadImage that serves a game port's pages from a manifest. It needs no game patch. On Vita3K the probe's `texture-pack` step draws a source's frames from RGBA 4444 pages byte-identically to the source uploaded as RGBA 4444. T2D's page layout and per-level figures are in t2d-radical (`docs/atlas-repack.md`).
2. **Formats.**
   - RGBA4444 halves a page, and it is exact for the art's levels per the probe's rounding check. Whether 4 bits per channel are visually enough for T2D's palette needs a look.
   - BC1/BC3 (UBC) is 1/8 or 1/4 of RGBA8, and works swizzled. That needs a build-time encode step that the repack would run.
3. **The C heap's peak is the decode.**
   - A 4096² LoadImage needs about 64 MiB at once on top of the page's device copy.
   - With repacked, smaller pages this shrinks.
   - The engine can also decode straight into device memory, since GXM textures are CPU-visible, which removes the extra copy.
4. **Everything else measured on PC fits comfortably beside it:**
   - mesh objects and data, 35 MiB;
   - the GC heap, 32 MiB;
   - render textures (4 MiB at T2D's sizes);
   - audio streamed from the resource file.

## Not done, and next

1. **A console run** of this VPK, by the console queue. It needs the user's `libshacccg.suprx` in `ur0:data` (see above).
2. **The managed side.**
   - Link the libil2cpp port and the recovered-IL ARM build, and bind `il2cpp_api` statically.
   - Generate ARM icall thunks that carry the icall's index, as Win64's do. `stubs_generic.cpp` is a placeholder: it neither counts calls nor says which stub was reached.
   - Merge the two `sceKernelCreateThread` wraps.
3. **Texture substitution's next steps** ([texture-pack.md](texture-pack.md), "What's left"): loading pages ahead of their first draw, and a budget from free CDRAM.
4. **GXM features T2D doesn't need yet:** mip chains, stencil, MSAA, depth kept across scene splits, BC7 decode, non-square swizzle check, instancing.
5. **Batch rings.** The renderer's batch rings are 4 + 1 MiB; T2D writes at most 28 KiB a frame into them. Sizing them per platform would save about 4.5 MiB of LPDDR.
6. **Audio peaks.** The audio output clamps. A limiter would keep T2D's 2x peaks from clipping audibly.
7. **Input presses** on Vita3K's VNC mode (`vita3k key`), and on a console.
8. **The rest of the `%zu` uses** outside the log, if those paths get used on the Vita.
