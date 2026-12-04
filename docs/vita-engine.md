# Radical's engine on the PS Vita

Radical's C++ engine (`core`, `serialize`, `assets`, `render`, `audio`, `input`, `player`, `scripting`, and `bindings`) builds cleanly with the open `vitasdk` and drives the Vita's `sceGxm`, `sceAudioOut`, `sceCtrl`/`sceTouch`, and runtime `SceShaccCg` shader compilation. This page covers the Vita platform layer, the `sceGxm` rendering backend, runtime Cg compilation, and the standalone engine probe VPK (`hosts/vita/main.cpp`, title `RDCL00010`). Full game VPKs — built with `dn2cpp`, Radical's only Vita AOT backend — are documented in [vita-game.md](vita-game.md) and [aot-runtime.md](aot-runtime.md), and the GC's Vita layer in [vita-gc.md](vita-gc.md); the earlier Unity `libil2cpp` Vita track is retired.

## What is where

| Path | What |
|---|---|
| `runtime/core/platform.h`, `platform_win32.cpp`, `platform_vita.cpp` | Clocks, sleeping, process memory, display modes and directories |
| `runtime/serialize/io_vita.cpp` | `default_file_system()` on the Vita: `sceIo`, one `sceIoPread` per read, 64-bit offsets, no stdio buffer (PC keeps stdio) |
| `runtime/gfx/gxm/device_gxm.cpp` | The `sceGxm` backend of `gfx::Device` |
| `runtime/gfx/gxm/shader_compiler.cpp` | Cg to GXP at run time through `SceShaccCg`, with a validated on-disk cache |
| `runtime/gfx/gxm/gxm.h` | Backend extensions: memory figures, GPU-wait time, RGBA4444 packing, shader compiler |
| `runtime/render/program_source.{h,cpp}` | Where a pass's device programs come from: DXBC on PC, Cg on the Vita from the registry ([vita-shaders.md](vita-shaders.md)) |
| `runtime/render/builtin_cg.cpp` | Radical's Cg programs for Unity's built-in shaders; a game's own come from its port |
| `runtime/audio/output_vita.cpp` | `sceAudioOut` output, clamped to 16 bits; reopens on error and falls back to wall-clock mixing so `dspTime` never stops |
| `runtime/input/input_vita.cpp` | `sceCtrl` and `sceTouch` in Unity's PSP2 layout, plus mouse simulation |
| `runtime/scripting/stubs_arm.{S,cpp}` | ARM icall thunks carrying the icall's index ([vita-game.md](vita-game.md)), and a no-op icall trace (`trace.cpp` is Win64-only) |
| `hosts/vita/main.cpp`, `vita.cmake` | The standalone engine probe host and its VPK (title `RDCL00010`, safe eboot) |
| `tools/vita-engine/build.sh` | Builds the probe VPK on `green` in `vitasdk/vitasdk` |
| `tools/vita-engine/emu.sh` | Runs the probe VPK on Vita3K: a thin wrapper over `tools/recovered/vita_emu.sh --probes`, Radical's one Vita3K runner (locks, results) |

## Repeat it

```
bash tools/vita-engine/build.sh [--cg <port>/recovered/cg]   # VPK, ELF and map in work/vita-engine/out
bash tools/vita-engine/emu.sh --data <name>                  # results in work/vita-engine/emu/<run>/
bash tools/vita-engine/emu.sh --keep-cache                   # the same, reading GXP from the previous run's cache
```

