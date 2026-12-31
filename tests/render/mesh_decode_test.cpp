// Mesh assets (render/mesh_decode.h), from a synthetic serialized mesh, no game data: the vertex data's channels in
// two streams (the second starting at a 16-byte boundary), 16- and 32-bit indices, two submeshes with a base vertex,
// the bounds and the readable flag; a layout that doesn't fit the data is refused.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gfx/device.h"
#include "render/mesh_decode.h"
#include "render/objects.h"
#include "render/skinning.h"
#include "render/sprite.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::render;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

template <class T>
void put(std::vector<uint8_t>& v, size_t at, T x) {
    if (v.size() < at + sizeof(T)) v.resize(at + sizeof(T));
    std::memcpy(v.data() + at, &x, sizeof(T));
}

std::vector<float> floats(const std::vector<uint8_t>& b) {
    std::vector<float> f(b.size() / 4);
    std::memcpy(f.data(), b.data(), f.size() * 4);
    return f;
}

// Five vertices. Stream 0: position (float3) at 0, uv0 (float2) at 12, stride 20. Stream 1: color (UNorm8 x4) at
// 0, stride 4, starting at 5 * 20 = 100 rounded up to 112.
SerializedMesh five_vertices() {
    SerializedMesh s;
    s.vertex_count = 5;
    s.channels.assign(14, {});
    s.channels[0] = {0, 0, uint8_t(gfx::AttribFormat::Float32), 3};
    s.channels[4] = {0, 12, uint8_t(gfx::AttribFormat::Float32), 2};
    s.channels[3] = {1, 0, uint8_t(gfx::AttribFormat::UNorm8), 4};
    s.vertex_data.assign(112 + 20, 0xEE);
    for (int v = 0; v < 5; v++) {
        put(s.vertex_data, size_t(v) * 20 + 0, float(v));
        put(s.vertex_data, size_t(v) * 20 + 4, float(10 * v));
        put(s.vertex_data, size_t(v) * 20 + 8, 0.0f);
        put(s.vertex_data, size_t(v) * 20 + 12, 0.25f * v);
        put(s.vertex_data, size_t(v) * 20 + 16, 1.0f - 0.25f * v);
        for (int c = 0; c < 4; c++) s.vertex_data[112 + size_t(v) * 4 + size_t(c)] = uint8_t(v * 10 + c);
    }
    return s;
}

}  // namespace

