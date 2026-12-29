// Icalls of Mesh.
#include <cstring>
#include <vector>

#include "bindings/direct.h"
#include "bindings/marshal.h"
#include "core/log.h"
#include "render/objects.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;
using bindings::BlittableArrayWrapper;
using bindings::ManagedSpanWrapper;

namespace {

// UnityEngine.BoneWeight (sequential 32-byte layout: weight0..3, boneIndex0..3).
struct BoneWeight {
    float weight0;
    float weight1;
    float weight2;
    float weight3;
    int32_t bone_index0;
    int32_t bone_index1;
    int32_t bone_index2;
    int32_t bone_index3;
};
static_assert(sizeof(BoneWeight) == 32, "UnityEngine.BoneWeight layout");

void collect_mesh_bone_weights(const Mesh* m, std::vector<BoneWeight>& out) {
    out.clear();
    if (!m || !m->readable || m->vertex_count() <= 0 || !m->has_channel(13)) return;
    const MeshBlob* ib = m->channel(13);
    if (!ib || (ib->flags & MeshBlob::kNoCpuData) || !ib->data() || ib->dim == 0) return;

    const size_t nv = size_t(m->vertex_count());
    if (ib->count() < nv) return;

    std::vector<uint8_t> wbuf;
    const bool has_weights = m->has_channel(12) && m->get_channel(12, gfx::AttribFormat::Float32, 4, wbuf) &&
                             wbuf.size() >= nv * 4 * sizeof(float);
    const auto* wsrc = has_weights ? reinterpret_cast<const float*>(wbuf.data()) : nullptr;

    out.assign(nv, BoneWeight{});
    const int idim = std::min<int>(ib->dim, 4);
    const uint8_t* raw = ib->data();
    const size_t stride = ib->element_bytes();
    const size_t comp_bytes = gfx::attrib_format_bytes(ib->format);

    for (size_t v = 0; v < nv; ++v) {
        BoneWeight& bw = out[v];
        if (wsrc) {
            bw.weight0 = wsrc[v * 4 + 0];
            bw.weight1 = wsrc[v * 4 + 1];
            bw.weight2 = wsrc[v * 4 + 2];
            bw.weight3 = wsrc[v * 4 + 3];
        } else {
            // Single-bone rigid skinned meshes omit BlendWeight (channel 12) and store only BlendIndices (dim=1).
            bw.weight0 = 1.0f;
        }
        int32_t idx[4] = {0, 0, 0, 0};
        const uint8_t* p = raw + v * stride;
        for (int j = 0; j < idim; ++j) {
            const uint8_t* c = p + size_t(j) * comp_bytes;
            switch (ib->format) {
                case gfx::AttribFormat::UInt32: {
                    uint32_t u = 0;
                    std::memcpy(&u, c, sizeof(u));
                    idx[j] = int32_t(u);
                    break;
                }
                case gfx::AttribFormat::SInt32: {
                    int32_t s = 0;
                    std::memcpy(&s, c, sizeof(s));
                    idx[j] = s;
                    break;
                }
                case gfx::AttribFormat::UInt16: {
                    uint16_t u = 0;
                    std::memcpy(&u, c, sizeof(u));
                    idx[j] = int32_t(u);
                    break;
                }
                case gfx::AttribFormat::SInt16: {
                    int16_t s = 0;
                    std::memcpy(&s, c, sizeof(s));
                    idx[j] = int32_t(s);
                    break;
                }
                case gfx::AttribFormat::UInt8:
                    idx[j] = int32_t(*c);
                    break;
                case gfx::AttribFormat::SInt8:
                    idx[j] = int32_t(static_cast<int8_t>(*c));
                    break;
                default: {
                    float f[4] = {};
                    ib->read_floats(int(v), f);
                    idx[j] = int32_t(f[j]);
                    break;
                }
            }
        }
        bw.bone_index0 = idx[0];
        bw.bone_index1 = idx[1];
        bw.bone_index2 = idx[2];
        bw.bone_index3 = idx[3];
    }
}

void write_mesh_bone_weights(Mesh* m, const BoneWeight* src, size_t count) {
    if (!m) return;
    if (!m->readable) {
        RWARN("mesh", "'%s': boneWeights not set: the mesh isn't readable", m->name.c_str());
        return;
    }
    if (!src || count == 0) {
        m->set_channel(12, gfx::AttribFormat::Float32, 4, nullptr, 0, false);
        m->set_channel(13, gfx::AttribFormat::UInt32, 4, nullptr, 0, false);
        return;
    }
    std::vector<float> weights(count * 4);
    std::vector<uint32_t> indices(count * 4);
    for (size_t i = 0; i < count; ++i) {
        const BoneWeight& bw = src[i];
        weights[i * 4 + 0] = bw.weight0;
        weights[i * 4 + 1] = bw.weight1;
        weights[i * 4 + 2] = bw.weight2;
        weights[i * 4 + 3] = bw.weight3;
        indices[i * 4 + 0] = bw.bone_index0 > 0 ? uint32_t(bw.bone_index0) : 0u;
        indices[i * 4 + 1] = bw.bone_index1 > 0 ? uint32_t(bw.bone_index1) : 0u;
        indices[i * 4 + 2] = bw.bone_index2 > 0 ? uint32_t(bw.bone_index2) : 0u;
        indices[i * 4 + 3] = bw.bone_index3 > 0 ? uint32_t(bw.bone_index3) : 0u;
    }
    m->set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(weights.data()), int(count), false);
    m->set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(indices.data()), int(count), false);
}

void write_mesh_bindposes(Mesh* m, const Matrix4* src, size_t count) {
    if (!m) return;
    if (!m->readable) {
        RWARN("mesh", "'%s': bindposes not set: the mesh isn't readable", m->name.c_str());
        return;
    }
    if (!src || count == 0) {
        m->set_bind_poses({});
        return;
    }
    std::vector<Matrix4> poses(src, src + count);
    m->set_bind_poses(poses);
}

void collect_mesh_indices(const Mesh* m, int32_t submesh, bool apply_base_vertex, bool triangles_only,
                          std::vector<int32_t>& out) {
    out.clear();
    if (!m || !m->readable) return;
    const int nsub = m->submesh_count();
    if (nsub <= 0 || submesh < -1 || submesh >= nsub) return;
    const int first = (submesh == -1) ? 0 : submesh;
    const int last = (submesh == -1) ? nsub : (submesh + 1);
    std::vector<uint32_t> tmp;
    for (int s = first; s < last; s++) {
        if (!m->get_indices(s, apply_base_vertex, tmp) || tmp.empty()) continue;
        if (!triangles_only) {
            out.reserve(out.size() + tmp.size());
            for (uint32_t idx : tmp) out.push_back(int32_t(idx));
            continue;
        }
        const int topo = m->topology(s);
        if (topo == 0) {  // MeshTopology.Triangles
            out.reserve(out.size() + tmp.size());
            for (uint32_t idx : tmp) out.push_back(int32_t(idx));
        } else if (topo == 2) {  // MeshTopology.Quads -> 2 triangles per quad
            const size_t quads = tmp.size() / 4;
            out.reserve(out.size() + quads * 6);
            for (size_t q = 0; q < quads; q++) {
                const int32_t i0 = int32_t(tmp[q * 4 + 0]);
                const int32_t i1 = int32_t(tmp[q * 4 + 1]);
                const int32_t i2 = int32_t(tmp[q * 4 + 2]);
                const int32_t i3 = int32_t(tmp[q * 4 + 3]);
                out.push_back(i0);
                out.push_back(i1);
                out.push_back(i2);
                out.push_back(i0);
                out.push_back(i2);
                out.push_back(i3);
            }
        }
    }
}

