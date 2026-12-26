#pragma once

#include "core/env_switch.h"
#include "gfx/device.h"
#include "render/matrix.h"

namespace radical::render {

class Material;

namespace detail {

inline bool gpu_instancing_enabled(const gfx::Device* dev) {
    static const bool enabled = env_switch("RADICAL_GPU_INSTANCING", true);
    return enabled && dev && dev->supports_instancing();
}

struct InstanceRows {
    Vector4 x, y, z;

    static InstanceRows from_columns(Vector3 a, Vector3 b, Vector3 c, Vector3 t) {
        return {{a.x, b.x, c.x, t.x}, {a.y, b.y, c.y, t.y}, {a.z, b.z, c.z, t.z}};
    }
    static InstanceRows from_world(const Matrix4& w) {
        return {{w.m[0], w.m[4], w.m[8], w.m[12]},
                {w.m[1], w.m[5], w.m[9], w.m[13]},
                {w.m[2], w.m[6], w.m[10], w.m[14]}};
    }
};
struct ParticleInstance {
    InstanceRows rows;
    uint32_t color;
};
static_assert(sizeof(InstanceRows) == 48 && sizeof(ParticleInstance) == 52);

// Reserved reflected inputs. All three rows must be present on every pass sharing the draw.
constexpr uint8_t kInstanceRows = 1u << 3;
constexpr uint8_t kInstanceColor = 1u << 4;
uint8_t material_dynamic_batch_3d_flags(Material* material);

inline uint8_t instance_inputs(const gfx::Program& vs) {
    unsigned mask = 0;
    for (const auto& a : vs.inputs) {
        if (a.semantic != gfx::Semantic::TexCoord || a.index < 4 || a.index > 7) continue;
        if (a.components != 4) return 0;
        mask |= 1u << (a.index - 4);
    }
    return mask == 15 ? kInstanceRows | kInstanceColor : mask == 7 ? kInstanceRows : 0;
}

// Geometry can point at the mesh cache. Never mutate that array.
inline void bind_instances(gfx::DrawCall& c, gfx::VertexAttrib (&attrs)[16], gfx::Buffer* vb, uint32_t offset,
                           uint32_t count, bool color) {
    const uint8_t slot = uint8_t(c.stream_count++);
    for (int i = 0; i < c.attrib_count; ++i) attrs[i] = c.attribs[i];
    c.attribs = attrs;
    for (uint8_t i = 0; i < 3; ++i)
        attrs[c.attrib_count++] = {gfx::Semantic::TexCoord, uint8_t(4 + i), gfx::AttribFormat::Float32, 4,
                                   slot, uint16_t(i * 16)};
    if (color) attrs[c.attrib_count++] = {gfx::Semantic::TexCoord, 7, gfx::AttribFormat::UNorm8, 4, slot, 48};
    c.streams[slot] = {vb, color ? 52u : 48u, offset, true};
    c.instance_count = count;
}

}  // namespace detail
}  // namespace radical::render
