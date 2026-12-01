// Icalls of Mesh.
#include <cstring>
#include <vector>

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
    uint32_t stack_idx[64];
    std::vector<uint32_t> heap_idx;
    uint32_t* dst = n <= 64 ? stack_idx : (heap_idx.resize(n), heap_idx.data());
    if (indices && n > 0) {
        const uint8_t* p = static_cast<const uint8_t*>(managed::array_data(indices));
        if (index_format == 1) {
            std::memcpy(dst, p + size_t(start) * 4, n * 4);
        } else {
            for (size_t i = 0; i < n; i++) {
                uint16_t v;
                std::memcpy(&v, p + (size_t(start) + i) * 2, 2);
                dst[i] = v;
            }
        }
    }
    m->set_indices(submesh, topology, dst, int(n), calc_bounds, base_vertex);
}