// UnityEngine.Rendering.VertexAttributeDescriptor (16-byte layout).
struct VertexAttributeDescriptor {
    int32_t attribute;
    int32_t format;
    int32_t dimension;
    int32_t stream;
};
static_assert(sizeof(VertexAttributeDescriptor) == 16, "UnityEngine.Rendering.VertexAttributeDescriptor layout");

// UnityEngine.Rendering.SubMeshDescriptor (48-byte layout).
struct SubMeshDescriptor {
    bindings::Bounds bounds;
    int32_t topology;
    int32_t index_start;
    int32_t index_count;
    int32_t base_vertex;
    int32_t first_vertex;
    int32_t vertex_count;
};
static_assert(sizeof(SubMeshDescriptor) == 48, "UnityEngine.Rendering.SubMeshDescriptor layout");

Mesh::SubMeshDesc to_native_submesh_desc(const SubMeshDescriptor& d) {
    Mesh::SubMeshDesc out{};
    out.bounds_center = d.bounds.center;
    out.bounds_extents = d.bounds.extents;
    out.topology = d.topology;
    out.index_start = d.index_start;
    out.index_count = d.index_count;
    out.base_vertex = d.base_vertex;
    out.first_vertex = d.first_vertex;
    out.vertex_count = d.vertex_count;
    return out;
}

SubMeshDescriptor from_native_submesh_desc(const Mesh::SubMeshDesc& d) {
    SubMeshDescriptor out{};
    out.bounds = {d.bounds_center, d.bounds_extents};
    out.topology = d.topology;
    out.index_start = d.index_start;
    out.index_count = d.index_count;
    out.base_vertex = d.base_vertex;
    out.first_vertex = d.first_vertex;
    out.vertex_count = d.vertex_count;
    return out;
}

void set_vertex_buffer_params_common(Mesh* m, int32_t vertex_count, const VertexAttributeDescriptor* descs,
                                     int32_t count) {
    if (!m) return;
    if (!descs || count <= 0) {
        m->set_vertex_buffer_params(vertex_count, nullptr, 0);
        return;
    }
    Mesh::VertexAttributeDesc stack_buf[Mesh::kChannels];
    std::vector<Mesh::VertexAttributeDesc> heap_buf;
    const size_t n = size_t(count);
    Mesh::VertexAttributeDesc* dst = n <= Mesh::kChannels ? stack_buf : (heap_buf.resize(n), heap_buf.data());
    for (size_t i = 0; i < n; ++i) {
        dst[i] = {descs[i].attribute, descs[i].format, descs[i].dimension, descs[i].stream};
    }
    m->set_vertex_buffer_params(vertex_count, dst, n);
}

void collect_vertex_attributes(const Mesh* m, std::vector<VertexAttributeDescriptor>& out) {
    out.clear();
    if (!m) return;
    for (int ch = 0; ch < Mesh::kChannels; ++ch) {
        if (!m->has_channel(ch)) continue;
        const MeshBlob* b = m->channel(ch);
        out.push_back({ch, b ? int32_t(b->format) : 0, b ? int32_t(b->dim) : 0, m->vertex_attribute_stream(ch)});
    }
}

uint32_t count_mesh_triangles(const Mesh* m, int32_t submesh) {
    if (!m || !m->readable) return 0u;
    const int nsub = m->submesh_count();
    if (nsub <= 0 || submesh < -1 || submesh >= nsub) return 0u;
    const int first = (submesh == -1) ? 0 : submesh;
    const int last = (submesh == -1) ? nsub : (submesh + 1);
    uint32_t tris = 0u;
    for (int s = first; s < last; ++s) {
        const MeshBlob* ib = m->indices(s);
        if (!ib) continue;
        const int topo = m->topology(s);
        if (topo == 0) tris += ib->count() / 3u;
        else if (topo == 2) tris += (ib->count() / 4u) * 2u;
    }
    return tris;
}

Il2CppArray* int32_managed_array(const std::vector<int32_t>& items) {
    static Il2CppClass* i32_cls = managed::find_class("System", "Int32");
    if (!i32_cls) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(i32_cls, items.size());
    if (arr && !items.empty()) std::memcpy(managed::array_data(arr), items.data(), items.size() * sizeof(int32_t));
    return arr;
}

}  // namespace

RADICAL_ICALL("UnityEngine.Mesh::Internal_Create(UnityEngine.Mesh)", void, mesh_create, (Il2CppObject* self)) {
    auto* m = new Mesh();
    managed::bind_wrapper(m, self);
}

RADICAL_ICALL("UnityEngine.Mesh::get_canAccess_Injected(System.IntPtr)", bool, mesh_can_access, (intptr_t self)) {
    auto* m = object_cast<Mesh>(self);
    return m && m->readable;
}

RADICAL_ICALL("UnityEngine.Mesh::MarkDynamicImpl_Injected(System.IntPtr)", void, mesh_mark_dynamic, (intptr_t self)) {
    if (auto* m = object_cast<Mesh>(self)) m->dynamic = true;
}

RADICAL_ICALL("UnityEngine.Mesh::PrintErrorCantAccessChannel_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute)", void,
              mesh_print_error_channel, (intptr_t self, int32_t ch)) {
    auto* m = object_cast<Mesh>(self);
    RWARN("mesh", "Not allowed to access vertex channel %d on mesh '%s' (isReadable is false)", ch, m ? m->name.c_str() : "?");
}

RADICAL_ICALL("UnityEngine.Mesh::RecalculateNormalsImpl_Injected(System.IntPtr,UnityEngine.Rendering.MeshUpdateFlags)", void,
              mesh_recalculate_normals, (intptr_t self, int32_t flags)) {
    if (auto* m = object_cast<Mesh>(self)) m->recalculate_normals();
}

RADICAL_ICALL("UnityEngine.Mesh::SetArrayForChannelImpl_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
              void, mesh_set_array_for_channel,
              (intptr_t self, int32_t channel, int32_t format, int32_t dim, Il2CppArray* values, int32_t array_size,
               int32_t start, int32_t count, int32_t flags)) {
    auto* m = object_cast<Mesh>(self);
    if (!m) return;
    const uint8_t* data = nullptr;
    if (values && count > 0) {
        size_t elem = gfx::attrib_format_bytes(gfx::AttribFormat(format)) * size_t(dim);
        data = static_cast<const uint8_t*>(managed::array_data(values)) + size_t(start) * elem;
    }
    // Unity recalculates the bounds when the positions change, unless told not to
    // (MeshUpdateFlags.DontRecalculateBounds).
    m->set_channel(channel, gfx::AttribFormat(format), dim, data, values ? count : 0, !(flags & 8));
}

