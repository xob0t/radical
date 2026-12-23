// Procedural unit primitive meshes and default material for GameObject.CreatePrimitive.
// Cached once per PrimitiveType and cleared in forget_primitive_mesh / forget_primitive_material
// when retired (scene unload, UnloadUnusedAssets, or DestroyImmediate).
#include <cmath>
#include <cstdint>
#include <vector>

#include "core/unity_math.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"

namespace radical::render {

namespace {

constexpr int kPrimitiveCount = 6;  // 0 Sphere, 1 Capsule, 2 Cylinder, 3 Cube, 4 Plane, 5 Quad
Mesh* g_primitive_meshes[kPrimitiveCount] = {};
Material* g_default_primitive_material = nullptr;

const char* kPrimitiveNames[kPrimitiveCount] = {"Sphere", "Capsule", "Cylinder", "Cube", "Plane", "Quad"};

struct MeshBuilder {
    std::vector<Vector3> pos;
    std::vector<Vector3> norm;
    std::vector<Vector2> uv;
    std::vector<uint32_t> idx;

    uint32_t vert(Vector3 p, Vector3 n, Vector2 t) {
        const uint32_t i = uint32_t(pos.size());
        pos.push_back(p);
        norm.push_back(n);
        uv.push_back(t);
        return i;
    }

    void tri(uint32_t a, uint32_t b, uint32_t c) {
        idx.push_back(a);
        idx.push_back(b);
        idx.push_back(c);
    }

