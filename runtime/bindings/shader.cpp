// Icalls of Shader: property and tag ids, Shader.Find.
#include <cstring>
#include <strings.h>
#include <unordered_map>

#include "bindings/direct.h"
#include "core/log.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/properties.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;
using managed::ManagedSpanWrapper;

RADICAL_ICALL("UnityEngine.Shader::PropertyToID(System.String)", int32_t, shader_property_to_id_direct,
              (Il2CppString* name)) {
    if (!name) return property_id(std::string_view{});
    return property_id_utf16(il2cpp::il2cpp_string_chars(name), il2cpp::il2cpp_string_length(name));
}

RADICAL_ICALL("UnityEngine.Shader::PropertyToID_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", int32_t,
              shader_property_to_id, (ManagedSpanWrapper* name)) {
    if (!name || !name->begin || name->length <= 0) return property_id(std::string_view{});
    return property_id_utf16(static_cast<const uint16_t*>(name->begin), name->length);
}

RADICAL_ICALL("UnityEngine.Shader::TagToID_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", int32_t, shader_tag_to_id,
              (ManagedSpanWrapper* name)) {
    // Tags have their own table in Unity; one table with distinct ids keeps the same semantics.
    static std::unordered_map<std::string, int32_t> ids;
    auto it = ids.emplace(managed::to_utf8(name), int32_t(ids.size() + 1)).first;
    return it->second;
}

RADICAL_ICALL("UnityEngine.Shader::TagToID(System.String)", int32_t, shader_tag_to_id_direct, (Il2CppString* name)) {
    ManagedSpanWrapper span = name ? ManagedSpanWrapper{il2cpp::il2cpp_string_chars(name), il2cpp::il2cpp_string_length(name)}
                                   : ManagedSpanWrapper{nullptr, 0};
    return shader_tag_to_id(&span);
}