RADICAL_ICALL("UnityEngine.Mesh::SetIndicesImpl_Injected(System.IntPtr,System.Int32,UnityEngine.MeshTopology,UnityEngine.Rendering.IndexFormat,System.Array,System.Int32,System.Int32,System.Boolean,System.Int32)",
              void, mesh_set_indices,
              (intptr_t self, int32_t submesh, int32_t topology, int32_t index_format, Il2CppArray* indices, int32_t start,
               int32_t count, bool calc_bounds, int32_t base_vertex)) {
    auto* m = object_cast<Mesh>(self);
    if (!m) return;
    const size_t n = size_t(count > 0 ? count : 0);
    if (!indices || n == 0) {
        m->set_indices(submesh, topology, nullptr, 0, calc_bounds, base_vertex);
        return;
    }
    const uint8_t* p = static_cast<const uint8_t*>(managed::array_data(indices));
    if (index_format == 1) {
        // UInt32 indices are already contiguous uint32_t elements in the managed array.
        const auto* src = reinterpret_cast<const uint32_t*>(p + size_t(start) * 4);
        m->set_indices(submesh, topology, src, int(n), calc_bounds, base_vertex);
        return;
    }
    uint32_t stack_idx[256];
    std::vector<uint32_t> heap_idx;
    uint32_t* dst = n <= 256 ? stack_idx : (heap_idx.resize(n), heap_idx.data());
    for (size_t i = 0; i < n; i++) {
        uint16_t v;
        std::memcpy(&v, p + (size_t(start) + i) * 2, 2);
        dst[i] = v;
    }
    m->set_indices(submesh, topology, dst, int(n), calc_bounds, base_vertex);
}

// Unity 6000.3 added a trailing `int lod` parameter to SetIndicesImpl_Injected.
RADICAL_ICALL("UnityEngine.Mesh::SetIndicesImpl_Injected(System.IntPtr,System.Int32,UnityEngine.MeshTopology,UnityEngine.Rendering.IndexFormat,System.Array,System.Int32,System.Int32,System.Boolean,System.Int32,System.Int32)",
              void, mesh_set_indices_6000_3,
              (intptr_t self, int32_t submesh, int32_t topology, int32_t index_format, Il2CppArray* indices, int32_t start,
               int32_t count, bool calc_bounds, int32_t base_vertex, int32_t lod)) {
    mesh_set_indices(self, submesh, topology, index_format, indices, start, count, calc_bounds, base_vertex);
}

RADICAL_ICALL("UnityEngine.Mesh::ClearImpl_Injected(System.IntPtr,System.Boolean)", void, mesh_clear,
              (intptr_t self, bool keep_layout)) {
    if (auto* m = object_cast<Mesh>(self)) m->clear(keep_layout);
}

RADICAL_ICALL("UnityEngine.Mesh::RecalculateBoundsImpl_Injected(System.IntPtr,UnityEngine.Rendering.MeshUpdateFlags)", void,
              mesh_recalculate_bounds, (intptr_t self, int32_t flags)) {
    if (auto* m = object_cast<Mesh>(self)) m->recalculate_bounds();
}

RADICAL_ICALL("UnityEngine.Mesh::UploadMeshDataImpl_Injected(System.IntPtr,System.Boolean)", void, mesh_upload_mesh_data,
              (intptr_t self, bool mark_no_longer_readable)) {
    if (auto* m = object_cast<Mesh>(self)) m->upload_mesh_data(mark_no_longer_readable);
}

RADICAL_ICALL("UnityEngine.Mesh::MarkModified_Injected(System.IntPtr)", void, mesh_mark_modified, (intptr_t self)) {
    if (auto* m = object_cast<Mesh>(self)) m->changed();
}

RADICAL_ICALL("UnityEngine.Mesh::get_isReadable_Injected(System.IntPtr)", bool, mesh_get_is_readable, (intptr_t self)) {
    auto* m = object_cast<Mesh>(self);
    return m && m->readable;
}

RADICAL_ICALL("UnityEngine.Mesh::get_vertexCount_Injected(System.IntPtr)", int32_t, mesh_get_vertex_count, (intptr_t self)) {
    auto* m = object_cast<Mesh>(self);
    return m ? m->vertex_count() : 0;
}

RADICAL_ICALL("UnityEngine.Mesh::get_subMeshCount_Injected(System.IntPtr)", int32_t, mesh_get_submesh_count, (intptr_t self)) {
    auto* m = object_cast<Mesh>(self);
    return m ? m->submesh_count() : 0;
}

RADICAL_ICALL("UnityEngine.Mesh::set_subMeshCount_Injected(System.IntPtr,System.Int32)", void, mesh_set_submesh_count,
              (intptr_t self, int32_t n)) {
    if (auto* m = object_cast<Mesh>(self)) m->set_submesh_count(n);
}

RADICAL_ICALL("UnityEngine.Mesh::get_bounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void, mesh_get_bounds,
              (intptr_t self, bindings::Bounds* ret)) {
    auto* m = object_cast<Mesh>(self);
    if (ret) *ret = m ? bindings::Bounds{m->center, m->extents} : bindings::Bounds{{0, 0, 0}, {0, 0, 0}};
}

RADICAL_ICALL("UnityEngine.Mesh::set_bounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void, mesh_set_bounds,
              (intptr_t self, const bindings::Bounds* b)) {
    if (auto* m = object_cast<Mesh>(self); m && b) {
        m->center = b->center;
        m->extents = b->extents;
        m->changed();
    }
}

RADICAL_ICALL("UnityEngine.Mesh::HasVertexAttribute_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute)", bool,
              mesh_has_vertex_attribute, (intptr_t self, int32_t ch)) {
    auto* m = object_cast<Mesh>(self);
    return m && m->has_channel(ch);
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttributeDimension_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute)",
              int32_t, mesh_get_attr_dim, (intptr_t self, int32_t ch)) {
    auto* m = object_cast<Mesh>(self);
    const MeshBlob* b = m ? m->channel(ch) : nullptr;
    return b ? int32_t(b->dim) : 0;
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttributeFormat_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute)",
              int32_t, mesh_get_attr_format, (intptr_t self, int32_t ch)) {
    auto* m = object_cast<Mesh>(self);
    const MeshBlob* b = m ? m->channel(ch) : nullptr;
    return b ? int32_t(b->format) : 0;
}

RADICAL_ICALL("UnityEngine.Mesh::GetIndexStartImpl_Injected(System.IntPtr,System.Int32,System.Int32)", uint32_t,
              mesh_get_index_start, (intptr_t self, int32_t submesh, int32_t lod)) {
    (void)lod;
    auto* m = object_cast<Mesh>(self);
    if (!m || submesh < 0 || submesh >= m->submesh_count()) return 0u;
    uint32_t start = 0;
    for (int32_t s = 0; s < submesh; ++s) {
        if (const MeshBlob* ib = m->indices(s)) start += ib->count();
    }
    return start;
}

RADICAL_ICALL("UnityEngine.Mesh::GetIndexStartImpl_Injected(System.IntPtr,System.Int32)", uint32_t,
              mesh_get_index_start_6000_0, (intptr_t self, int32_t submesh)) {
    return mesh_get_index_start(self, submesh, 0);
}

RADICAL_ICALL("UnityEngine.Mesh::GetIndexCountImpl_Injected(System.IntPtr,System.Int32,System.Int32)", uint32_t,
              mesh_get_index_count, (intptr_t self, int32_t submesh, int32_t lod)) {
    (void)lod;
    auto* m = object_cast<Mesh>(self);
    const MeshBlob* ib = m ? m->indices(submesh) : nullptr;
    return ib ? ib->count() : 0u;
}

