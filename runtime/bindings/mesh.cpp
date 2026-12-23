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

namespace {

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

RADICAL_ICALL("UnityEngine.Mesh::GetIndexCountImpl_Injected(System.IntPtr,System.Int32,System.Int32)", uint32_t,
              mesh_get_index_count, (intptr_t self, int32_t submesh, int32_t lod)) {
    auto* m = object_cast<Mesh>(self);
    const MeshBlob* ib = m ? m->indices(submesh) : nullptr;
    return ib ? ib->count() : 0u;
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

RADICAL_ICALL("UnityEngine.Mesh::SetIndicesImpl(System.Int32,UnityEngine.MeshTopology,UnityEngine.Rendering.IndexFormat,System.Array,System.Int32,System.Int32,System.Boolean,System.Int32)",
              void, mesh_set_indices_direct,
              (Il2CppObject* self, int32_t submesh, int32_t topology, int32_t index_format, Il2CppArray* indices,
               int32_t start, int32_t count, bool calc_bounds, int32_t base_vertex)) {
    mesh_set_indices(managed::cached_ptr(self), submesh, topology, index_format, indices, start, count, calc_bounds, base_vertex);
}

RADICAL_DIRECT_VOID1("UnityEngine.Mesh::ClearImpl(System.Boolean)", mesh_clear_direct, mesh_clear, bool)
RADICAL_DIRECT_VOID1("UnityEngine.Mesh::RecalculateBoundsImpl(UnityEngine.Rendering.MeshUpdateFlags)",
                     mesh_recalculate_bounds_direct, mesh_recalculate_bounds, int32_t)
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

RADICAL_ICALL("UnityEngine.Mesh::GetIndexCountImpl(System.Int32)", uint32_t, mesh_get_index_count_direct,
              (Il2CppObject* self, int32_t submesh)) {
    return mesh_get_index_count(managed::cached_ptr(self), submesh, 0);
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
RADICAL_DIRECT_VOID4(
    "UnityEngine.Mesh::GetArrayFromChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array)",
    mesh_get_array_from_channel_direct, mesh_get_array_from_channel, int32_t, int32_t, int32_t, Il2CppArray*)
RADICAL_DIRECT_CALL3(
    "UnityEngine.Mesh::GetAllocArrayFromChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32)",
    Il2CppArray*, mesh_get_alloc_array_from_channel_direct, mesh_get_alloc_array_from_channel, int32_t, int32_t,
    int32_t)
