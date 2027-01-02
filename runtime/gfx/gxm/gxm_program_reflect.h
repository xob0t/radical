// Portable GXP parameter reflection helpers shared by device_gxm.cpp and PC unit tests.
//
// Bridges differences between Sony's Cg compiler (psp2cgc / SceShaccCg) and open-source GLSL/SPIR-V
// compilers (such as vita-shaderc) when binding GXP vertex inputs and default uniform buffers:
// - Name-based semantic fallback when a vertex attribute carries SCE_GXM_PARAMETER_SEMANTIC_NONE.
// - Bounds checking / clamping for default-buffer uniforms against default_uniform_bytes, so unused
//   trailing parameters listed past the default buffer's allocated size can never be written out of bounds.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

#include "gfx/device.h"

namespace radical::gfx::gxm {

inline Semantic semantic_from_attribute_name(const char* raw_name, uint8_t& index_out) {
    index_out = 0;
    if (!raw_name || !*raw_name) return Semantic::Other;
    std::string s;
    s.reserve(32);
    for (const char* p = raw_name; *p && s.size() < 64; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        s.push_back(char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
    }
    std::string_view v = s;
    if (v.size() > 3 && v.substr(0, 3) == "in_") v.remove_prefix(3);
    else if (v.size() > 2 && v.substr(0, 2) == "a_") v.remove_prefix(2);

    if (v == "position") return Semantic::Position;
    if (v == "normal") return Semantic::Normal;
    if (v == "tangent") return Semantic::Tangent;
    if (v == "color" || v == "color0") return Semantic::Color;
    if (v == "blendweight" || v == "blendweights") return Semantic::BlendWeight;
    if (v == "blendindices") return Semantic::BlendIndices;
    if (v == "texcoord" || v == "uv") {
        index_out = 0;
        return Semantic::TexCoord;
    }
    if (v.size() == 9 && v.substr(0, 8) == "texcoord" && v[8] >= '0' && v[8] <= '7') {
        index_out = uint8_t(v[8] - '0');
        return Semantic::TexCoord;
    }
    if (v.size() == 3 && v.substr(0, 2) == "uv" && v[2] >= '0' && v[2] <= '7') {
        index_out = uint8_t(v[2] - '0');
        return Semantic::TexCoord;
    }
    return Semantic::Other;
}

struct DefaultUniformBounds {
    bool in_bounds = false;
    uint32_t max_array = 0;
    uint32_t max_floats = 0;
};

// Checks a default-buffer (container 14) uniform parameter against `default_uniform_bytes`.
// In GXP, container-14 `resource_word` is always a 4-byte word offset (even for F16 parameters).
// Returns `in_bounds = false` when the parameter starts at or past `default_uniform_bytes` (e.g.
// unused trailing uniforms emitted by vita-shaderc) or even one component cannot fit. When a
// trailing vector (e.g. `vec4 cutoutParams` where only `.xy` is read) or array starts inside the
// buffer and extends past `default_uniform_bytes`, clamps `max_floats` / `max_array` to the prefix
// that fits inside `[0, default_uniform_bytes)` so `sceGxmSetUniformDataF` never writes out of bounds.
inline DefaultUniformBounds clamp_default_uniform(uint32_t resource_word, uint32_t component_bytes,
                                                  uint32_t components, uint32_t array,
                                                  uint32_t default_uniform_bytes) {
    if (default_uniform_bytes == 0 || component_bytes == 0 || components == 0) return {};
    const uint64_t start = uint64_t(resource_word) * 4u;
    if (start >= default_uniform_bytes) return {};
    const uint64_t avail = default_uniform_bytes - start;
    const uint32_t count = std::max(1u, array);
    if (count == 1u) {
        const uint32_t fit_comps = std::min<uint32_t>(components, uint32_t(avail / component_bytes));
        if (fit_comps == 0u) return {};
        return {true, 1u, fit_comps};
    }
    const uint64_t elem_size = uint64_t(components) * component_bytes;
    if (avail < elem_size) {
        const uint32_t fit_comps = std::min<uint32_t>(components, uint32_t(avail / component_bytes));
        if (fit_comps == 0u) return {};
        return {true, 1u, fit_comps};
    }
    const uint64_t elem_stride = (components == 3u && component_bytes == 4u) ? 16u : elem_size;
    const uint32_t fit = std::min<uint32_t>(count, uint32_t(1u + (avail - elem_size) / elem_stride));
    return {true, fit, fit * components};
}

}  // namespace radical::gfx::gxm