RADICAL_ICALL("UnityEngine.Shader::set_globalRenderPipeline_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              shader_set_global_render_pipeline, (ManagedSpanWrapper* value)) {}

RADICAL_ICALL("UnityEngine.Shader::get_isSupported_Injected(System.IntPtr)", bool, shader_get_is_supported, (intptr_t self)) {
    auto* s = object_cast<Shader>(self);
    return s && s->data && s->data->active() != nullptr;
}

RADICAL_DIRECT_GET("UnityEngine.Shader::get_isSupported()", bool, shader_get_is_supported_direct,
                   shader_get_is_supported)

static const ShaderData* shader_data(Il2CppObject* self) {
    auto* s = object_cast<Shader>(managed::cached_ptr(self));
    return s ? s->data.get() : nullptr;
}

static const ShaderProperty* shader_property(Il2CppObject* self, int32_t index) {
    auto* data = shader_data(self);
    return data && size_t(index) < data->properties.size() ? &data->properties[index] : nullptr;
}

RADICAL_ICALL("UnityEngine.Shader::GetPropertyCount()", int32_t, shader_property_count, (Il2CppObject* self)) {
    auto* data = shader_data(self);
    return data ? int32_t(data->properties.size()) : 0;
}

RADICAL_ICALL("UnityEngine.Shader::GetPropertyName(UnityEngine.Shader,System.Int32)", Il2CppString*,
              shader_property_name, (Il2CppObject* self, int32_t index)) {
    auto* p = shader_property(self, index);
    return p ? il2cpp::il2cpp_string_new_len(p->name.data(), uint32_t(p->name.size())) : nullptr;
}

RADICAL_ICALL("UnityEngine.Shader::GetPropertyNameId(UnityEngine.Shader,System.Int32)", int32_t,
              shader_property_name_id, (Il2CppObject* self, int32_t index)) {
    auto* p = shader_property(self, index);
    return p ? p->prop : -1;
}

RADICAL_ICALL("UnityEngine.Shader::FindPropertyIndex(System.String)", int32_t, shader_find_property_index,
              (Il2CppObject* self, Il2CppString* name)) {
    auto* data = shader_data(self);
    auto* p = data ? data->property(shader_property_to_id_direct(name)) : nullptr;
    return p ? int32_t(p - data->properties.data()) : -1;
}

RADICAL_ICALL("UnityEngine.Shader::get_renderQueue_Injected(System.IntPtr)", int32_t, shader_get_render_queue, (intptr_t self)) {
    auto* s = object_cast<Shader>(self);
    return (s && s->data) ? s->data->render_queue : 2000;
}

RADICAL_ICALL("UnityEngine.Shader::get_maximumLOD_Injected(System.IntPtr)", int32_t, shader_get_max_lod, (intptr_t self)) {
    auto* s = object_cast<Shader>(self);
    return s ? s->maximum_lod : -1;
}

RADICAL_ICALL("UnityEngine.Shader::set_maximumLOD_Injected(System.IntPtr,System.Int32)", void, shader_set_max_lod,
              (intptr_t self, int32_t lod)) {
    if (auto* s = object_cast<Shader>(self)) s->maximum_lod = lod;
}

RADICAL_DIRECT_SET("UnityEngine.Shader::set_maximumLOD(System.Int32)", shader_set_max_lod_direct, shader_set_max_lod,
                   int32_t)

namespace {
int32_t g_shader_global_maximum_lod = 0x7fffffff;
}

RADICAL_ICALL("UnityEngine.Shader::get_globalMaximumLOD()", int32_t, shader_get_global_max_lod, ()) {
    return g_shader_global_maximum_lod;
}

RADICAL_ICALL("UnityEngine.Shader::set_globalMaximumLOD(System.Int32)", void, shader_set_global_max_lod,
              (int32_t lod)) {
    g_shader_global_maximum_lod = lod;
}

// UnityEngine.DisableBatchingType: 0 False, 1 True, 2 LODFading.
RADICAL_ICALL("UnityEngine.Shader::get_disableBatching()", int32_t, shader_get_disable_batching_direct,
              (Il2CppObject* self)) {
    auto* s = object_cast<Shader>(managed::cached_ptr(self));
    const SubShader* sub = (s && s->data) ? s->data->active() : nullptr;
    if (!sub) return 0;
    for (const auto& t : sub->tags) {
        if (strcasecmp(t.first.c_str(), "DisableBatching") == 0) {
            if (strcasecmp(t.second.c_str(), "True") == 0) return 1;
            if (strcasecmp(t.second.c_str(), "LODFading") == 0) return 2;
            return 0;
        }
    }
    return 0;
}

RADICAL_ICALL("UnityEngine.Shader::SetGlobalConstantBufferImpl(System.Int32,UnityEngine.ComputeBuffer,System.Int32,System.Int32)",
              void, shader_set_global_constant_buffer,
              (int32_t /*name*/, Il2CppObject* /*value*/, int32_t /*offset*/, int32_t /*size*/)) {}

RADICAL_ICALL("UnityEngine.Rendering.ShaderKeyword::GetGlobalKeywordIndex(System.String)", int32_t,
              shader_keyword_get_global_index, (Il2CppString* keyword)) {
    std::string k = managed::to_utf8(keyword);
    if (k.empty()) return -1;
    static std::unordered_map<std::string, int32_t> indices;
    auto it = indices.emplace(std::move(k), int32_t(indices.size())).first;
    return it->second;
}

RADICAL_ICALL("UnityEngine.Shader::get_passCount_Injected(System.IntPtr)", int32_t, shader_get_pass_count, (intptr_t self)) {
    auto* s = object_cast<Shader>(self);
    const SubShader* sub = (s && s->data) ? s->data->active() : nullptr;
    return sub ? int32_t(sub->passes.size()) : 0;
}

RADICAL_ICALL("UnityEngine.Shader::get_subshaderCount_Injected(System.IntPtr)", int32_t, shader_get_subshader_count,
              (intptr_t self)) {
    auto* s = object_cast<Shader>(self);
    return (s && s->data) ? int32_t(s->data->subshaders.size()) : 0;
}

RADICAL_ICALL("UnityEngine.Shader::EnableKeyword_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              shader_enable_keyword, (ManagedSpanWrapper* kw)) {
    enable_global_keyword(managed::to_utf8(kw));
}

RADICAL_ICALL("UnityEngine.Shader::DisableKeyword_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              shader_disable_keyword, (ManagedSpanWrapper* kw)) {
    disable_global_keyword(managed::to_utf8(kw));
}

RADICAL_ICALL("UnityEngine.Shader::IsKeywordEnabled_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", bool,
              shader_is_keyword_enabled, (ManagedSpanWrapper* kw)) {
    return is_global_keyword_enabled(managed::to_utf8(kw));
}

RADICAL_ICALL("UnityEngine.Shader::EnableKeyword(System.String)", void, shader_enable_keyword_direct, (Il2CppString* kw)) {
    enable_global_keyword(managed::to_utf8(kw));
}

RADICAL_ICALL("UnityEngine.Shader::DisableKeyword(System.String)", void, shader_disable_keyword_direct, (Il2CppString* kw)) {
    disable_global_keyword(managed::to_utf8(kw));
}

RADICAL_ICALL("UnityEngine.Shader::IsKeywordEnabled(System.String)", bool, shader_is_keyword_enabled_direct,
              (Il2CppString* kw)) {
    return is_global_keyword_enabled(managed::to_utf8(kw));
}

RADICAL_ICALL("UnityEngine.Shader::SetGlobalIntImpl(System.Int32,System.Int32)", void, shader_set_global_int,
              (int32_t name, int32_t v)) {
    global_properties().set_int(name, v);
}

RADICAL_ICALL("UnityEngine.Shader::SetGlobalFloatImpl(System.Int32,System.Single)", void, shader_set_global_float,
              (int32_t name, float v)) {
    global_properties().set_float(name, v);
}

RADICAL_ICALL("UnityEngine.Shader::GetGlobalIntImpl(System.Int32)", int32_t, shader_get_global_int, (int32_t name)) {
    const PropValue* v = global_properties().find(name);
    return v ? v->as_int() : 0;
}

RADICAL_ICALL("UnityEngine.Shader::GetGlobalFloatImpl(System.Int32)", float, shader_get_global_float, (int32_t name)) {
    const PropValue* v = global_properties().find(name);
    return v ? v->as_float() : 0.0f;
}

RADICAL_ICALL("UnityEngine.Shader::SetGlobalVectorImpl_Injected(System.Int32,UnityEngine.Vector4&)", void,
              shader_set_global_vector, (int32_t name, const Vector4* v)) {
    if (v) global_properties().set_vector(name, &v->x);
}

RADICAL_ICALL("UnityEngine.Shader::GetGlobalVectorImpl_Injected(System.Int32,UnityEngine.Vector4&)", void,
              shader_get_global_vector, (int32_t name, Vector4* ret)) {
    if (!ret) return;
    const PropValue* v = global_properties().find(name);
    if (v) v->copy_vec4(&ret->x);
    else *ret = {0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Shader::SetGlobalMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)", void,
              shader_set_global_matrix, (int32_t name, const Matrix4* m)) {
    if (m) global_properties().set_matrix(name, m->m);
}

RADICAL_ICALL("UnityEngine.Shader::GetGlobalMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)", void,
              shader_get_global_matrix, (int32_t name, Matrix4* ret)) {
    if (!ret) return;
    const PropValue* v = global_properties().find(name);
    if (v) v->copy_matrix(ret->m);
    else *ret = Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Shader::SetGlobalTextureImpl_Injected(System.Int32,System.IntPtr)", void,
              shader_set_global_texture, (int32_t name, intptr_t tex)) {
    global_properties().set_texture(name, object_cast<Texture>(tex));
}

RADICAL_ICALL("UnityEngine.Shader::SetGlobalTextureImpl(System.Int32,UnityEngine.Texture)", void,
              shader_set_global_texture_direct, (int32_t name, Il2CppObject* tex)) {
    shader_set_global_texture(name, managed::cached_ptr(tex));
}

RADICAL_ICALL("UnityEngine.Shader::GetGlobalTextureImpl(System.Int32)", Il2CppObject*, shader_get_global_texture_direct,
              (int32_t name)) {
    const PropValue* v = global_properties().find(name);
    return managed::wrapper_of(v ? v->texture() : nullptr);
}

RADICAL_ICALL("UnityEngine.Shader::GetGlobalTextureImpl_Injected(System.Int32)", intptr_t, shader_get_global_texture,
              (int32_t name)) {
    const PropValue* v = global_properties().find(name);
    return managed::return_object(v ? v->texture() : nullptr);
}

RADICAL_ICALL("UnityEngine.Shader::FindBuiltin_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", intptr_t,
              shader_find_builtin, (ManagedSpanWrapper* name)) {
    return managed::return_object(find_shader(managed::to_utf8(name)));
}

RADICAL_ICALL("UnityEngine.Shader::FindBuiltin(System.String)", Il2CppObject*, shader_find_builtin_direct,
              (Il2CppString* name)) {
    return managed::wrapper_of(find_shader(managed::to_utf8(name)));
}

static Shader* lookup_shader(const std::string& n) {
    Shader* s = find_shader(n);
    if (!s) RWARN("shader", "Shader.Find(\"%s\"): not found", n.c_str());
    return s;
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::FindShaderByName_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", intptr_t,
              resources_find_shader_by_name, (ManagedSpanWrapper* name)) {
    return managed::return_object(lookup_shader(managed::to_utf8(name)));
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::FindShaderByName(System.String)", Il2CppObject*,
              resources_find_shader_by_name_direct, (Il2CppString* name)) {
    return managed::wrapper_of(lookup_shader(managed::to_utf8(name)));
}

RADICAL_ICALL("UnityEngine.Shader::Find(System.String)", Il2CppObject*, shader_find_direct, (Il2CppString* name)) {
    return resources_find_shader_by_name_direct(name);
}
