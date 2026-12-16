#pragma once

#include <cstdint>
#include <cstring>
#include "core/unity_math.h"

namespace radical::render {

// Texture storage is byte-addressed. Avoid assuming alignment or aliasing it as uint16_t.
inline void write_half_color(uint8_t* dst, Color c) {
    const uint16_t v[] = {unity_math::float_to_half(c.r), unity_math::float_to_half(c.g),
                          unity_math::float_to_half(c.b), unity_math::float_to_half(c.a)};
    std::memcpy(dst, v, sizeof v);
}

inline Color read_half_color(const uint8_t* src) {
    uint16_t v[4];
    std::memcpy(v, src, sizeof v);
    return {unity_math::half_to_float(v[0]), unity_math::half_to_float(v[1]),
            unity_math::half_to_float(v[2]), unity_math::half_to_float(v[3])};
}

inline void expand_half_colors(uint8_t* dst, const uint8_t* src, size_t count) {
    for (size_t i = 0; i < count; ++i, dst += 8, src += 4)
        write_half_color(dst, {src[0] / 255.f, src[1] / 255.f, src[2] / 255.f, src[3] / 255.f});
}

}  // namespace radical::render