RADICAL_ICALL("UnityEngine.Mesh::GetIndexCountImpl_Injected(System.IntPtr,System.Int32)", uint32_t,
              mesh_get_index_count_6000_0, (intptr_t self, int32_t submesh)) {
    return mesh_get_index_count(self, submesh, 0);
}

RADICAL_ICALL("UnityEngine.Mesh::GetBaseVertexImpl_Injected(System.IntPtr,System.Int32)", uint32_t,
              mesh_get_base_vertex, (intptr_t self, int32_t submesh)) {
    auto* m = object_cast<Mesh>(self);
    return (m && submesh >= 0 && submesh < m->submesh_count()) ? uint32_t(m->base_vertex(submesh)) : 0u;
}

RADICAL_ICALL("UnityEngine.Mesh::GetTopologyImpl_Injected(System.IntPtr,System.Int32)", int32_t, mesh_get_topology,
              (intptr_t self, int32_t submesh)) {
    auto* m = object_cast<Mesh>(self);
    return m ? m->topology(submesh) : 0;
}

RADICAL_ICALL("UnityEngine.Mesh::GetLodCount_Injected(System.IntPtr)", int32_t, mesh_get_lod_count, (intptr_t self)) {
    auto* m = object_cast<Mesh>(self);
    return m ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.Mesh::GetIndicesImpl_Injected(System.IntPtr,System.Int32,System.Boolean,System.Int32,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, mesh_get_indices_6000_3,
              (intptr_t self, int32_t submesh, bool apply_base_vertex, int32_t /*lod*/, BlittableArrayWrapper* ret)) {
    std::vector<int32_t> out;
    collect_mesh_indices(object_cast<Mesh>(self), submesh, apply_base_vertex, false, out);
    bindings::fill_blittable_array(ret, out);
}

RADICAL_ICALL("UnityEngine.Mesh::GetIndicesImpl_Injected(System.IntPtr,System.Int32,System.Boolean,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, mesh_get_indices_6000_0,
              (intptr_t self, int32_t submesh, bool apply_base_vertex, BlittableArrayWrapper* ret)) {
    mesh_get_indices_6000_3(self, submesh, apply_base_vertex, 0, ret);
}

RADICAL_ICALL("UnityEngine.Mesh::GetTrianglesImpl_Injected(System.IntPtr,System.Int32,System.Boolean,System.Int32,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, mesh_get_triangles_6000_3,
              (intptr_t self, int32_t submesh, bool apply_base_vertex, int32_t /*lod*/, BlittableArrayWrapper* ret)) {
    std::vector<int32_t> out;
    collect_mesh_indices(object_cast<Mesh>(self), submesh, apply_base_vertex, true, out);
    bindings::fill_blittable_array(ret, out);
}

RADICAL_ICALL("UnityEngine.Mesh::GetTrianglesImpl_Injected(System.IntPtr,System.Int32,System.Boolean,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, mesh_get_triangles_6000_0,
              (intptr_t self, int32_t submesh, bool apply_base_vertex, BlittableArrayWrapper* ret)) {
    mesh_get_triangles_6000_3(self, submesh, apply_base_vertex, 0, ret);
}

RADICAL_ICALL("UnityEngine.Mesh::GetArrayFromChannelImpl_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array)",
              void, mesh_get_array_from_channel,
              (intptr_t self, int32_t ch, int32_t fmt, int32_t dim, Il2CppArray* out_arr)) {
    auto* m = object_cast<Mesh>(self);
    if (!m || !out_arr) return;
    std::vector<uint8_t> buf;
    if (!m->get_channel(ch, gfx::AttribFormat(fmt), dim, buf) || buf.empty()) return;
    size_t elem = gfx::attrib_format_bytes(gfx::AttribFormat(fmt)) * size_t(dim);
    size_t max_bytes = size_t(il2cpp::il2cpp_array_length(out_arr)) * elem;
    std::memcpy(managed::array_data(out_arr), buf.data(), std::min(buf.size(), max_bytes));
}

RADICAL_ICALL("UnityEngine.Mesh::GetAllocArrayFromChannelImpl_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32)",
              Il2CppArray*, mesh_get_alloc_array_from_channel,
              (intptr_t self, int32_t ch, int32_t fmt, int32_t dim)) {
    auto* m = object_cast<Mesh>(self);
    Il2CppClass* elem_cls = nullptr;
    if (fmt == int32_t(gfx::AttribFormat::UNorm8) && dim == 4) elem_cls = managed::find_class("UnityEngine", "Color32");
    else if (fmt == int32_t(gfx::AttribFormat::Float32) && dim == 4) elem_cls = (ch == 3) ? managed::find_class("UnityEngine", "Color") : managed::find_class("UnityEngine", "Vector4");
    else if (fmt == int32_t(gfx::AttribFormat::Float32) && dim == 3) elem_cls = managed::find_class("UnityEngine", "Vector3");
    else if (fmt == int32_t(gfx::AttribFormat::Float32) && dim == 2) elem_cls = managed::find_class("UnityEngine", "Vector2");
    if (!elem_cls) return nullptr;
    std::vector<uint8_t> buf;
    if (!m || !m->get_channel(ch, gfx::AttribFormat(fmt), dim, buf) || buf.empty())
        return il2cpp::il2cpp_array_new(elem_cls, 0);
    size_t elem = gfx::attrib_format_bytes(gfx::AttribFormat(fmt)) * size_t(dim);
    size_t count = elem > 0 ? buf.size() / elem : 0;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem_cls, count);
    if (count > 0) std::memcpy(managed::array_data(arr), buf.data(), count * elem);
    return arr;
}

RADICAL_ICALL("UnityEngine.Mesh::HasBoneWeights_Injected(System.IntPtr)", bool, mesh_has_bone_weights,
              (intptr_t self)) {
    auto* m = object_cast<Mesh>(self);
    return m && m->readable && m->vertex_count() > 0 && m->has_channel(13);
}

RADICAL_ICALL("UnityEngine.Mesh::GetBoneWeightsImpl_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, mesh_get_bone_weights_6000, (intptr_t self, BlittableArrayWrapper* ret)) {
    std::vector<BoneWeight> out;
    collect_mesh_bone_weights(object_cast<Mesh>(self), out);
    bindings::fill_blittable_array(ret, out);
}

RADICAL_ICALL("UnityEngine.Mesh::SetBoneWeightsImpl_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, mesh_set_bone_weights_6000, (intptr_t self, const ManagedSpanWrapper* span)) {
    const auto* src = (span && span->begin && span->length > 0) ? static_cast<const BoneWeight*>(span->begin) : nullptr;
    const size_t count = (span && span->length > 0) ? size_t(span->length) : 0;
    write_mesh_bone_weights(object_cast<Mesh>(self), src, count);
}

RADICAL_ICALL("UnityEngine.Mesh::GetBoneWeightsNonAllocImpl_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, mesh_get_bone_weights_nonalloc_6000, (intptr_t self, ManagedSpanWrapper* span)) {
    std::vector<BoneWeight> out;
    collect_mesh_bone_weights(object_cast<Mesh>(self), out);
    bindings::fill_span(span, out);
}

RADICAL_ICALL("UnityEngine.Mesh::GetBindposeCount_Injected(System.IntPtr)", int32_t, mesh_get_bindpose_count,
              (intptr_t self)) {
    auto* m = object_cast<Mesh>(self);
    return m ? int32_t(m->bind_poses().size()) : 0;
}

