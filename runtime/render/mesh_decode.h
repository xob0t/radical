// Mesh assets from the data (Unity 2019+ layout, as in 6000.x): the vertex data's channels in their streams, the
// index buffer and the submeshes, put into a render::Mesh. The loader (mesh.cpp) reads the serialized fields into a
// SerializedMesh; decode_serialized_mesh does the rest, so it can be tested without game data.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "render/matrix.h"
#include "render/skinning.h"

namespace radical::render {

class Mesh;

struct SerializedMesh {
    // m_VertexData: one entry per VertexAttribute (Position, Normal, Tangent, Color, TexCoord0..7, BlendWeight,
    // BlendIndices). format is VertexAttributeFormat (gfx::AttribFormat).
    struct Channel {
        uint8_t stream = 0, offset = 0, format = 0, dimension = 0;

        // ChannelInfo packs flags in the high nibble. A zero component count means the channel is absent.
        uint8_t components() const { return dimension & 0x0f; }
    };
    int vertex_count = 0;
    std::vector<Channel> channels;
    std::vector<Matrix4> bind_poses;
    std::vector<BoneBounds> bone_bounds;
    std::vector<uint8_t> vertex_data;  // m_DataSize, or the streamed bytes (m_StreamData)
    int index_format = 0;              // 0 UInt16, 1 UInt32
    std::vector<uint8_t> index_buffer;
    struct SubMesh {
        uint32_t first_byte = 0, index_count = 0;
        int topology = 0;  // MeshTopology: 0 Triangles, 2 Quads, 3 Lines, 4 LineStrip, 5 Points
        int32_t base_vertex = 0;
        uint32_t first_vertex = 0, vertex_count = 0;
        Vector3 local_center{0, 0, 0}, local_extents{-1, -1, -1};  // localAABB (negative extents = absent)
    };
    std::vector<SubMesh> submeshes;
    Vector3 center{0, 0, 0}, extents{0, 0, 0};  // m_LocalAABB
    bool readable = true;
};

// True when every submesh carries a valid serialized localAABB (usable for culling without decoding vertex blobs).
bool mesh_submeshes_have_local_aabb(const std::vector<SerializedMesh::SubMesh>& submeshes,
                                    const Vector3& mesh_extents);

// Where each stream starts in the vertex data and its stride: streams follow each other in order, each starting
// at a multiple of 16 bytes, its stride the end of its last channel. False (with why) if the data is too short.
struct MeshStream {
    uint32_t offset = 0, stride = 0;
};
bool mesh_stream_layout(const SerializedMesh& s, std::vector<MeshStream>& streams, std::string* why);

// Fills `m` (assumed empty) from `s`: its channels, submeshes and bounds, then its readable flag. False (with why,
// and `m` left without geometry) if the data doesn't add up.
bool decode_serialized_mesh(const SerializedMesh& s, Mesh* m, std::string* why);

}  // namespace radical::render
