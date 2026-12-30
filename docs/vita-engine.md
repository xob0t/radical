# Radical's engine on the PS Vita

Radical's C++ engine compiles with `vitasdk` (`-DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake`) and drives raw `sceGxm`, `sceAudioOut`, `sceCtrl`/`sceTouch`, and `SceShaccCg` GXP shaders. For full `dn2cpp` game VPKs see [vita-game.md](vita-game.md) and [aot-runtime.md](aot-runtime.md); for the GC layer see [vita-gc.md](vita-gc.md).

## Key files

| Path | Role |
|---|---|
| `runtime/core/platform_vita.cpp`, `native_thread.h` | Clocks, memory, dirs, and GC-exempt `NativeThread`s (`__real_sceKernelCreateThread`, 256 KiB stack) |
| `runtime/serialize/io_vita.cpp`, `fd_pool.h`, `block_cache.h` | 64-bit `sceIoPread` FS, 56-FD LRU pool (`RADICAL_IO_FD_CAP`, `RADICAL_IO_FD_LIMIT`), adaptive `malloc`-backed block cache (12 MiB startup -> 1 MiB post-frame-0, up to 8 MiB bursts leaving >= 4 MiB headroom after growth above Vita's 48 MiB `soft_reserve` plus reusable TLSF pool space; `RADICAL_IO_CACHE_BLOCKS`, `RADICAL_IO_CACHE_POST_STARTUP_BLOCKS`) |
| `runtime/gfx/gxm/device_gxm.cpp`, `gxm_memory.h`, `gxm.h` | `sceGxm` `gfx::Device`, CDRAM/LPDDR heaps, memory/GPU-wait stats, RGBA4444/Morton helpers |
| `runtime/gfx/gxm/shader_compiler.cpp`, `shader_cache.{h,cpp}` | `SceShaccCg` compilation, RGXC/RGXP cache validation (`validate_gxp`), RCGJ job codec |
| `runtime/render/program_source.{h,cpp}`, `builtin_cg.cpp` | Cg program registry ([vita-shaders.md](vita-shaders.md)) |
| `runtime/audio/output_vita.cpp`, `runtime/input/input_vita.cpp` | `sceAudioOut` 16-bit clamped output; `sceCtrl`/`sceTouch` + mouse simulation |
| `runtime/scripting/stubs_arm.{S,cpp}` | ARMv7 hard-float icall thunks (`abi.cpp`) |
| `hosts/vita/main.cpp`, `vita.cmake`, `tools/vita-engine/{build,emu}.sh` | Standalone C++ engine probe VPK (`RDCL00010`, safe eboot) + Vita3K runner |

## Engine probe VPK

```sh
bash tools/vita-engine/build.sh [--cg <port>/recovered/cg] [--full-cg | --gpu-bench | --submit-bench]
bash tools/vita-engine/emu.sh [--data <name>] [--keep-cache]
```

Probes validate GXM init/fences, `builtin-cg` compilation, `validate_gxp` corruption recovery, render targets/blits/batching, stencil & depth retention across scene splits, RGBA4444/swizzled BC1, 32-bit line strips, `AssetDatabase`, `sceAudioOut` PCM/Vorbis, touch/mouse simulation, and synthetic texture-pack checks. Vita3K timings (dynarmic + lavapipe) are not console timings.

## Platform notes (`vitasdk` / newlib)

- **Formatting:** newlib `printf` lacks C99 `%zu`/`%td`; `logf` rewrites `z`/`t`/`j` modifiers on Vita, and game-reachable paths avoid `%zu`.
- **Threads:** `libstdc++` `std::thread` links `pthread` `--whole-archive`. Probe host wraps `sceKernelCreateThread` for >= 256 KiB stacks; game VPKs use Boehm GC's single wrap (`SCE_KERNEL_THREAD_ATTR_VM` + 256 KiB min). Engine workers (`NativeThread`) bypass the GC wrap so collections never pause audio/I/O/logging.

## The `sceGxm` backend (`runtime/gfx/gxm/device_gxm.cpp`)

- **Memory heaps (`gxm_memory.h`):** First-fit coalescing heaps over GPU-mapped kernel blocks: CDRAM (16 MiB shared blocks for RTs/textures; spills to LPDDR unless `fast_memory_only`) and LPDDR (`USER_RW_UNCACHE`, 4 MiB blocks for vertex/index buffers and depth). Allocations >= half a block get dedicated blocks. Two-tier proactive CDRAM reclamation runs before kernel block growth.
- **Display & scenes:** Triple-buffered 960×544 `A8B8G8R8` CDRAM display ring with S8D24 depth. Render targets support linear `A8B8G8R8`, `RGBX8` (for `R11G11B10` HDR), and `R8` (32-px stride). Scenes begin on first clear/draw and end on target change, readback, or `present`.
- **Clears & lazy clears:** Fullscreen clear triangle (colour viewport-clipped; depth/stencil full-target). `RADICAL_GXM_LAZY_CLEARS=1` (opt-in) defers unobserved full colour and background depth/stencil clears and skips redundant clears on already-cleared targets.
- **Stencil & depth retention (`gxm_surface_keep.h`):** Maps Unity CompareFunction/StencilOp 1:1 (two-sided only when faces differ; `front_ccw` matches console CW winding). Depth surfaces start non-storing and switch to force-store (`sceGxmDepthStencilSurfaceSetForceStoreMode`) on first stencil use or first lost depth/stencil test across a split, force-loading only while live.
- **Textures & DMA:** Supports linear mip-0 (`RGBA8`, `BGRA8`, `R8`, `RG8`, `R16F`, `RG16F`, `RGBA16F`, `R32F`, `RG32F`, `RGBA4444`), swizzled POT `BC1`/`BC3`/`BC4`/`BC5` and uncompressed mip chains (`gxm_mips.h`), POT cubemaps (`sceGxmTextureInitCube`, `RADICAL_VITA_CUBEMAP_MAX_SIZE`), and paletted `P4_ABGR`/`P8_ABGR`. Unsupported block formats (BC7, NPOT BC) CPU-decode via `bcdec`; textures > 4096 start at the first fitting mip (or box-downscale on decode). Pre-swizzled uncached `DeviceImage` blocks DMA-copy to CDRAM via `sceDmacMemcpy` (`RADICAL_GXM_IMAGE_COPY=memcpy|clib`, `RADICAL_GXM_COPY_BENCH=1`).
- **Buffers, programs & fences:** Static buffers use `RingSpace` span fencing; dynamic buffers retire in-flight memory on wrap; `update_buffer` uses a 1 MiB fenced transient ring. GXP blobs patch per vertex layout / blend state; uniforms pack from `ProgramLayout` reflection (`CrossUniform` lets vertex Cg read fragment-only uniforms). Every scene ends with a fragment notification fence (5 s timeout -> device-lost state).
- **Diagnostics:** `RADICAL_GPU_PROFILE=1` (CPU submit counters -> `gpu-profile.tsv`), `RADICAL_GPU_PROFILE=gpu|gpu-split` + `RADICAL_GPU_PROFILE_WINDOW=<a-b>` (hardware scene times), `RADICAL_GXM_SKIP_DRAWS=<substr,...>` (diagnostic draw skip), `RADICAL_GPU_DUMP_FRAME=<n>`, and CDRAM pressure thresholds `RADICAL_CDRAM_HEADROOM_MIB` / `RADICAL_CDRAM_EMERGENCY_MIB`.
- **Vita3K readback:** `emu.sh` sets `disable-surface-sync: false`, `memory-mapping: double-buffer`, `async-pipeline-compilation: false`; `read_pixels` touches target pages and runs sync scenes (test-only).

## Shaders & audio threading summary

- **Shaders:** Checks resident `app0:shader-cache.bin` (or `app0:shader-cache/`) first, then writable `ux0:data/radical-game/<title>/shader-cache/` (`ready.bin` / `.gxp`), loading `ur0:data/libshacccg.suprx` lazily only on compile/miss ([vita-shaders.md](vita-shaders.md)).
- **Core pinning & decode-once:** Core 0 = main game/render thread; Core 1 = `Priority::Realtime` `radical_audio_out` + allocation-free utility threads (`radical_log`, `radical_console`, `radical_resume`); Core 2 = equal-priority `Priority::Low` background workers (`radical_audio_stream`, `radical_audio_mem`, `radical_audio_load`, `radical_tp_preload`, `radical_first_use`, `radical_frames`) yielding cooperatively to prevent `__malloc_lock` priority inversion. Short repeating compressed clips (<= 5.5 s on Vita, `RADICAL_AUDIO_DECODE_SECONDS`) decode once into a 20 MiB heat-evicted PCM cache (`RADICAL_AUDIO_DECODE_CACHE`), with pooled stream rings (`RingBufferPool`) and pooled Vorbis DSP states (`VorbisDspPool`).

## Known GXM & Vita gaps

- **Vita3K two-sided stencil mirror:** Vita3K swaps front/back stencil winding relative to real console hardware; Radical follows the console.
- **Unimplemented GXM features:** Linear/NPOT mip chains, runtime `GenerateMips`, MSAA, 3D textures, non-square BC swizzle validation.
