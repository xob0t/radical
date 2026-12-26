#pragma once

#include "core/env_switch.h"
#include "gfx/instance_inputs.h"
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

using gfx::instance_inputs;
using gfx::kInstanceColor;
using gfx::kInstanceRows;
uint8_t material_dynamic_batch_3d_flags(Material* material);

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