RADICAL_ICALL("UnityEngine.Mesh::get_bindposes_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, mesh_get_bindposes_6000, (intptr_t self, BlittableArrayWrapper* ret)) {
    auto* m = object_cast<Mesh>(self);
    if (!m) {
        bindings::fill_blittable_array(ret, nullptr, 0, sizeof(Matrix4));
        return;
    }
    bindings::fill_blittable_array(ret, m->bind_poses());
}

RADICAL_ICALL("UnityEngine.Mesh::set_bindposes_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, mesh_set_bindposes_6000, (intptr_t self, const ManagedSpanWrapper* span)) {
    const auto* src = (span && span->begin && span->length > 0) ? static_cast<const Matrix4*>(span->begin) : nullptr;
    const size_t count = (span && span->length > 0) ? size_t(span->length) : 0;
    write_mesh_bindposes(object_cast<Mesh>(self), src, count);
}

RADICAL_ICALL("UnityEngine.Mesh::GetBindposesNonAllocImpl_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, mesh_get_bindposes_nonalloc_6000, (intptr_t self, ManagedSpanWrapper* span)) {
    auto* m = object_cast<Mesh>(self);
    if (!m) return;
    bindings::fill_span(span, m->bind_poses());
}

inline bool checked_mul_size(size_t a, size_t b, size_t& out) { return !__builtin_mul_overflow(a, b, &out); }

// --- Unity 6 low-level vertex/index buffer and submesh descriptor API ----------------------------

RADICAL_ICALL(
    "UnityEngine.Mesh::SetVertexBufferParamsFromArray_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
    void, mesh_set_vertex_buffer_params_from_array,
    (intptr_t self, int32_t vertex_count, const ManagedSpanWrapper* attributes)) {
    const auto* descs =
        (attributes && attributes->begin && attributes->length > 0)
            ? static_cast<const VertexAttributeDescriptor*>(attributes->begin)
            : nullptr;
    const int32_t count = descs ? attributes->length : 0;
    set_vertex_buffer_params_common(object_cast<Mesh>(self), vertex_count, descs, count);
}

RADICAL_ICALL("UnityEngine.Mesh::SetVertexBufferParamsFromPtr_Injected(System.IntPtr,System.Int32,System.IntPtr,System.Int32)",
              void, mesh_set_vertex_buffer_params_from_ptr,
              (intptr_t self, int32_t vertex_count, intptr_t attributes_ptr, int32_t attributes_count)) {
    const auto* descs =
        (attributes_ptr && attributes_count > 0)
            ? reinterpret_cast<const VertexAttributeDescriptor*>(attributes_ptr)
            : nullptr;
    set_vertex_buffer_params_common(object_cast<Mesh>(self), vertex_count, descs, attributes_count);
}

RADICAL_ICALL(
    "UnityEngine.Mesh::InternalSetVertexBufferDataFromArray_Injected(System.IntPtr,System.Int32,System.Array,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
    void, mesh_set_vertex_buffer_data_from_array,
    (intptr_t self, int32_t stream, Il2CppArray* data, int32_t data_start, int32_t mesh_buffer_start, int32_t count,
     int32_t elem_size, int32_t flags)) {
    auto* m = object_cast<Mesh>(self);
    if (!m || !data || data_start < 0 || mesh_buffer_start < 0 || count <= 0 || elem_size <= 0) return;
    const uint32_t arr_len = il2cpp::il2cpp_array_length(data);
    if (uint64_t(data_start) + uint64_t(count) > uint64_t(arr_len)) return;
    size_t src_off = 0, dst_off = 0, byte_count = 0;
    if (!checked_mul_size(size_t(data_start), size_t(elem_size), src_off) ||
        !checked_mul_size(size_t(mesh_buffer_start), size_t(elem_size), dst_off) ||
        !checked_mul_size(size_t(count), size_t(elem_size), byte_count))
        return;
    const auto* base = static_cast<const uint8_t*>(managed::array_data(data));
    if (!base) return;
    m->set_vertex_buffer_data(stream, base + src_off, dst_off, byte_count, flags);
}

RADICAL_ICALL(
    "UnityEngine.Mesh::InternalSetVertexBufferData_Injected(System.IntPtr,System.Int32,System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
    void, mesh_set_vertex_buffer_data_from_ptr,
    (intptr_t self, int32_t stream, intptr_t data_ptr, int32_t data_start, int32_t mesh_buffer_start, int32_t count,
     int32_t elem_size, int32_t flags)) {
    auto* m = object_cast<Mesh>(self);
    if (!m || !data_ptr || data_start < 0 || mesh_buffer_start < 0 || count <= 0 || elem_size <= 0) return;
    size_t src_off = 0, dst_off = 0, byte_count = 0;
    if (!checked_mul_size(size_t(data_start), size_t(elem_size), src_off) ||
        !checked_mul_size(size_t(mesh_buffer_start), size_t(elem_size), dst_off) ||
        !checked_mul_size(size_t(count), size_t(elem_size), byte_count))
        return;
    const auto* base = reinterpret_cast<const uint8_t*>(data_ptr);
    m->set_vertex_buffer_data(stream, base + src_off, dst_off, byte_count, flags);
}

RADICAL_ICALL("UnityEngine.Mesh::SetIndexBufferParams_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.IndexFormat)",
              void, mesh_set_index_buffer_params, (intptr_t self, int32_t index_count, int32_t index_format)) {
    if (auto* m = object_cast<Mesh>(self)) m->set_index_buffer_params(index_count, index_format);
}

RADICAL_ICALL(
    "UnityEngine.Mesh::InternalSetIndexBufferDataFromArray_Injected(System.IntPtr,System.Array,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
    void, mesh_set_index_buffer_data_from_array,
    (intptr_t self, Il2CppArray* data, int32_t data_start, int32_t mesh_buffer_start, int32_t count, int32_t elem_size,
     int32_t flags)) {
    auto* m = object_cast<Mesh>(self);
    if (!m || !data || data_start < 0 || mesh_buffer_start < 0 || count <= 0 || elem_size <= 0) return;
    const uint32_t arr_len = il2cpp::il2cpp_array_length(data);
    if (uint64_t(data_start) + uint64_t(count) > uint64_t(arr_len)) return;
    size_t src_off = 0, dst_off = 0, byte_count = 0;
    if (!checked_mul_size(size_t(data_start), size_t(elem_size), src_off) ||
        !checked_mul_size(size_t(mesh_buffer_start), size_t(elem_size), dst_off) ||
        !checked_mul_size(size_t(count), size_t(elem_size), byte_count))
        return;
    const auto* base = static_cast<const uint8_t*>(managed::array_data(data));
    if (!base) return;
    m->set_index_buffer_data(base + src_off, dst_off, byte_count, flags);
}

