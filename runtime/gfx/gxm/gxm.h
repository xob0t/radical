// What the sceGxm backend (device_gxm.cpp) offers beyond gfx::Device: its memory figures, the
// shader compiler behind GXP programs, and texture packing helpers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "gfx/device.h"
#include "gfx/gxm/shader_cache.h"

namespace radical::gfx::gxm {

// Device memory by heap. CDRAM is the GPU's own 128 MiB (render targets, the display ring,
// textures first); LPDDR is mapped main memory, uncached for the CPU (vertex and index data,
// depth, the GXM rings, textures when CDRAM is full).
struct HeapStats {
    size_t reserved = 0;  // kernel memory blocks the heap holds
    size_t used = 0;      // bytes in live allocations
    size_t peak = 0;      // the most `used` has been
    size_t blocks = 0;    // memory blocks
    size_t allocations = 0;
};
struct MemoryStats {
    HeapStats cdram, lpddr;
    size_t textures = 0;        // bytes of texture and render-target memory
    size_t lpddr_textures = 0;  // live non-depth texture/RT bytes spilled into LPDDR
    size_t lpddr_textures_peak = 0;
    size_t lpddr_depth = 0;     // live depth/stencil target bytes in LPDDR
    size_t buffers = 0;         // bytes of vertex and index buffers (dynamic, static, rings)
    size_t fixed = 0;           // display buffers, GXM rings, patcher, notification-free extras
    size_t vertex_programs = 0, fragment_programs = 0;  // patched variants made
    size_t scenes = 0;          // scenes ended since start
    size_t draws = 0;
    size_t stencil_state_calls = 0;  // draws and clears that set stencil state (0 for a game without stencil)
    size_t kept_scenes = 0;     // scenes that stored depth and stencil for a later scene (SurfaceKeep)
    size_t loaded_scenes = 0;   // of those, scenes that loaded them first
    size_t dropped_scenes = 0;  // scenes that ended without storing depth or stencil that differed from the background
    size_t lost_tests = 0;      // draws that tested depth or stencil such a scene dropped (0: nothing visible lost)
    size_t clear_only_scenes = 0;      // scenes that cleared and drew nothing
    size_t deferred_clears = 0;        // depth/stencil background clears made without a triangle (lazy clears)
    size_t deferred_drawn = 0;         // ... of them drawn later, before a draw that used what they clear
    size_t repeat_clears_skipped = 0;  // colour clears of a target that held that colour already
    size_t replaced_clears = 0;        // full colour clears replaced by a later full clear before anything drew
};
MemoryStats memory_stats();
// Logs each GXM CDRAM and LPDDR kernel block's size, shared/own kind, used/free bytes, and largest
// contiguous free span (for RADICAL_MEM_LOG diagnostics).
void log_heap_layout(const char* when);
// For the probes: from now on CDRAM allocations fail once `free_bytes` more are in use (0: no
// limit). Textures then reclaim (gfx::reclaim_memory) and go to LPDDR as when CDRAM is full.
void limit_cdram_for_tests(size_t free_bytes);
// For the GPU benchmark (hosts/vita/gpu_bench.cpp): ends the scene in progress and waits until the GPU has finished
// everything submitted. False if it didn't (a lost device).
bool finish_for_tests();
// For the GPU benchmark: depth/stencil targets made from now on go to CDRAM (true) or LPDDR (false, the default).
void set_depth_memory_for_tests(bool cdram);
// For the submission benchmark (hosts/vita/submit_bench.cpp): the device's SceGxmContext (null without a device), and
// a way to tell the device that something other than its own draws set state on it, so its next draw sets it all.
void* context_for_tests();
void forget_state_for_tests();
// The patched SceGxmVertexProgram / SceGxmFragmentProgram the device's last draw bound, and a texture's SceGxmTexture.
void bound_programs_for_tests(const void*& vertex, const void*& fragment);
const void* texture_for_tests(Texture* t);
// TEST-ONLY, before the device starts: the CDRAM heap's kernel blocks may hold `bytes` at most, 0 for no cap; a block
// past it fails as a refused sceKernelAllocMemBlock does. Vita3K hands out more CDRAM than it reports free, so this is
// how a run there meets a console's limit. Only a host built with test controls sets it (hosts/vita/game_main.cpp).
void cap_cdram_blocks_for_tests(size_t bytes);

// What new device memory could still be had now. Textures take CDRAM first: what the CDRAM heap's
// shared blocks have free, then the kernel's free CDRAM in new blocks (an allocation of half a
// block or more gets a block of its own). Only when CDRAM is full do they go to LPDDR, which is
// the kernel's user memory that the C heap's arena and the GC heap grow into too.
struct FreeMemory {
    size_t heap_cdram = 0;    // free in the CDRAM heap's shared blocks
    size_t kernel_cdram = 0;  // the kernel's free CDRAM (sceKernelGetFreeMemorySize)
    size_t heap_lpddr = 0;    // free in the LPDDR heap's shared blocks
    size_t kernel_user = 0;   // the kernel's free user memory
    // What textures smaller than half a heap block can still get in CDRAM: the heap's free bytes,
    // plus the kernel's free CDRAM in whole heap blocks (16 MiB).
    size_t cdram_for_textures = 0;
};
// Zeros for the heaps when the device isn't up; the kernel's figures either way.
FreeMemory free_memory();
// Frees the memory the GPU is done with (retired allocations whose scene finished) now, so free_memory() counts it.
void collect_retired_memory();
// sceKernelGetFreeMemorySize can report a small negative free size (e.g. -1 MiB, or 0xFFF00000
// when stored in an unsigned 32-bit SceSize) once a partition is exhausted; clamping via signed
// 32-bit prevents ~4095 MiB wrap-around in logs and frames.tsv.
inline size_t clamp_kernel_free_bytes(uint32_t raw) {
    const int32_t signed_bytes = static_cast<int32_t>(raw);
    return signed_bytes > 0 ? static_cast<size_t>(signed_bytes) : 0;
}
// Pre-allocates shared CDRAM / LPDDR heap blocks up to `target_bytes` so later shared
// suballocations (< 8 MiB CDRAM / < 2 MiB LPDDR) don't stall mid-frame on
// sceKernelAllocMemBlock + sceGxmMapMemory. Requests at or above half a block use dedicated
// blocks and bypass the shared heap. Empty shared blocks remain reclaimable for GXM allocations.
size_t prewarm_cdram(size_t target_bytes);
size_t prewarm_lpddr(size_t target_bytes);
// Strictly non-blocking, zero-allocation reclaim of empty shared GXM LPDDR blocks for OOM
// handlers (operator new / Boehm GC kernel-memblock OOM). Only unmaps and frees blocks when called
// on the GXM owner thread with the LPDDR heap lock uncontended (try_lock) and the device not lost;
// calls from other threads flag a deferred trim for the next present() and return 0 so GXM syscalls
// never run concurrently across threads. Returns kernel user bytes reclaimed (0 if none or skipped).
size_t try_reclaim_empty_lpddr_for_oom() noexcept;

// Per-frame GPU figures for the probes: how long the CPU waited for the GPU (fences, read-back,
// finish) since the last call.
double take_gpu_wait_seconds();
// The same per frame for the hosts' frames.tsv columns, with the device memory work: kernel memory
// blocks made (allocated, mapped for the GPU) and released (unmapped, freed) and their time, and the
// time new buffers took to clear. Each call takes the figures since the last; a host takes them at the
// frame's start too, so a row covers what its work_ms covers. What happens inside a profile::Excluded
// scope (the screenshots) isn't counted, as it isn't in work_ms.
struct FrameFigures {
    double gpu_wait_seconds = 0;
    uint64_t blocks_made = 0, blocks_released = 0;
    double block_seconds = 0;
    double clear_seconds = 0;
};
FrameFigures take_frame_figures();

// What reached the screen since the last call, from the display queue's callback: each flip notes the vblank its
// buffer latched at, so the time the buffer before it stayed on screen is a count of vblanks. A flip meant to show for
// `vsync` vblanks (1 when the present doesn't wait) that stayed longer repeated its picture: the player saw a dropped
// frame for each vblank over. Flips happen after the GPU has drawn the frame, up to the display queue's depth (two
// frames) after the present that queued it, so a stall in the main thread shows here a frame or two later.
struct DisplayFigures {
    uint32_t flips = 0;           // buffers latched
    uint32_t vblanks = 0;         // the vblanks the buffers before them were shown for (the run's first flip has none)
    uint32_t missed_vblanks = 0;  // of those, the ones past each flip's vsync: repeats, dropped frames
    double max_interval_ms = 0;   // the longest a buffer stayed on screen
    uint32_t flips_lost = 0;      // flips not read in time (more than the record holds between two calls)
};
DisplayFigures take_display_figures();

// Packs RGBA8 rows into RGBA4444 (GXM U4U4U4U4_ABGR: R in bits 0-3, A in 12-15), rounding each
// channel to the nearest of 16 levels. Half the memory of RGBA8 for atlases that tolerate it.
void pack_rgba4444(const uint8_t* rgba, size_t pixels, uint16_t* out);

// --- Cg to GXP (shader_compiler.cpp) ----------------------------------------------------------
//
// GXP programs are compiled at run time by the console's own Cg compiler, SceShaccCg
// (ur0:data/libshacccg.suprx, the module vitaGL uses), and cached in ux0:data. No Sony SDK is
// involved at build time. If the module is missing, compile() fails with a message saying where
// it should be, and only cached programs can be used.
//
// Cache entries are named by a hash of the cache schema, the compile options, the profile, the
// source and the defines. Each file holds a header (schema, that key, the compiler's identity,
// the GXP's size and checksum) and the GXP. An entry is used only if the header, the checksum
// and the GXP's own layout (validate_gxp) are intact and, when the compiler is installed, it was
// made by the same compiler (its module file's size and time); else it is deleted and the
// program compiled again.
struct CompileResult {
    std::vector<uint8_t> gxp;
    std::string log;  // the compiler's diagnostics, or why nothing was compiled
    bool from_cache = false;
    bool from_precompiled = false;
    double seconds = 0;  // compile (or cache read) time
};
struct ShaderCacheStats {
    uint64_t precompiled_hits = 0;
    uint64_t runtime_cache_hits = 0;
    uint64_t runtime_compiles = 0;
    uint64_t misses = 0;
    bool compiler_loaded = false;
};
// Loads the compiler module once. False (with a reason) if it can't be loaded.
bool compiler_available(std::string* why = nullptr);
// True if libshacccg.suprx has already been loaded (does NOT load it).
bool compiler_loaded();
// Sets the writable runtime cache folder (default ux0:data/radical/shader-cache). Created on first write.
void set_cache_dir(const std::string& dir);
// Sets the read-only pre-compiled GXP cache path shipped in the VPK (either a single RGXP pack file
// such as app0:shader-cache.bin or a directory of <key>.gxp files such as app0:shader-cache).
// Checked before the writable runtime cache; empty disables pre-compiled lookup.
void set_precompiled_cache_dir(const std::string& dir);
// The clear programs themselves need the compiler on a cold boot. If they fail, the black
// display buffers are still available for a native error dialog before the device shuts down.
Device* boot_device(void (*clear_failed)(Device*));
// Before the first GXM scene only. Presents an opaque 960x544 RGBA image from CPU memory.
void present_boot_frame(const uint32_t* pixels);
// Validates a per-title pack or builds one from resumable runtime cache entries.
// The callback runs on the boot thread, only while rebuilding. False aborts setup.
bool prepare_shaders(const std::string& jobs_path, const std::string& pack_path,
                     const std::function<bool(unsigned, unsigned)>& progress, std::string& why);
// Counters of pre-compiled hits, runtime cache hits, runtime compiles, and compiler module load state.
ShaderCacheStats shader_cache_stats();
// Only read the shipped cache. Never invoke SceShaccCg or consult the writable cache for optional jobs.
bool load_precompiled(const CgCompileJob& job, std::vector<uint8_t>& gxp);
// True when the pre-compiled GXP cache (app0:shader-cache.bin / dir) already holds a valid entry for these inputs,
// without touching the runtime cache or loading SceShaccCg. Used by scene-load speculative warmup so unshipped
// variants never trigger runtime compilation.
bool has_precompiled_entry(Stage stage, const std::string& source, const std::vector<std::string>& defines);
// Compiles Cg source for the vertex or fragment profile with "NAME" or "NAME=VALUE" defines.
// `recompile` skips pre-compiled and runtime cache entries (deleting the runtime entry): for a cached program the
// device rejected.
bool compile(Stage stage, const std::string& source, const std::vector<std::string>& defines, CompileResult& out,
             bool recompile = false);
// For the GPU benchmark (hosts/vita/gpu_bench.cpp): compiles with the given fastmath and fastprecision options, never
// from or into a cache. Loads the compiler module.
bool compile_for_tests(Stage stage, const std::string& source, const std::vector<std::string>& defines, int fastmath,
                       int fastprecision, CompileResult& out);
// Enables sceCommonDialogUpdate() during present() for host-owned OS dialogs (e.g., SceMsgDialog on boot errors).
void set_common_dialog_active(bool active);

// The writable cache file compile() reads and writes for these inputs (for tests).
std::string cache_path(Stage stage, const std::string& source, const std::vector<std::string>& defines);

}  // namespace radical::gfx::gxm
