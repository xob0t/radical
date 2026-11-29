// What the sceGxm backend (device_gxm.cpp) offers beyond gfx::Device: its memory figures, the
// shader compiler behind GXP programs, and texture packing helpers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "gfx/device.h"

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
    size_t buffers = 0;         // bytes of vertex and index buffers (dynamic, static, rings)
    size_t fixed = 0;           // display buffers, GXM rings, patcher, notification-free extras
    size_t vertex_programs = 0, fragment_programs = 0;  // patched variants made
    size_t scenes = 0;          // scenes ended since start
    size_t draws = 0;
};
MemoryStats memory_stats();

// Per-frame GPU figures for the probes: how long the CPU waited for the GPU (fences, read-back,
// finish) since the last call.
double take_gpu_wait_seconds();

// Packs RGBA8 rows into RGBA4444 (GXM U4U4U4U4_ABGR: R in bits 0-3, A in 12-15), rounding each
// channel to the nearest of 16 levels. Half the memory of RGBA8 for atlases that tolerate it.
void pack_rgba4444(const uint8_t* rgba, size_t pixels, uint16_t* out);

// --- Cg to GXP (shader_compiler.cpp) ----------------------------------------------------------
//
// GXP programs are compiled at run time by the console's own Cg compiler, SceShaccCg
// (ur0:data/libshacccg.suprx, the module vitaGL uses), and cached in ux0:data by a hash of
// the source, profile and defines. No Sony SDK is involved at build time. If the module is
// missing, compile() fails with a message saying where it should be.
struct CompileResult {
    std::vector<uint8_t> gxp;
    std::string log;  // the compiler's diagnostics, or why nothing was compiled
    bool from_cache = false;
    double seconds = 0;  // compile (or cache read) time
};
// Loads the compiler module once. False (with a reason) if it can't be loaded.
bool compiler_available(std::string* why = nullptr);
// Sets the cache folder (default ux0:data/radical/shader-cache). Created on first write.
void set_cache_dir(const std::string& dir);
// Compiles Cg source for the vertex or fragment profile with "NAME" or "NAME=VALUE" defines.
bool compile(Stage stage, const std::string& source, const std::vector<std::string>& defines, CompileResult& out);

}  // namespace radical::gfx::gxm
