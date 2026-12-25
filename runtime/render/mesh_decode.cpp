// See mesh_decode.h.
#include "render/mesh_decode.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "gfx/device.h"
#include "render/objects.h"

namespace radical::render {

namespace {

constexpr int kMaxChannels = 14;
constexpr int kMaxStreams = 4;

bool fail(std::string* why, const std::string& what) {
    if (why) *why = what;
    return false;
}

bool known_format(uint8_t f) { return f <= uint8_t(gfx::AttribFormat::SInt32); }

}  // namespace

bool mesh_submeshes_have_local_aabb(const std::vector<SerializedMesh::SubMesh>& submeshes,
                                    const Vector3& mesh_extents) {
    if (submeshes.empty()) return false;
    bool any_nonzero = false;
    bool all_empty = true;
    for (const auto& sm : submeshes) {
        if (!std::isfinite(sm.local_center.x) || !std::isfinite(sm.local_center.y) ||
            !std::isfinite(sm.local_center.z) || !std::isfinite(sm.local_extents.x) ||
            !std::isfinite(sm.local_extents.y) || !std::isfinite(sm.local_extents.z))
            return false;
        if (sm.local_extents.x < 0.0f || sm.local_extents.y < 0.0f || sm.local_extents.z < 0.0f) return false;
        if (sm.local_extents.x > 0.0f || sm.local_extents.y > 0.0f || sm.local_extents.z > 0.0f) any_nonzero = true;
        if (sm.index_count > 0) all_empty = false;
    }
    if (any_nonzero || all_empty) return true;
    return mesh_extents.x == 0.0f && mesh_extents.y == 0.0f && mesh_extents.z == 0.0f;
}

bool mesh_stream_layout(const SerializedMesh& s, std::vector<MeshStream>& streams, std::string* why) {
    streams.assign(kMaxStreams, MeshStream{});
    for (const SerializedMesh::Channel& c : s.channels) {
        if (!c.components()) continue;
        if (c.stream >= kMaxStreams) return fail(why, "channel in stream " + std::to_string(c.stream));
        if (!known_format(c.format)) return fail(why, "unknown vertex format " + std::to_string(c.format));
        const uint32_t end = c.offset + uint32_t(gfx::attrib_format_bytes(gfx::AttribFormat(c.format))) * c.components();
        streams[c.stream].stride = std::max(streams[c.stream].stride, end);
    }
    uint64_t at = 0;
    for (MeshStream& st : streams) {
        if (!st.stride) continue;
        at = (at + 15) & ~uint64_t(15);
        st.offset = uint32_t(at);
        at += uint64_t(st.stride) * uint64_t(std::max(0, s.vertex_count));
    }
    if (at > s.vertex_data.size())
        return fail(why, "vertex data holds " + std::to_string(s.vertex_data.size()) + " bytes, the layout needs " +
                             std::to_string(at));
    return true;
}

bool decode_serialized_mesh(const SerializedMesh& s, Mesh* m, std::string* why) {
    if (!m) return fail(why, "no mesh");
    if (s.vertex_count <= 0) return fail(why, "no vertices");
    if (s.channels.empty() || s.channels.size() > size_t(kMaxChannels) || !s.channels[0].components())
        return fail(why, "no position channel");
    std::vector<MeshStream> streams;
    if (!mesh_stream_layout(s, streams, why)) return false;
    const size_t index_bytes = s.index_format == 1 ? 4 : 2;
    for (const SerializedMesh::SubMesh& sm : s.submeshes) {
        if (sm.first_byte % index_bytes || uint64_t(sm.first_byte) + uint64_t(sm.index_count) * index_bytes > s.index_buffer.size())
            return fail(why, "a submesh's indices run past the index buffer");
        // MeshTopology: Triangles 0, Quads 2, Lines 3, LineStrip 4, Points 5 (an index blob's kind is Indices + topology).
        if (sm.topology != 0 && (sm.topology < 2 || sm.topology > 5))
            return fail(why, "submesh topology " + std::to_string(sm.topology) + " isn't a MeshTopology");
    }

    // Channels, position first (it sets the vertex count), each gathered from its stream into its own array.
    std::vector<uint8_t> packed;
    for (size_t ch = 0; ch < s.channels.size(); ch++) {
        const SerializedMesh::Channel& c = s.channels[ch];
        if (!c.components()) continue;
        const gfx::AttribFormat f = gfx::AttribFormat(c.format);
        const size_t elem = gfx::attrib_format_bytes(f) * c.components();
        const MeshStream& st = streams[c.stream];
        packed.resize(elem * size_t(s.vertex_count));
        for (int v = 0; v < s.vertex_count; v++)
            std::memcpy(packed.data() + elem * size_t(v),
                        s.vertex_data.data() + st.offset + size_t(st.stride) * size_t(v) + c.offset, elem);
        m->set_channel(int(ch), f, c.components(), packed.data(), s.vertex_count);
    }
    if (m->vertex_count() != s.vertex_count) return fail(why, "the position channel wasn't taken");
    if (!s.bind_poses.empty()) m->set_bind_poses(s.bind_poses);

    // Submeshes, from the index buffer.
    m->set_submesh_count(int(std::max<size_t>(1, s.submeshes.size())));
    std::vector<uint32_t> idx;
    for (size_t i = 0; i < s.submeshes.size(); i++) {
        const SerializedMesh::SubMesh& sm = s.submeshes[i];
        idx.resize(sm.index_count);
        const uint8_t* p = s.index_buffer.data() + sm.first_byte;
        for (uint32_t k = 0; k < sm.index_count; k++) {
            if (index_bytes == 2) {
                uint16_t u;
                std::memcpy(&u, p + 2 * k, 2);
                idx[k] = u;
            } else {
                std::memcpy(&idx[k], p + 4 * k, 4);
            }
        }
        m->set_indices(int(i), sm.topology, idx.data(), int(idx.size()), false, sm.base_vertex);
    }
    if (mesh_submeshes_have_local_aabb(s.submeshes, s.extents)) {
        for (size_t i = 0; i < s.submeshes.size(); i++) {
            m->set_submesh_bounds(int(i), s.submeshes[i].local_center, s.submeshes[i].local_extents);
        }
    }
    m->center = s.center;
    m->extents = s.extents;
    m->changed();
    if (!s.bone_bounds.empty()) m->set_bone_bounds(s.bone_bounds);
    m->readable = s.readable;
    return true;
}

}  // namespace radical::render
