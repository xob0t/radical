#include "gfx/device.h"

#include <atomic>

namespace radical::gfx {

uint64_t Texture::next_alloc_id() noexcept {
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

Counters& counters() {
    static Counters c;
    return c;
}

size_t format_bytes(Format f) {
    switch (f) {
        case Format::R8: case Format::A8: case Format::P8: return 1;
        case Format::RG8: case Format::R16F: case Format::D16: case Format::RGBA4: return 2;
        case Format::RGBA8: case Format::RGBA8_SRGB: case Format::BGRA8: case Format::BGRA8_SRGB:
        case Format::RGBX8: case Format::RG16F: case Format::R32F: case Format::D24S8: case Format::D32F:
        case Format::RG11B10F: return 4;
        case Format::RGBA16_UNorm: case Format::RGBA16F: case Format::RG32F: case Format::D32FS8: return 8;
        case Format::RGBA32F: return 16;
        case Format::BC1: case Format::BC4: return 8;
        case Format::BC3: case Format::BC5: case Format::BC7: return 16;
        case Format::P4: case Format::Unknown: return 0;
    }
    return 0;
}

bool is_depth(Format f) {
    return f == Format::D16 || f == Format::D24S8 || f == Format::D32F || f == Format::D32FS8;
}

bool is_block(Format f) {
    return f == Format::BC1 || f == Format::BC3 || f == Format::BC4 || f == Format::BC5 || f == Format::BC7;
}

bool is_paletted(Format f) {
    return f == Format::P4 || f == Format::P8;
}

size_t palette_bytes(Format f) {
    if (f == Format::P4) return 64;
    if (f == Format::P8) return 1024;
    return 0;
}

size_t row_pitch(Format f, int width) {
    if (width <= 0) return 0;
    if (is_block(f)) return size_t((width + 3) / 4) * format_bytes(f);
    if (f == Format::P4) return size_t((width + 1) / 2);
    return size_t(width) * format_bytes(f);
}

size_t image_size(Format f, int width, int height) {
    if (width <= 0 || height <= 0) return 0;
    int rows = is_block(f) ? (height + 3) / 4 : height;
    return palette_bytes(f) + row_pitch(f, width) * size_t(rows);
}

size_t attrib_format_bytes(AttribFormat f) {
    switch (f) {
        case AttribFormat::Float32: case AttribFormat::UInt32: case AttribFormat::SInt32: return 4;
        case AttribFormat::Float16: case AttribFormat::UNorm16: case AttribFormat::SNorm16:
        case AttribFormat::UInt16: case AttribFormat::SInt16: return 2;
        default: return 1;
    }
}

namespace {
int g_injected_texture_failures = 0;
int g_injected_buffer_update_failures = 0;
ReclaimHandler g_reclaim;
ReclaimHandler g_prewarm_reclaim;
ReclaimHandler g_temp_rt_reclaim;
ReclaimHandler g_cold_texture_reclaim;
bool g_reclaiming = false;
ReclaimMode g_reclaim_mode = ReclaimMode::Oom;
}  // namespace

bool g_grabs_disabled_for_test = false;

void set_reclaim_handler(ReclaimHandler handler) { g_reclaim = std::move(handler); }

void set_prewarm_reclaim_handler(ReclaimHandler handler) { g_prewarm_reclaim = std::move(handler); }

void set_temp_rt_reclaim_handler(ReclaimHandler handler) { g_temp_rt_reclaim = std::move(handler); }

void set_cold_texture_reclaim_handler(ReclaimHandler handler) { g_cold_texture_reclaim = std::move(handler); }

bool reclaiming_proactively() { return g_reclaiming && g_reclaim_mode != ReclaimMode::Oom; }

size_t reclaim_memory(size_t bytes, ReclaimMode mode) {
    if (g_reclaiming) return 0;
    g_reclaiming = true;
    g_reclaim_mode = mode;
    size_t got = 0;
    if (g_prewarm_reclaim) got += g_prewarm_reclaim(bytes);
    if (g_temp_rt_reclaim && (bytes == 0 || got < bytes)) {
        got += g_temp_rt_reclaim(bytes > got ? bytes - got : 0);
    }
    if (mode != ReclaimMode::SoftProactive) {
        if (g_reclaim && (bytes == 0 || got < bytes)) {
            got += g_reclaim(bytes > got ? bytes - got : 0);
        }
        if (g_cold_texture_reclaim && (bytes == 0 || got < bytes)) {
            got += g_cold_texture_reclaim(bytes > got ? bytes - got : 0);
        }
    }
    g_reclaim_mode = ReclaimMode::Oom;
    g_reclaiming = false;
    return got;
}

void inject_texture_failures(int n) { g_injected_texture_failures = n > 0 ? n : 0; }

bool take_injected_texture_failure() {
    if (g_injected_texture_failures <= 0) return false;
    g_injected_texture_failures--;
    return true;
}

namespace {
bool g_fast_memory_full = false;
}
void simulate_fast_memory_full(bool full) { g_fast_memory_full = full; }
bool fast_memory_full_simulated() { return g_fast_memory_full; }

void inject_buffer_update_failures(int n) { g_injected_buffer_update_failures = n > 0 ? n : 0; }

bool take_injected_buffer_update_failure() {
    if (g_injected_buffer_update_failures <= 0) return false;
    g_injected_buffer_update_failures--;
    return true;
}

}  // namespace radical::gfx