RADICAL_TEST_MAIN() {
    // 1. The stream layout.
    {
        SerializedMesh s = five_vertices();
        std::vector<MeshStream> st;
        expect(mesh_stream_layout(s, st, nullptr) && st[0].offset == 0 && st[0].stride == 20 && st[1].offset == 112 &&
                   st[1].stride == 4,
               "streams: stream 0 stride 20; stream 1 at the next 16-byte boundary, stride 4");
        s.vertex_data.resize(120);
        std::string why;
        expect(!mesh_stream_layout(s, st, &why) && !why.empty(), "streams: data shorter than the layout is refused");
    }

    // Serialized ChannelInfo can carry flags even on an absent attribute.
    {
        SerializedMesh s = five_vertices();
        s.channels[1] = {0, 20, uint8_t(gfx::AttribFormat::Float32), 0x30};
        s.channels[3].dimension = 0x34;
        s.channels[4].dimension = 0x12;
        std::vector<MeshStream> st;
        expect(mesh_stream_layout(s, st, nullptr) && st[0].stride == 20 && st[1].offset == 112 && st[1].stride == 4,
               "streams: packed dimensions preserve strides and alignment");
        auto* m = new Mesh();
        std::vector<uint8_t> out;
        expect(decode_serialized_mesh(s, m, nullptr) && !m->has_channel(1) &&
                   m->get_channel(3, gfx::AttribFormat::UNorm8, 4, out) && out.size() == 20 && out.back() == 43 &&
                   m->get_channel(4, gfx::AttribFormat::Float32, 2, out) && out.size() == 40 && floats(out)[8] == 1,
               "decode: packed dimensions give the correct attribute widths");
        s.channels[0].dimension = 0x30;
        std::string why;
        expect(!decode_serialized_mesh(s, new Mesh(), &why) && why == "no position channel",
               "decode: flags alone do not supply a position");
    }

    // 2. Two submeshes from 16-bit indices: a triangle, then a quad's two triangles from base vertex 1.
    {
        SerializedMesh s = five_vertices();
        s.index_format = 0;
        const uint16_t idx[9] = {0, 1, 2, 0, 1, 2, 2, 3, 0};
        s.index_buffer.assign(reinterpret_cast<const uint8_t*>(idx), reinterpret_cast<const uint8_t*>(idx) + sizeof idx);
        s.submeshes = {{0, 3, 0, 0}, {6, 6, 0, 1}};
        s.center = {2, 20, 0};
        s.extents = {2, 20, 0};
        auto* m = new Mesh();
        std::string why;
        const bool ok = decode_serialized_mesh(s, m, &why);
        if (!ok) std::printf("  %s\n", why.c_str());
        expect(ok && m->vertex_count() == 5 && m->submesh_count() == 2, "decode: five vertices, two submeshes");
        std::vector<uint8_t> out;
        expect(m->get_channel(0, gfx::AttribFormat::Float32, 3, out) && floats(out).size() == 15 && floats(out)[3] == 1 &&
                   floats(out)[4] == 10 && floats(out)[14] == 0,
               "decode: positions from stream 0");
        expect(m->get_channel(4, gfx::AttribFormat::Float32, 2, out) && floats(out)[2] == 0.25f && floats(out)[9] == 0.0f,
               "decode: uv0 from stream 0 at offset 12");
        expect(m->has_channel(3) && m->channel(3)->format == gfx::AttribFormat::UNorm8 && m->channel(3)->dim == 4 &&
                   m->get_channel(3, gfx::AttribFormat::UNorm8, 4, out) && out.size() == 20 && out[0] == 0 && out[19] == 43,
               "decode: color from stream 1 (UNorm8 x4)");
        std::vector<uint32_t> ix;
        expect(m->get_indices(0, false, ix) && ix == std::vector<uint32_t>({0, 1, 2}), "decode: submesh 0's triangle");
        expect(m->get_indices(1, false, ix) && ix == std::vector<uint32_t>({0, 1, 2, 2, 3, 0}) && m->base_vertex(1) == 1,
               "decode: submesh 1 from byte 6, base vertex 1");
        expect(m->center.x == 2 && m->center.y == 20 && m->extents.y == 20, "decode: the serialized bounds");
        expect(m->readable, "decode: a readable mesh stays readable");
    }

    // 3. 32-bit indices, lines topology, and a mesh that isn't readable.
    {
        SerializedMesh s = five_vertices();
        s.index_format = 1;
        const uint32_t idx[4] = {0, 4, 4, 2};
        s.index_buffer.assign(reinterpret_cast<const uint8_t*>(idx), reinterpret_cast<const uint8_t*>(idx) + sizeof idx);
        s.submeshes = {{0, 4, 3, 0}};
        s.readable = false;
        auto* m = new Mesh();
        expect(decode_serialized_mesh(s, m, nullptr) && m->topology(0) == 3 && m->indices(0) &&
                   m->indices(0)->format == gfx::AttribFormat::UInt16,
               "decode: 32-bit indices that fit are kept small; lines topology");
        std::vector<uint32_t> ix;
        expect(!m->readable && !m->get_indices(0, false, ix), "decode: a mesh that isn't readable refuses read-back");
        // The engine's own CPU users (batcher, texture pack copies) still read it: the CPU copies are there.
        std::vector<uint8_t> out;
        expect(m->has_cpu_data() && m->read_indices(0, false, ix) && ix == std::vector<uint32_t>({0, 4, 4, 2}) &&
                   m->read_channel(0, gfx::AttribFormat::Float32, 3, out) && floats(out).size() == 15 && floats(out)[12] == 4,
               "decode: a mesh that isn't readable keeps its CPU data for the engine");
    }

    // 4. Refused: no position, indices past the buffer.
    {
        SerializedMesh s = five_vertices();
        s.channels[0].dimension = 0;
        auto* m = new Mesh();
        expect(!decode_serialized_mesh(s, m, nullptr) && m->vertex_count() == 0, "decode: no position channel is refused");
        SerializedMesh t = five_vertices();
        t.index_buffer.assign(4, 0);
        t.submeshes = {{0, 6, 0, 0}};
        auto* n = new Mesh();
        expect(!decode_serialized_mesh(t, n, nullptr) && n->vertex_count() == 0, "decode: indices past the buffer are refused");
        // A topology that isn't a MeshTopology (an index blob's kind is Indices + topology: 255 would wrap).
        for (int topo : {1, 6, 255, -1}) {
            SerializedMesh u = five_vertices();
            const uint16_t idx[3] = {0, 1, 2};
            u.index_buffer.assign(reinterpret_cast<const uint8_t*>(idx), reinterpret_cast<const uint8_t*>(idx) + sizeof idx);
            u.submeshes = {{0, 3, topo, 0}};
            auto* k = new Mesh();
            std::string why;
            expect(!decode_serialized_mesh(u, k, &why) && k->vertex_count() == 0 && !why.empty(),
                   ("decode: submesh topology " + std::to_string(topo) + " is refused").c_str());
        }
    }

    // 5. A new or cleared mesh has one empty submesh (Unity's): SetTriangles(empty, 0) after an empty SetVertices.
    {
        auto* m = new Mesh();
        expect(m->submesh_count() == 1 && !m->indices(0), "a new mesh: one empty submesh");
        m->set_indices(0, 0, nullptr, 0, true, 0);
        expect(m->submesh_count() == 1, "SetTriangles(empty, 0) on it keeps one submesh");
    }

    // The two joints bind at x=2 and x=4 relative to a root at x=10. Move the second by 4,
    // then rotate the first through 90 degrees around its pivot. Never skin last frame's output.
    for (int influences : {2, 4}) {
        SerializedMesh s;
        s.vertex_count = 1;
        s.readable = false;
        s.channels.resize(14);
        s.channels[0] = {0, 0, uint8_t(gfx::AttribFormat::Float32), 3};
        s.channels[1] = {0, 12, uint8_t(gfx::AttribFormat::Float32), 3};
        s.channels[2] = {0, 24, uint8_t(gfx::AttribFormat::Float32), 4};
        s.channels[12] = {1, 0, uint8_t(gfx::AttribFormat::Float32), uint8_t(influences)};
        s.channels[13] = {1, uint8_t(4 * influences), uint8_t(gfx::AttribFormat::UInt16), uint8_t(influences)};
        put(s.vertex_data, 0, Vector3{3, 0, 0});
        put(s.vertex_data, 12, Vector3{0, 1, 0});
        put(s.vertex_data, 24, Vector4{1, 0, 0, -1});
        for (int j = 0; j < influences; ++j) {
            put(s.vertex_data, 48 + 4 * j, j == 0 ? 0.25f : j == influences - 1 ? 0.75f : 0.f);
            put(s.vertex_data, 48 + 4 * influences + 2 * j, uint16_t(j == 0 ? 0 : 1));
        }
        s.bind_poses.assign(2, Matrix4::identity());
        s.bind_poses[0].at(0, 3) = -2;
        s.bind_poses[1].at(0, 3) = -4;
        Mesh mesh;
        Transform a, b;
        a.set_local_position({12, 0, 0});
        b.set_local_position({14, 0, 0});
        SkinnedMeshRenderer skin;
        skin.bone_ids = {a.instance_id, b.instance_id};
        Matrix4 world = Matrix4::identity();
        world.at(0, 3) = 10;
        std::vector<SkinnedVertex> out;
        auto deform = [&] { return skin_vertices(mesh, skin, world, out) && out.size() == 1; };
        expect(decode_serialized_mesh(s, &mesh, nullptr) && deform() && out[0].position.x == 3,
               "skin: non-readable mesh at bind pose stays in root space");
        b.set_local_position({18, 0, 0});
        expect(deform() && out[0].position.x == 6 && out[0].normal.y == 1,
               "skin: weighted translation moves the position only, including the last influence");
        skin.mesh_id = mesh.instance_id;
        skin.update_when_offscreen = true;
        Vector3 center, extents;
        skin.compute_local_bounds(center, extents);
        expect(center.x == 15 && extents.x == 2, "skin: each influencing bone bounds the full vertex");
        auto binds = s.bind_poses;
        binds[1].at(0, 3) = -2;
        mesh.set_bind_poses(binds);
        skin.compute_local_bounds(center, extents);
        expect(center.x == 16 && extents.x == 3, "skin: changing bind poses rebuilds the bone boxes");
        mesh.set_bind_poses(s.bind_poses);
        skin.bone_ids[1] = 0;
        a.local_rotation = {0, 0, 0.70710678f, 0.70710678f};
        a.mark_transform_changed();
        expect(deform() && std::fabs(out[0].position.x - 2) < 1e-5f && std::fabs(out[0].position.y - 1) < 1e-5f &&
                   out[0].normal.x < -0.999f && out[0].tangent.y > 0.999f && out[0].tangent.w == -1,
               "skin: joint rotation, normal, tangent handedness and missing joint renormalization");
        skin.bone_ids = {0, b.instance_id};
        expect(deform() && out[0].position.x == 7, "skin: losing joint zero keeps the second index stable");
        skin.compute_local_bounds(center, extents);
        expect(center.x == 9 && extents.x == 8, "skin: a null slot uses identity and keeps the next bone's index");
        skin.bone_ids = {0, 0};
        skin.set_custom_bounds({5, 0, 0}, {7, 1, 1});
        skin.compute_local_bounds(center, extents);
        expect(center.x == 5 && extents.x == 7, "skin: no palette preserves the authored bounds");
        skin.bone_ids.clear();
        expect(!deform(), "skin: no palette cannot reuse a previous draw");
    }

    {
        SerializedMesh s = five_vertices();
        s.bind_poses.assign(2, Matrix4::identity());
        s.bone_bounds = {{{0, 0, 0}, {0, 0, 0}}, {{0, 4, 0}, {0, 4, 0}}};
        Mesh mesh;
        expect(decode_serialized_mesh(s, &mesh, nullptr), "skin: decode stored bone boxes");
        Transform root, joint;
        root.local_rotation = {0, 0, 0.38268343f, 0.92387953f};
        SkinnedMeshRenderer skin;
        skin.mesh_id = mesh.instance_id;
        skin.root_bone_id = root.instance_id;
        skin.bone_ids = {joint.instance_id, joint.instance_id};
        skin.set_custom_bounds({}, {1, 1, 1});
        skin.update_when_offscreen = true;
        Vector3 c, e;
        skin.compute_world_bounds(c, e);
        expect(c.y == 2 && e.y == 2 && e.x == 0, "skin: world union avoids inflating a rotated root's local box");
        skin.update_when_offscreen = false;
        root.set_local_position({3, 0, 0});
        skin.compute_world_bounds(c, e);
        expect(c.x == 3 && c.y == 0, "skin: root motion invalidates the previous world bounds after switching off");
    }

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