The probes can run against staged game `_Data` in `ux0:radical-data/<name>/Data` with type-tree schemas in `ux0:radical-data/typetrees` (on `green`: `/opt/vita3k/data/Vita3K/ux0/radical-data/`, staged by each game's port after its build identity check). `emu.sh --data <name>` verifies the staged folder is present.

The build is plain CMake: `cmake -G Ninja -B build-vita -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake`. The toolchain file sets `VITA`, and the root `CMakeLists.txt` selects the Vita sources and `hosts/vita/vita.cmake`. `FetchContent` fetches stb, Wuffs, libogg, and libvorbis just as on PC.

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
- **Scenes:** A scene begins at the first clear or draw after `set_render_target`, and ends on target change, read-back, or `present`. Colour is preserved across scenes; depth is on-chip (background value 0, the far plane of Unity's reversed Z). Render targets are linear A8B8G8R8 surfaces with 32-pixel stride alignment, readable directly as strided linear textures. One `SceGxmRenderTarget` is cached per size.
- **Clear:** GXM has no native clear command, so `clear` draws a fullscreen triangle with internal clear programs (colour clipped to the viewport, depth over the full target, matching D3D11).
- **Programs:**
  - GXP blobs are registered with the shader patcher; vertex programs are patched per vertex layout and fragment programs per blend state, cached by per-program serial number.
  - `create_program` receives a `gfx::ProgramLayout` built in `render/shader.cpp` from Unity's serialized reflection data, mapping constant-buffer members and samplers by name. `set_constants` retains each slot's bytes and draws push uniform data via `sceGxmSetUniformDataF`. Missing uniforms read 0 and missing samplers bind white, each with one warning.
- **Vertex input:** GXP attribute semantics (`POSITION`, `TEXCOORDn`, `COLOR`, etc.) match mesh channels like D3D11. Missing channels read a stride-0 constant stream (zeros, or white for colours). Base vertex is applied by offsetting stream addresses. Non-indexed draws use a fixed `0..65535` index buffer. Line strips are expanded to line lists (preserving 16/32-bit index width) before starting the scene.
- **Pipeline state:** Maps ShaderLab blend factors/ops (including min/max) and write mask, depth test/write, cull (with winding flipped for render-to-texture), depth bias, and scissor (`region clip`).
- **Textures:** Linear mip-0 support for RGBA8, BGRA8, R8, RG8, R16F, RG16F, RGBA16F, R32F, RG32F, and RGBA4444; swizzled power-of-two UBC1/3/4/5 for BC1/BC3/BC4/BC5 (y-first Morton). Samplers configure filter and wrap per draw (NPOT linear textures clamp).
- **Buffers:** Static buffers write in place with span fencing (`render/ring_space.h`). Dynamic buffers restarting at offset 0 while in flight allocate fresh memory and retire the old memory after its fence passes. `update_buffer` uses a per-frame fenced 1 MiB transient ring for immediate-mode draws and blits.
- **Fences & device loss:** Every scene ends with a fragment notification writing its sequence number (scene 1 is an already-complete sentinel; real scenes start at 2). If `sceGxmEndScene` fails or the GPU does not finish within 5 s, the device transitions to a lost state where pending fences never complete and GPU memory is never reused.
- **Read-back:** `read_pixels` finishes pending work and copies rows (swapping BGRA where needed). Between `present` and the next draw, reading the back buffer returns the frame just presented.

### Vita3K settings for read-back

Emulator-only settings configured by `emu.sh` in our test instance:
- `disable-surface-sync: false`, `memory-mapping: double-buffer`, and `async-pipeline-compilation: false`.
- Because Vita3K keeps rendered surfaces in host memory until the guest touches a page and ends a later scene, `read_pixels` touches every page of render targets / the screen and runs two empty sync scenes (each followed by `finish()` and a short wait). `finish()` also waits on the last scene's fragment notification.
- On a real console, the GPU writes memory directly; read-back is test tooling only and never runs during normal gameplay.

## Shaders: the route and what it needs from the user

Shipped PC games carry D3D11 DXBC, so every PS Vita pass runs Cg compiled at run time by `SceShaccCg` (`ur0:data/libshacccg.suprx`), cached on disk ([vita-shaders.md](vita-shaders.md)).

- **Program registry:** Radical's built-in programs (`runtime/render/builtin_cg.cpp`) cover Unity's built-in shaders and TMP SDF. A game's custom shaders come from its port via `vita.cg_programs` (and `tools/vita-engine/build.sh --cg <dir>` for the probe VPK). Each program is compiled with the variant's keywords defined plus `HAS_<name>` for each constant in the game's reflection data.
- **Batching check:** The game's DXBC still governs `canonical_object_transform` batching eligibility; matrices are declared as four `float4` columns (`c0*x + c1*y + c2*z + c3`).
- **Runtime compilation & validated cache:**
  - `sceKernelLoadStartModule` loads `ur0:data/libshacccg.suprx` and binds via `SceShaccCg_stub`. No Sony SDK is involved at build time, and no GXP blobs are committed or shipped.
  - Compiled GXP blobs are cached in `ux0:data/radical-engine/shader-cache/` (or per-game under `ux0:data/radical-game/<title>/`) keyed by cache schema, compile options, profile, source, and defines, with a compiler identity header and FNV-1a checksum.
  - Every cached GXP passes `gxm::validate_gxp` (verifying header size and every internal table offset against the blob length, because Vita3K's `sceGxmProgramCheck` only checks the magic). Corrupt or rejected entries are deleted and recompiled once.
- **Console requirement & testing discipline:** A real console needs `ur0:data/libshacccg.suprx` (the standard `vitaGL` prerequisite); `green` already has it for Vita3K. Never run exhaustive shader-compilation sweeps on real console `.139` — run bulk shader compilation checks on PC / Vita3K and reserve `.139` for real game frame-time, memory, and audio checks (`AGENTS.md`).

## Engine probes and measurements

`hosts/vita/main.cpp` drives the C++ engine directly (no managed runtime) to validate Vita subsystems in isolation:
- **Core GXM & shaders:** device init, first-scene fence semantics, `builtin-cg` compilation of built-in shaders, GXP cache validation and corruption recovery (`validate_gxp`), render-target + blit + sprite batching, RGBA4444 packing and swizzled BC1 upload, 32-bit line-strip expansion, and deterministic back-buffer read-back.
- **Assets, audio & input:** `AssetDatabase` open with type-tree schemas, `sceAudioOut` PCM and runtime-rebuilt Vorbis playback, and multi-touch phase + mouse-simulation (`simulateMouseWithTouches`) state transitions.
- **Synthetic texture-pack checks:** budget enforcement, CDRAM reclaim (`gfx::set_reclaim_handler`), zero-budget fallback, digest verification, and background group preloading ([texture-pack.md](texture-pack.md)).
- **Measurements:** The probe log reports binary sizes, init timings, shader compile vs. cached load times, per-frame CPU work and pacing, device draw/variant counts, audio clamping, and kernel/C-heap/CDRAM/LPDDR memory usage. Note that Vita3K numbers (dynarmic + lavapipe) are not console numbers.

Per-game probe runs, screenshots, shader timings, and memory plans live in each game port repository's `docs/` (for example, `t2d-radical/docs/` and `rubinite-radical/docs/`).

## Known GXM & Vita engine gaps

- **GXM features not yet implemented:** stencil state (needed for uGUI `Mask` / `SpriteMask` parity on Vita), mip chains (`GenerateMips` / linear mip layout), MSAA, force-store depth across scene splits, cube/3D textures, BC7 decode, non-square BC swizzle validation, and hardware instancing.
- **Memory & audio tuning:** platform-sized renderer batch rings (currently 4 + 1 MiB) and an audio output limiter to avoid hard clipping on loud mixes.
- **Minor cleanup:** remaining `%zu` format strings in debug-only dumpers/probes if invoked on Vita.
