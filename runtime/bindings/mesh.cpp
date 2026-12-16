// Icalls of Mesh.
#include <cstring>
#include <vector>

#include "bindings/marshal.h"
#include "core/log.h"
#include "render/objects.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;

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

RADICAL_ICALL("UnityEngine.Mesh::get_canAccess()", bool, mesh_can_access_direct, (Il2CppObject* self)) {
    return mesh_can_access(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Mesh::MarkDynamicImpl()", void, mesh_mark_dynamic_direct, (Il2CppObject* self)) {
    mesh_mark_dynamic(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Mesh::PrintErrorCantAccessChannel(UnityEngine.Rendering.VertexAttribute)",
              void, mesh_print_error_channel_direct, (Il2CppObject* self, int32_t ch)) {
    mesh_print_error_channel(managed::cached_ptr(self), ch);
}

RADICAL_ICALL("UnityEngine.Mesh::RecalculateNormalsImpl(UnityEngine.Rendering.MeshUpdateFlags)",
              void, mesh_recalculate_normals_direct, (Il2CppObject* self, int32_t flags)) {
    mesh_recalculate_normals(managed::cached_ptr(self), flags);
}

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

RADICAL_ICALL("UnityEngine.Mesh::ClearImpl(System.Boolean)", void, mesh_clear_direct,
              (Il2CppObject* self, bool keep_layout)) {
    mesh_clear(managed::cached_ptr(self), keep_layout);
}

RADICAL_ICALL("UnityEngine.Mesh::RecalculateBoundsImpl(UnityEngine.Rendering.MeshUpdateFlags)",
              void, mesh_recalculate_bounds_direct, (Il2CppObject* self, int32_t flags)) {
    mesh_recalculate_bounds(managed::cached_ptr(self), flags);
}

RADICAL_ICALL("UnityEngine.Mesh::UploadMeshDataImpl(System.Boolean)", void, mesh_upload_mesh_data_direct,
              (Il2CppObject* self, bool mark_no_longer_readable)) {
    mesh_upload_mesh_data(managed::cached_ptr(self), mark_no_longer_readable);
}

RADICAL_ICALL("UnityEngine.Mesh::MarkModified()", void, mesh_mark_modified_direct, (Il2CppObject* self)) {
    mesh_mark_modified(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Mesh::get_isReadable()", bool, mesh_get_is_readable_direct, (Il2CppObject* self)) {
    return mesh_get_is_readable(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Mesh::get_vertexCount()", int32_t, mesh_get_vertex_count_direct, (Il2CppObject* self)) {
    return mesh_get_vertex_count(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Mesh::get_subMeshCount()", int32_t, mesh_get_submesh_count_direct, (Il2CppObject* self)) {
    return mesh_get_submesh_count(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Mesh::set_subMeshCount(System.Int32)", void, mesh_set_submesh_count_direct,
              (Il2CppObject* self, int32_t n)) {
    mesh_set_submesh_count(managed::cached_ptr(self), n);
}

RADICAL_ICALL("UnityEngine.Mesh::get_bounds_Injected(UnityEngine.Bounds&)", void, mesh_get_bounds_direct,
              (Il2CppObject* self, bindings::Bounds* ret)) {
    mesh_get_bounds(managed::cached_ptr(self), ret);
}

RADICAL_ICALL("UnityEngine.Mesh::set_bounds_Injected(UnityEngine.Bounds&)", void, mesh_set_bounds_direct,
              (Il2CppObject* self, const bindings::Bounds* b)) {
    mesh_set_bounds(managed::cached_ptr(self), b);
}

RADICAL_ICALL("UnityEngine.Mesh::HasVertexAttribute(UnityEngine.Rendering.VertexAttribute)",
              bool, mesh_has_vertex_attribute_direct, (Il2CppObject* self, int32_t ch)) {
    return mesh_has_vertex_attribute(managed::cached_ptr(self), ch);
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttributeDimension(UnityEngine.Rendering.VertexAttribute)",
              int32_t, mesh_get_attr_dim_direct, (Il2CppObject* self, int32_t ch)) {
    return mesh_get_attr_dim(managed::cached_ptr(self), ch);
}

RADICAL_ICALL("UnityEngine.Mesh::GetVertexAttributeFormat(UnityEngine.Rendering.VertexAttribute)",
              int32_t, mesh_get_attr_format_direct, (Il2CppObject* self, int32_t ch)) {
    return mesh_get_attr_format(managed::cached_ptr(self), ch);
}

RADICAL_ICALL("UnityEngine.Mesh::GetIndexCountImpl(System.Int32)", uint32_t, mesh_get_index_count_direct,
              (Il2CppObject* self, int32_t submesh)) {
    return mesh_get_index_count(managed::cached_ptr(self), submesh, 0);
}

RADICAL_ICALL("UnityEngine.Mesh::GetTopologyImpl(System.Int32)", int32_t, mesh_get_topology_direct,
              (Il2CppObject* self, int32_t submesh)) {
    return mesh_get_topology(managed::cached_ptr(self), submesh);
}

RADICAL_ICALL("UnityEngine.Mesh::GetArrayFromChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array)",
              void, mesh_get_array_from_channel_direct,
              (Il2CppObject* self, int32_t ch, int32_t fmt, int32_t dim, Il2CppArray* out_arr)) {
    mesh_get_array_from_channel(managed::cached_ptr(self), ch, fmt, dim, out_arr);
}

RADICAL_ICALL("UnityEngine.Mesh::GetAllocArrayFromChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32)",
              Il2CppArray*, mesh_get_alloc_array_from_channel_direct,
              (Il2CppObject* self, int32_t ch, int32_t fmt, int32_t dim)) {
    return mesh_get_alloc_array_from_channel(managed::cached_ptr(self), ch, fmt, dim);
}
