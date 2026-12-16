// LightmapData is a managed class. Unity copies its three texture references across
// the LightmapSettings boundary and never keeps the caller's array or data objects.
#include "render/lightmap.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;

namespace {

void set_texture(Il2CppObject* data, FieldInfo* field, Texture2D* texture) {
    if (!field) return;
    const size_t offset = il2cpp::il2cpp_field_get_offset(field);
    if (offset == size_t(-1)) return;  // metadata-only field, no storage in this build
    managed::store_ref(data, reinterpret_cast<uint8_t*>(data) + offset, managed::wrapper_of(texture));
}

int32_t texture_id(Il2CppObject* data, const char* field) {
    Il2CppObject* wrapper = nullptr;
    managed::instance_field(data, field, &wrapper);
    auto* texture = object_cast<Texture2D>(managed::cached_ptr(wrapper));
    return texture ? texture->instance_id : 0;
}

}  // namespace

RADICAL_ICALL("UnityEngine.LightmapSettings::get_lightmaps()", Il2CppArray*, get_lightmaps, ()) {
    Il2CppClass* k = managed::find_class("UnityEngine", "LightmapData");
    if (!k) return nullptr;
    const auto& maps = lightmaps();
    auto* array = il2cpp::il2cpp_array_new(k, maps.size());
    if (!array) return nullptr;
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(array));
    auto* color = il2cpp::il2cpp_class_get_field_from_name(k, "m_Light");
    auto* direction = il2cpp::il2cpp_class_get_field_from_name(k, "m_Dir");
    auto* mask = il2cpp::il2cpp_class_get_field_from_name(k, "m_ShadowMask");
    for (size_t i = 0; i < maps.size(); ++i) {
        auto* data = il2cpp::il2cpp_object_new(k);
        if (!data) continue;
        managed::store_ref(reinterpret_cast<Il2CppObject*>(array), &slots[i], data);
        set_texture(data, color, maps[i].color());
        set_texture(data, direction, maps[i].direction());
        set_texture(data, mask, maps[i].shadow_mask());
    }
    return array;
}

RADICAL_ICALL("UnityEngine.LightmapSettings::set_lightmaps(UnityEngine.LightmapData[])", void, set_maps,
              (Il2CppArray* array)) {
    std::vector<LightmapData> maps;
    if (array) {
        auto** slots = static_cast<Il2CppObject**>(managed::array_data(array));
        maps.resize(il2cpp::il2cpp_array_length(array));
        for (size_t i = 0; i < maps.size(); ++i) {
            auto* data = slots[i];
            maps[i] = {texture_id(data, "m_Light"), texture_id(data, "m_Dir"), texture_id(data, "m_ShadowMask")};
        }
    }
    set_lightmaps(std::move(maps));
}

RADICAL_ICALL("UnityEngine.LightmapSettings::get_lightmapsMode()", int32_t, get_maps_mode, ()) {
    return lightmaps_mode();
}
RADICAL_ICALL("UnityEngine.LightmapSettings::set_lightmapsMode(UnityEngine.LightmapsMode)", void, set_maps_mode,
              (int32_t mode)) {
    set_lightmaps_mode(mode);
}
RADICAL_ICALL("UnityEngine.LightmapSettings::Reset()", void, reset_maps, ()) {
    reset_lightmaps();
}

// UnityEngineInternal.LightmapType: StaticLightmap = 0, DynamicLightmap = 1.
RADICAL_ICALL("UnityEngine.Renderer::GetLightmapIndex_Injected(System.IntPtr,UnityEngineInternal.LightmapType)",
              int32_t, get_index, (intptr_t self, int32_t type)) {
    auto* r = object_cast<Renderer>(self);
    return r ? r->lightmap(type == 1).index : -1;
}
RADICAL_ICALL("UnityEngine.Renderer::SetLightmapIndex_Injected(System.IntPtr,System.Int32,UnityEngineInternal.LightmapType)",
              void, set_index, (intptr_t self, int32_t index, int32_t type)) {
    if (auto* r = object_cast<Renderer>(self)) {
        auto map = r->lightmap(type == 1);
        map.index = index;
        r->set_lightmap(map, type == 1);
    }
}
RADICAL_ICALL("UnityEngine.Renderer::GetLightmapST_Injected(System.IntPtr,UnityEngineInternal.LightmapType,UnityEngine.Vector4&)",
              void, get_st, (intptr_t self, int32_t type, Vector4* out)) {
    auto* r = object_cast<Renderer>(self);
    if (out) *out = r ? r->lightmap(type == 1).scale_offset : Vector4{1, 1, 0, 0};
}
RADICAL_ICALL("UnityEngine.Renderer::SetLightmapST_Injected(System.IntPtr,UnityEngine.Vector4&,UnityEngineInternal.LightmapType)",
              void, set_st, (intptr_t self, const Vector4* value, int32_t type)) {
    auto* r = object_cast<Renderer>(self);
    if (r && value) r->set_lightmap({r->lightmap(type == 1).index, *value}, type == 1);
}
RADICAL_ICALL("UnityEngine.Renderer::SetStaticLightmapST_Injected(System.IntPtr,UnityEngine.Vector4&)",
              void, set_static_st, (intptr_t self, const Vector4* value)) {
    set_st(self, value, 0);
}

// Unity 2020 passes the managed Renderer itself, including on the injected Vector4 calls.
RADICAL_ICALL("UnityEngine.Renderer::GetLightmapIndex(UnityEngineInternal.LightmapType)", int32_t, get_index_direct,
              (Il2CppObject* self, int32_t type)) {
    return get_index(managed::cached_ptr(self), type);
}
RADICAL_ICALL("UnityEngine.Renderer::SetLightmapIndex(System.Int32,UnityEngineInternal.LightmapType)", void,
              set_index_direct, (Il2CppObject* self, int32_t index, int32_t type)) {
    set_index(managed::cached_ptr(self), index, type);
}
RADICAL_ICALL("UnityEngine.Renderer::GetLightmapST_Injected(UnityEngineInternal.LightmapType,UnityEngine.Vector4&)",
              void, get_st_direct, (Il2CppObject* self, int32_t type, Vector4* out)) {
    get_st(managed::cached_ptr(self), type, out);
}
RADICAL_ICALL("UnityEngine.Renderer::SetLightmapST_Injected(UnityEngine.Vector4&,UnityEngineInternal.LightmapType)",
              void, set_st_direct, (Il2CppObject* self, const Vector4* value, int32_t type)) {
    set_st(managed::cached_ptr(self), value, type);
}
RADICAL_ICALL("UnityEngine.Renderer::SetStaticLightmapST_Injected(UnityEngine.Vector4&)", void, set_static_st_direct,
              (Il2CppObject* self, const Vector4* value)) {
    set_st(managed::cached_ptr(self), value, 0);
}