    void quad(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        tri(a, b, c);
        tri(a, c, d);
    }
};

void build_cube(MeshBuilder& b) {
    // 6 faces x 4 vertices in [-0.5, 0.5]^3 with outward CW winding (left-handed: dot(cross(e1,e2), n) > 0).
    struct Face {
        Vector3 n, p0, p1, p2, p3;
    };
    const Face faces[6] = {
        // -Z (front)
        {{0, 0, -1}, {-0.5f, -0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}},
        // +Z (back)
        {{0, 0, 1}, {0.5f, -0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}, {-0.5f, -0.5f, 0.5f}},
        // +Y (top)
        {{0, 1, 0}, {-0.5f, 0.5f, -0.5f}, {-0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, -0.5f}},
        // -Y (bottom)
        {{0, -1, 0}, {-0.5f, -0.5f, 0.5f}, {-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, 0.5f}},
        // +X (right)
        {{1, 0, 0}, {0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}, {0.5f, -0.5f, 0.5f}},
        // -X (left)
        {{-1, 0, 0}, {-0.5f, -0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, -0.5f}, {-0.5f, -0.5f, -0.5f}},
    };
    for (const Face& f : faces) {
        const uint32_t v0 = b.vert(f.p0, f.n, {0, 0});
        const uint32_t v1 = b.vert(f.p1, f.n, {0, 1});
        const uint32_t v2 = b.vert(f.p2, f.n, {1, 1});
        const uint32_t v3 = b.vert(f.p3, f.n, {1, 0});
        b.quad(v0, v1, v2, v3);
    }
}

void build_quad(MeshBuilder& b) {
    const Vector3 n{0, 0, -1};
    const uint32_t v0 = b.vert({-0.5f, -0.5f, 0}, n, {0, 0});
    const uint32_t v1 = b.vert({-0.5f, 0.5f, 0}, n, {0, 1});
    const uint32_t v2 = b.vert({0.5f, 0.5f, 0}, n, {1, 1});
    const uint32_t v3 = b.vert({0.5f, -0.5f, 0}, n, {1, 0});
    b.quad(v0, v1, v2, v3);
}

void build_plane(MeshBuilder& b) {
    // 10x10 subdivisions spanning [-5, 5] in X and Z, normal +Y.
    constexpr int kSegs = 10;
    constexpr int kCols = kSegs + 1;
    for (int iz = 0; iz <= kSegs; ++iz) {
        const float v = float(iz) / float(kSegs);
        const float z = -5.0f + 10.0f * v;
        for (int ix = 0; ix <= kSegs; ++ix) {
            const float u = float(ix) / float(kSegs);
            const float x = -5.0f + 10.0f * u;
            b.vert({x, 0.0f, z}, {0.0f, 1.0f, 0.0f}, {1.0f - u, 1.0f - v});
        }
    }
    for (int iz = 0; iz < kSegs; ++iz) {
        for (int ix = 0; ix < kSegs; ++ix) {
            const uint32_t i00 = uint32_t(iz * kCols + ix);
            const uint32_t i01 = uint32_t((iz + 1) * kCols + ix);
            const uint32_t i11 = uint32_t((iz + 1) * kCols + ix + 1);
            const uint32_t i10 = uint32_t(iz * kCols + ix + 1);
            b.quad(i00, i01, i11, i10);
        }
    }
}

void build_sphere(MeshBuilder& b) {
    // Radius 0.5 UV sphere; slices divisible by 4 and stacks even so bounds hit exact +-0.5.
    constexpr int kSlices = 24;
    constexpr int kStacks = 16;
    constexpr float kRadius = 0.5f;
    constexpr int kCols = kSlices + 1;
    for (int iy = 0; iy <= kStacks; ++iy) {
        const float v = float(iy) / float(kStacks);
        const float phi = unity_math::kPi * v;
        const float sp = std::sin(phi);
        const float cp = std::cos(phi);
        for (int ix = 0; ix <= kSlices; ++ix) {
            const float u = float(ix) / float(kSlices);
            const float theta = 2.0f * unity_math::kPi * u;
            const float nx = sp * std::cos(theta);
            const float ny = cp;
            const float nz = sp * std::sin(theta);
            b.vert({kRadius * nx, kRadius * ny, kRadius * nz}, {nx, ny, nz}, {u, 1.0f - v});
        }
    }
    for (int iy = 0; iy < kStacks; ++iy) {
        for (int ix = 0; ix < kSlices; ++ix) {
            const uint32_t i00 = uint32_t(iy * kCols + ix);
            const uint32_t i10 = uint32_t(iy * kCols + ix + 1);
            const uint32_t i01 = uint32_t((iy + 1) * kCols + ix);
            const uint32_t i11 = uint32_t((iy + 1) * kCols + ix + 1);
            if (iy > 0) b.tri(i00, i10, i11);
            if (iy < kStacks - 1) b.tri(i00, i11, i01);
        }
    }
}

void build_capsule(MeshBuilder& b) {
    // Radius 0.5, total height 2.0 (cylinder [-0.5, 0.5] + two hemispheres).
    constexpr int kSlices = 24;
    constexpr int kHemi = 8;
    constexpr float kRadius = 0.5f;
    constexpr float kHalfCyl = 0.5f;
    constexpr int kCols = kSlices + 1;
    const int total_rings = 2 * kHemi + 1;  // top hemisphere (0..kHemi) + bottom hemisphere (kHemi..2*kHemi)
    auto add_ring = [&](float y_offset, float phi, float v_uv) {
        const float sp = std::sin(phi);
        const float cp = std::cos(phi);
        for (int ix = 0; ix <= kSlices; ++ix) {
            const float u = float(ix) / float(kSlices);
            const float theta = 2.0f * unity_math::kPi * u;
            const float nx = sp * std::cos(theta);
            const float ny = cp;
            const float nz = sp * std::sin(theta);
            b.vert({kRadius * nx, y_offset + kRadius * ny, kRadius * nz}, {nx, ny, nz}, {u, v_uv});
        }
    };
    for (int i = 0; i <= kHemi; ++i) {
        const float phi = 0.5f * unity_math::kPi * (float(i) / float(kHemi));
        const float y = kHalfCyl + kRadius * std::cos(phi);
        add_ring(kHalfCyl, phi, (y + 1.0f) * 0.5f);
    }
    for (int i = 0; i <= kHemi; ++i) {
        const float phi = 0.5f * unity_math::kPi * (1.0f + float(i) / float(kHemi));
        const float y = -kHalfCyl + kRadius * std::cos(phi);
        add_ring(-kHalfCyl, phi, (y + 1.0f) * 0.5f);
    }
    for (int iy = 0; iy < total_rings; ++iy) {
        for (int ix = 0; ix < kSlices; ++ix) {
            const uint32_t i00 = uint32_t(iy * kCols + ix);
            const uint32_t i10 = uint32_t(iy * kCols + ix + 1);
            const uint32_t i01 = uint32_t((iy + 1) * kCols + ix);
            const uint32_t i11 = uint32_t((iy + 1) * kCols + ix + 1);
            if (iy > 0) b.tri(i00, i10, i11);
            if (iy < total_rings - 1) b.tri(i00, i11, i01);
        }
    }
}

void build_cylinder(MeshBuilder& b) {
    // Radius 0.5, height 2.0 (y in [-1, 1]), side tube + top/bottom flat caps.
    constexpr int kSlices = 24;
    constexpr float kRadius = 0.5f;
    constexpr float kHalfH = 1.0f;
    const uint32_t side_base = uint32_t(b.pos.size());
    for (int ix = 0; ix <= kSlices; ++ix) {
        const float u = float(ix) / float(kSlices);
        const float theta = 2.0f * unity_math::kPi * u;
        const float ct = std::cos(theta);
        const float st = std::sin(theta);
        const Vector3 n{ct, 0.0f, st};
        b.vert({kRadius * ct, kHalfH, kRadius * st}, n, {u, 1.0f});
        b.vert({kRadius * ct, -kHalfH, kRadius * st}, n, {u, 0.0f});
    }
    for (int ix = 0; ix < kSlices; ++ix) {
        const uint32_t t0 = side_base + uint32_t(2 * ix);
        const uint32_t b0 = t0 + 1;
        const uint32_t t1 = t0 + 2;
        const uint32_t b1 = t0 + 3;
        b.quad(t0, t1, b1, b0);
    }
    // Top cap (+Y).
    const uint32_t top_center = b.vert({0.0f, kHalfH, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.5f, 0.5f});
    const uint32_t top_ring = uint32_t(b.pos.size());
    for (int ix = 0; ix <= kSlices; ++ix) {
        const float theta = 2.0f * unity_math::kPi * (float(ix) / float(kSlices));
        const float ct = std::cos(theta);
        const float st = std::sin(theta);
        b.vert({kRadius * ct, kHalfH, kRadius * st}, {0.0f, 1.0f, 0.0f}, {0.5f + 0.5f * ct, 0.5f + 0.5f * st});
    }
    for (int ix = 0; ix < kSlices; ++ix) b.tri(top_center, top_ring + uint32_t(ix + 1), top_ring + uint32_t(ix));
    // Bottom cap (-Y).
    const uint32_t bot_center = b.vert({0.0f, -kHalfH, 0.0f}, {0.0f, -1.0f, 0.0f}, {0.5f, 0.5f});
    const uint32_t bot_ring = uint32_t(b.pos.size());
    for (int ix = 0; ix <= kSlices; ++ix) {
        const float theta = 2.0f * unity_math::kPi * (float(ix) / float(kSlices));
        const float ct = std::cos(theta);
        const float st = std::sin(theta);
        b.vert({kRadius * ct, -kHalfH, kRadius * st}, {0.0f, -1.0f, 0.0f}, {0.5f + 0.5f * ct, 0.5f - 0.5f * st});
    }
    for (int ix = 0; ix < kSlices; ++ix) b.tri(bot_center, bot_ring + uint32_t(ix), bot_ring + uint32_t(ix + 1));
}

}  // namespace

void forget_primitive_mesh(const Mesh* m) {
    for (Mesh*& slot : g_primitive_meshes)
        if (slot == m) slot = nullptr;
}

void forget_primitive_material(const Material* m) {
    if (g_default_primitive_material == m) g_default_primitive_material = nullptr;
}

Mesh* primitive_mesh(int primitive_type) {
    if (primitive_type < 0 || primitive_type >= kPrimitiveCount) return nullptr;
    Mesh*& slot = g_primitive_meshes[primitive_type];
    if (slot && !slot->is_destroyed()) return slot;

    MeshBuilder b;
    switch (primitive_type) {
        case 0: build_sphere(b); break;
        case 1: build_capsule(b); break;
        case 2: build_cylinder(b); break;
        case 3: build_cube(b); break;
        case 4: build_plane(b); break;
        case 5: build_quad(b); break;
        default: return nullptr;
    }

    auto* mesh = new Mesh();
    mesh->name = kPrimitiveNames[primitive_type];
    mesh->managed_class = render_classes().mesh;
    mesh->hide_flags = 61;  // HideAndDontSave
    mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(b.pos.data()),
                      int(b.pos.size()), true);
    mesh->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(b.norm.data()),
                      int(b.norm.size()), false);
    mesh->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(b.uv.data()),
                      int(b.uv.size()), false);
    mesh->set_indices(0, 0, b.idx.data(), int(b.idx.size()), true, 0);
    slot = mesh;
    return mesh;
}

Material* default_primitive_material() {
    if (g_default_primitive_material && !g_default_primitive_material->is_destroyed())
        return g_default_primitive_material;
    Shader* s = find_shader("Standard");
    if (!s) s = find_shader("Legacy Shaders/Diffuse");
    if (!s) s = find_shader("Diffuse");
    if (!s) s = find_shader("Sprites/Default");
    auto* m = new Material();
    m->name = "Default-Material";
    m->shader = s;
    m->hide_flags = 61;  // HideAndDontSave
    m->managed_class = render_classes().material;
    if (s) m->apply_shader_defaults();
    g_default_primitive_material = m;
    return m;
}

}  // namespace radical::render