RADICAL_ICALL(
    "UnityEngine.Mesh::InternalSetIndexBufferData_Injected(System.IntPtr,System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
    void, mesh_set_index_buffer_data_from_ptr,
    (intptr_t self, intptr_t data_ptr, int32_t data_start, int32_t mesh_buffer_start, int32_t count, int32_t elem_size,
     int32_t flags)) {
    auto* m = object_cast<Mesh>(self);
    if (!m || !data_ptr || data_start < 0 || mesh_buffer_start < 0 || count <= 0 || elem_size <= 0) return;
    size_t src_off = 0, dst_off = 0, byte_count = 0;
    if (!checked_mul_size(size_t(data_start), size_t(elem_size), src_off) ||
        !checked_mul_size(size_t(mesh_buffer_start), size_t(elem_size), dst_off) ||
        !checked_mul_size(size_t(count), size_t(elem_size), byte_count))
        return;
    const auto* base = reinterpret_cast<const uint8_t*>(data_ptr);
    m->set_index_buffer_data(base + src_off, dst_off, byte_count, flags);
}

RADICAL_ICALL(
    "UnityEngine.Mesh::SetSubMesh_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.SubMeshDescriptor&,UnityEngine.Rendering.MeshUpdateFlags)",
    void, mesh_set_submesh, (intptr_t self, int32_t index, const SubMeshDescriptor* desc, int32_t flags)) {
    auto* m = object_cast<Mesh>(self);
    if (!m || !desc) return;
    m->set_submesh(index, to_native_submesh_desc(*desc), flags);
}

RADICAL_ICALL("UnityEngine.Mesh::GetSubMesh_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.SubMeshDescriptor&)",
              void, mesh_get_submesh, (intptr_t self, int32_t index, SubMeshDescriptor* ret)) {
    if (!ret) return;
    auto* m = object_cast<Mesh>(self);
    *ret = m ? from_native_submesh_desc(m->get_submesh(index)) : SubMeshDescriptor{};
}

RADICAL_ICALL(
    "UnityEngine.Mesh::SetAllSubMeshesAtOnceFromArray_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
    void, mesh_set_all_submeshes_from_array,
    (intptr_t self, const ManagedSpanWrapper* descs, int32_t start, int32_t count, int32_t flags)) {
    auto* m = object_cast<Mesh>(self);
    if (!m || !descs || start < 0 || count < 0 || descs->length < 0 || count > 0xffff ||
        start > descs->length || count > descs->length - start)
        return;
    if (count > 0 && !descs->begin) return;
    m->set_submesh_count(count);
    const auto* src = static_cast<const SubMeshDescriptor*>(descs->begin);
    for (int32_t i = 0; i < count; ++i) m->set_submesh(i, to_native_submesh_desc(src[size_t(start) + size_t(i)]), flags);
}

RADICAL_ICALL(
    "UnityEngine.Mesh::SetAllSubMeshesAtOnceFromNativeArray_Injected(System.IntPtr,System.IntPtr,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
    void, mesh_set_all_submeshes_from_ptr,
    (intptr_t self, intptr_t descs_ptr, int32_t start, int32_t count, int32_t flags)) {
    auto* m = object_cast<Mesh>(self);
    if (!m || start < 0 || count < 0 || count > 0xffff || start > INT32_MAX - count) return;
    if (count > 0 && !descs_ptr) return;
    m->set_submesh_count(count);
    const auto* src = reinterpret_cast<const SubMeshDescriptor*>(descs_ptr);
    for (int32_t i = 0; i < count; ++i) m->set_submesh(i, to_native_submesh_desc(src[size_t(start) + size_t(i)]), flags);
}

RADICAL_ICALL(
    "UnityEngine.Mesh::SetNativeArrayForChannelImpl_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.IntPtr,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
    void, mesh_set_native_array_for_channel,
    (intptr_t self, int32_t channel, int32_t format, int32_t dim, intptr_t values, int32_t array_size, int32_t start,
     int32_t count, int32_t flags)) {
    auto* m = object_cast<Mesh>(self);
    if (!m || start < 0 || count < 0 || dim < 0) return;
    if (array_size >= 0 && (start > array_size || count > array_size - start)) return;
    const uint8_t* data = nullptr;
    if (values && count > 0) {
        const size_t fmt_bytes = gfx::attrib_format_bytes(gfx::AttribFormat(format));
        size_t elem = 0, byte_off = 0;
        if (fmt_bytes == 0 || dim == 0 || !checked_mul_size(fmt_bytes, size_t(dim), elem) ||
            !checked_mul_size(size_t(start), elem, byte_off))
            return;
        data = reinterpret_cast<const uint8_t*>(values) + byte_off;
    }
    m->set_channel(channel, gfx::AttribFormat(format), dim, data, values ? count : 0, !(flags & 8));
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexBufferStride_Injected(System.IntPtr,System.Int32)", int32_t,
              mesh_get_vertex_buffer_stride, (intptr_t self, int32_t stream)) {
    auto* m = object_cast<Mesh>(self);
    return m ? m->vertex_buffer_stride(stream) : 0;
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttributeCountImpl_Injected(System.IntPtr)", int32_t,
              mesh_get_vertex_attribute_count, (intptr_t self)) {
    auto* m = object_cast<Mesh>(self);
    if (!m) return 0;
    int32_t count = 0;
    for (int ch = 0; ch < Mesh::kChannels; ++ch)
        if (m->has_channel(ch)) ++count;
    return count;
}

