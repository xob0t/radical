#pragma once

#include "gfx/device.h"

namespace radical::gfx {

// Reserved reflected inputs. All three rows must be present on every pass sharing the draw.
constexpr uint8_t kInstanceRows = 1u << 3;
constexpr uint8_t kInstanceColor = 1u << 4;

inline uint8_t instance_inputs(const Program& vs) {
    unsigned mask = 0;
    for (const auto& a : vs.inputs) {
        if (a.semantic != Semantic::TexCoord || a.index < 4 || a.index > 7) continue;
        if (a.components != 4) return 0;
        mask |= 1u << (a.index - 4);
    }
    return mask == 15 ? kInstanceRows | kInstanceColor : mask == 7 ? kInstanceRows : 0;
}

// Only a complete instance signature gives TEXCOORD7 the role of a color.
// This is called on layout misses for missing channels only.
inline uint32_t default_vertex_attrib_offset(const Program& vs, Semantic semantic, uint8_t index) {
    if (semantic == Semantic::TexCoord && index == 7 && (instance_inputs(vs) & kInstanceColor))
        return default_vertex_attrib_offset(Semantic::Color);
    return default_vertex_attrib_offset(semantic);
}

}  // namespace radical::gfx