RADICAL_ICALL(
    "UnityEngine.Mesh::GetVertexAttribute_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.VertexAttributeDescriptor&)",
    void, mesh_get_vertex_attribute, (intptr_t self, int32_t index, VertexAttributeDescriptor* ret)) {
    if (!ret) return;
    *ret = {0, 0, 0, 0};
    auto* m = object_cast<Mesh>(self);
    if (!m || index < 0) return;
    int32_t seen = 0;
    for (int ch = 0; ch < Mesh::kChannels; ++ch) {
        if (!m->has_channel(ch)) continue;
        if (seen++ == index) {
            const MeshBlob* b = m->channel(ch);
            *ret = {ch, b ? int32_t(b->format) : 0, b ? int32_t(b->dim) : 0, m->vertex_attribute_stream(ch)};
            return;
        }
    }
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttributeOffset_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute)",
              int32_t, mesh_get_vertex_attribute_offset, (intptr_t self, int32_t attr)) {
    auto* m = object_cast<Mesh>(self);
    return m ? m->vertex_attribute_offset(attr) : 0;
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttributeStream_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute)",
              int32_t, mesh_get_vertex_attribute_stream, (intptr_t self, int32_t attr)) {
    auto* m = object_cast<Mesh>(self);
    return m ? m->vertex_attribute_stream(attr) : 0;
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttributesArray_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, mesh_get_vertex_attributes_array, (intptr_t self, ManagedSpanWrapper* span)) {
    std::vector<VertexAttributeDescriptor> out;
    collect_vertex_attributes(object_cast<Mesh>(self), out);
    return bindings::fill_span(span, out);
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttributesList_Injected(System.IntPtr,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, mesh_get_vertex_attributes_list, (intptr_t self, bindings::BlittableListWrapper* list)) {
    std::vector<VertexAttributeDescriptor> out;
    collect_vertex_attributes(object_cast<Mesh>(self), out);
    return bindings::fill_blittable_list(list, out);
}

RADICAL_ICALL("UnityEngine.Mesh::OptimizeIndexBuffersImpl_Injected(System.IntPtr)", void, mesh_optimize_index_buffers,
              (intptr_t /*self*/)) {}

RADICAL_ICALL("UnityEngine.Mesh::OptimizeReorderVertexBufferImpl_Injected(System.IntPtr)", void,
              mesh_optimize_reorder_vertex_buffer, (intptr_t /*self*/)) {}

// Unity 2020 passes the managed Mesh as the receiver. Bounds still travels by reference
// through an _Injected method, but without the explicit IntPtr in the registered name.
RADICAL_DIRECT_GET("UnityEngine.Mesh::get_canAccess()", bool, mesh_can_access_direct, mesh_can_access)
RADICAL_DIRECT_VOID0("UnityEngine.Mesh::MarkDynamicImpl()", mesh_mark_dynamic_direct, mesh_mark_dynamic)
RADICAL_DIRECT_VOID1("UnityEngine.Mesh::PrintErrorCantAccessChannel(UnityEngine.Rendering.VertexAttribute)",
                     mesh_print_error_channel_direct, mesh_print_error_channel, int32_t)
RADICAL_DIRECT_VOID1("UnityEngine.Mesh::RecalculateNormalsImpl(UnityEngine.Rendering.MeshUpdateFlags)",
                     mesh_recalculate_normals_direct, mesh_recalculate_normals, int32_t)

RADICAL_ICALL("UnityEngine.Mesh::SetArrayForChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
              void, mesh_set_array_for_channel_direct,
              (Il2CppObject* self, int32_t channel, int32_t format, int32_t dim, Il2CppArray* values,
               int32_t array_size, int32_t start, int32_t count, int32_t flags)) {
    mesh_set_array_for_channel(managed::cached_ptr(self), channel, format, dim, values, array_size, start, count, flags);
}

RADICAL_ICALL("UnityEngine.Mesh::SetArrayForChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array,System.Int32,System.Int32,System.Int32)",
              void, mesh_set_array_for_channel_legacy,
              (Il2CppObject* self, int32_t channel, int32_t format, int32_t dim, Il2CppArray* values,
               int32_t array_size, int32_t start, int32_t count)) {
    mesh_set_array_for_channel_direct(self, channel, format, dim, values, array_size, start, count, 0);
}

RADICAL_ICALL("UnityEngine.Mesh::SetIndicesImpl(System.Int32,UnityEngine.MeshTopology,UnityEngine.Rendering.IndexFormat,System.Array,System.Int32,System.Int32,System.Boolean,System.Int32)",
              void, mesh_set_indices_direct,
              (Il2CppObject* self, int32_t submesh, int32_t topology, int32_t index_format, Il2CppArray* indices,
               int32_t start, int32_t count, bool calc_bounds, int32_t base_vertex)) {
    mesh_set_indices(managed::cached_ptr(self), submesh, topology, index_format, indices, start, count, calc_bounds, base_vertex);
}

RADICAL_DIRECT_VOID1("UnityEngine.Mesh::ClearImpl(System.Boolean)", mesh_clear_direct, mesh_clear, bool)
RADICAL_DIRECT_VOID1("UnityEngine.Mesh::RecalculateBoundsImpl(UnityEngine.Rendering.MeshUpdateFlags)",
                     mesh_recalculate_bounds_direct, mesh_recalculate_bounds, int32_t)
RADICAL_ICALL("UnityEngine.Mesh::RecalculateBoundsImpl()", void, mesh_recalculate_bounds_legacy, (Il2CppObject* self)) {
    mesh_recalculate_bounds_direct(self, 0);
}
RADICAL_DIRECT_VOID1("UnityEngine.Mesh::UploadMeshDataImpl(System.Boolean)", mesh_upload_mesh_data_direct,
                     mesh_upload_mesh_data, bool)
RADICAL_DIRECT_VOID0("UnityEngine.Mesh::MarkModified()", mesh_mark_modified_direct, mesh_mark_modified)
RADICAL_DIRECT_GET("UnityEngine.Mesh::get_isReadable()", bool, mesh_get_is_readable_direct, mesh_get_is_readable)
RADICAL_DIRECT_GET("UnityEngine.Mesh::get_vertexCount()", int32_t, mesh_get_vertex_count_direct, mesh_get_vertex_count)
RADICAL_DIRECT_PROP("UnityEngine.Mesh", subMeshCount, int32_t, "System.Int32", mesh_get_submesh_count,
                    mesh_set_submesh_count)
RADICAL_DIRECT_VOID1("UnityEngine.Mesh::get_bounds_Injected(UnityEngine.Bounds&)", mesh_get_bounds_direct,
                     mesh_get_bounds, bindings::Bounds*)
RADICAL_DIRECT_VOID1("UnityEngine.Mesh::set_bounds_Injected(UnityEngine.Bounds&)", mesh_set_bounds_direct,
                     mesh_set_bounds, const bindings::Bounds*)
RADICAL_DIRECT_CALL1("UnityEngine.Mesh::HasVertexAttribute(UnityEngine.Rendering.VertexAttribute)", bool,
                     mesh_has_vertex_attribute_direct, mesh_has_vertex_attribute, int32_t)
RADICAL_DIRECT_CALL1("UnityEngine.Mesh::GetVertexAttributeDimension(UnityEngine.Rendering.VertexAttribute)", int32_t,
                     mesh_get_attr_dim_direct, mesh_get_attr_dim, int32_t)
RADICAL_DIRECT_CALL1("UnityEngine.Mesh::GetVertexAttributeFormat(UnityEngine.Rendering.VertexAttribute)", int32_t,
                     mesh_get_attr_format_direct, mesh_get_attr_format, int32_t)

RADICAL_ICALL("UnityEngine.Mesh::GetIndexStartImpl(System.Int32)", uint32_t, mesh_get_index_start_direct,
              (Il2CppObject* self, int32_t submesh)) {
    return mesh_get_index_start(managed::cached_ptr(self), submesh, 0);
}

RADICAL_ICALL("UnityEngine.Mesh::GetIndexCountImpl(System.Int32)", uint32_t, mesh_get_index_count_direct,
              (Il2CppObject* self, int32_t submesh)) {
    return mesh_get_index_count(managed::cached_ptr(self), submesh, 0);
}

RADICAL_ICALL("UnityEngine.Mesh::GetBaseVertexImpl(System.Int32)", uint32_t, mesh_get_base_vertex_direct,
              (Il2CppObject* self, int32_t submesh)) {
    return mesh_get_base_vertex(managed::cached_ptr(self), submesh);
}

RADICAL_DIRECT_CALL1("UnityEngine.Mesh::GetTopologyImpl(System.Int32)", int32_t, mesh_get_topology_direct,
                     mesh_get_topology, int32_t)

RADICAL_ICALL("UnityEngine.Mesh::GetIndicesImpl(System.Int32,System.Boolean)", Il2CppArray*, mesh_get_indices_direct,
              (Il2CppObject* self, int32_t submesh, bool apply_base_vertex)) {
    std::vector<int32_t> out;
    collect_mesh_indices(object_cast<Mesh>(managed::cached_ptr(self)), submesh, apply_base_vertex, false, out);
    return int32_managed_array(out);
}

RADICAL_ICALL("UnityEngine.Mesh::GetTrianglesImpl(System.Int32,System.Boolean)", Il2CppArray*,
              mesh_get_triangles_direct, (Il2CppObject* self, int32_t submesh, bool apply_base_vertex)) {
    std::vector<int32_t> out;
    collect_mesh_indices(object_cast<Mesh>(managed::cached_ptr(self)), submesh, apply_base_vertex, true, out);
    return int32_managed_array(out);
}

// Returns the number of triangles (not indices): Unity's C# wrapper multiplies by 3 before sizing the destination List.
RADICAL_ICALL("UnityEngine.Mesh::GetTrianglesCountImpl(System.Int32)", uint32_t, mesh_get_triangles_count_direct,
              (Il2CppObject* self, int32_t submesh)) {
    return count_mesh_triangles(object_cast<Mesh>(managed::cached_ptr(self)), submesh);
}

RADICAL_ICALL("UnityEngine.Mesh::GetTrianglesNonAllocImpl(System.Int32[],System.Int32,System.Boolean)", void,
              mesh_get_triangles_nonalloc_direct,
              (Il2CppObject* self, Il2CppArray* values, int32_t submesh, bool apply_base_vertex)) {
    if (!values) return;
    std::vector<int32_t> out;
    collect_mesh_indices(object_cast<Mesh>(managed::cached_ptr(self)), submesh, apply_base_vertex, true, out);
    const size_t cap = size_t(il2cpp::il2cpp_array_length(values));
    const size_t n = std::min(cap, out.size());
    if (n > 0) std::memcpy(managed::array_data(values), out.data(), n * sizeof(int32_t));
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttributeCountImpl()", int32_t, mesh_get_vertex_attribute_count_direct,
              (Il2CppObject* self)) {
    auto* m = object_cast<Mesh>(managed::cached_ptr(self));
    if (!m) return 0;
    int32_t count = 0;
    for (int ch = 0; ch < Mesh::kChannels; ++ch)
        if (m->has_channel(ch)) ++count;
    return count;
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttribute_Injected(System.Int32,UnityEngine.Rendering.VertexAttributeDescriptor&)",
              void, mesh_get_vertex_attribute_direct,
              (Il2CppObject* self, int32_t index, VertexAttributeDescriptor* ret)) {
    if (!ret) return;
    *ret = {0, 0, 0, 0};
    auto* m = object_cast<Mesh>(managed::cached_ptr(self));
    if (!m || index < 0) return;
    int32_t seen = 0;
    for (int ch = 0; ch < Mesh::kChannels; ++ch) {
        if (!m->has_channel(ch)) continue;
        if (seen++ == index) {
            const MeshBlob* b = m->channel(ch);
            *ret = {ch, b ? int32_t(b->format) : 0, b ? int32_t(b->dim) : 0, 0};
            return;
        }
    }
}
RADICAL_DIRECT_VOID4(
    "UnityEngine.Mesh::GetArrayFromChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array)",
    mesh_get_array_from_channel_direct, mesh_get_array_from_channel, int32_t, int32_t, int32_t, Il2CppArray*)
RADICAL_DIRECT_CALL3(
    "UnityEngine.Mesh::GetAllocArrayFromChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32)",
    Il2CppArray*, mesh_get_alloc_array_from_channel_direct, mesh_get_alloc_array_from_channel, int32_t, int32_t,
    int32_t)

RADICAL_DIRECT_GET("UnityEngine.Mesh::HasBoneWeights()", bool, mesh_has_bone_weights_direct, mesh_has_bone_weights)

RADICAL_ICALL("UnityEngine.Mesh::GetBoneWeightsImpl()", Il2CppArray*, mesh_get_bone_weights_direct,
              (Il2CppObject* self)) {
    static Il2CppClass* bw_cls = managed::find_class("UnityEngine", "BoneWeight");
    if (!bw_cls) return nullptr;
    std::vector<BoneWeight> out;
    collect_mesh_bone_weights(object_cast<Mesh>(managed::cached_ptr(self)), out);
    Il2CppArray* arr = il2cpp::il2cpp_array_new(bw_cls, out.size());
    if (arr && !out.empty()) std::memcpy(managed::array_data(arr), out.data(), out.size() * sizeof(BoneWeight));
    return arr;
}

RADICAL_ICALL("UnityEngine.Mesh::SetBoneWeightsImpl(UnityEngine.BoneWeight[])", void, mesh_set_bone_weights_direct,
              (Il2CppObject* self, Il2CppArray* weights)) {
    auto* m = object_cast<Mesh>(managed::cached_ptr(self));
    if (!weights) {
        write_mesh_bone_weights(m, nullptr, 0);
        return;
    }
    const size_t n = size_t(il2cpp::il2cpp_array_length(weights));
    const auto* src = n ? static_cast<const BoneWeight*>(managed::array_data(weights)) : nullptr;
    write_mesh_bone_weights(m, src, n);
}

RADICAL_ICALL("UnityEngine.Mesh::GetBoneWeightsNonAllocImpl(UnityEngine.BoneWeight[])", void,
              mesh_get_bone_weights_nonalloc_direct, (Il2CppObject* self, Il2CppArray* out_arr)) {
    if (!out_arr) return;
    std::vector<BoneWeight> out;
    collect_mesh_bone_weights(object_cast<Mesh>(managed::cached_ptr(self)), out);
    const size_t cap = size_t(il2cpp::il2cpp_array_length(out_arr));
    const size_t n = std::min(cap, out.size());
    if (n > 0) std::memcpy(managed::array_data(out_arr), out.data(), n * sizeof(BoneWeight));
}

RADICAL_DIRECT_GET("UnityEngine.Mesh::GetBindposeCount()", int32_t, mesh_get_bindpose_count_direct,
                   mesh_get_bindpose_count)

RADICAL_ICALL("UnityEngine.Mesh::get_bindposes()", Il2CppArray*, mesh_get_bindposes_direct, (Il2CppObject* self)) {
    static Il2CppClass* mat_cls = managed::find_class("UnityEngine", "Matrix4x4");
    if (!mat_cls) return nullptr;
    auto* m = object_cast<Mesh>(managed::cached_ptr(self));
    if (!m) return il2cpp::il2cpp_array_new(mat_cls, 0);
    const auto& poses = m->bind_poses();
    Il2CppArray* arr = il2cpp::il2cpp_array_new(mat_cls, poses.size());
    if (arr && !poses.empty()) std::memcpy(managed::array_data(arr), poses.data(), poses.size() * sizeof(Matrix4));
    return arr;
}

RADICAL_ICALL("UnityEngine.Mesh::set_bindposes(UnityEngine.Matrix4x4[])", void, mesh_set_bindposes_direct,
              (Il2CppObject* self, Il2CppArray* poses)) {
    auto* m = object_cast<Mesh>(managed::cached_ptr(self));
    if (!poses) {
        write_mesh_bindposes(m, nullptr, 0);
        return;
    }
    const size_t n = size_t(il2cpp::il2cpp_array_length(poses));
    const auto* src = n ? static_cast<const Matrix4*>(managed::array_data(poses)) : nullptr;
    write_mesh_bindposes(m, src, n);
}

RADICAL_ICALL("UnityEngine.Mesh::GetBindposesNonAllocImpl(UnityEngine.Matrix4x4[])", void,
              mesh_get_bindposes_nonalloc_direct, (Il2CppObject* self, Il2CppArray* out_arr)) {
    auto* m = object_cast<Mesh>(managed::cached_ptr(self));
    if (!m || !out_arr) return;
    const auto& poses = m->bind_poses();
    const size_t cap = size_t(il2cpp::il2cpp_array_length(out_arr));
    const size_t n = std::min(cap, poses.size());
    if (n > 0) std::memcpy(managed::array_data(out_arr), poses.data(), n * sizeof(Matrix4));
}
