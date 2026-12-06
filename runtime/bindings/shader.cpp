// Icalls of Shader: property and tag ids, Shader.Find.
#include <cstring>
#include <unordered_map>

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

RADICAL_ICALL("UnityEngine.Shader::set_globalRenderPipeline_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              shader_set_global_render_pipeline, (ManagedSpanWrapper* value)) {}

RADICAL_ICALL("UnityEngine.Shader::get_isSupported_Injected(System.IntPtr)", bool, shader_get_is_supported, (intptr_t self)) {
    auto* s = object_cast<Shader>(self);
    return s && s->data && s->data->active() != nullptr;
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

RADICAL_ICALL("UnityEngine.Shader::SetGlobalIntImpl(System.Int32,System.Int32)", void, shader_set_global_int,
              (int32_t name, int32_t v)) {
    global_properties().set_float(name, float(v));
}

RADICAL_ICALL("UnityEngine.Shader::SetGlobalFloatImpl(System.Int32,System.Single)", void, shader_set_global_float,
              (int32_t name, float v)) {
    global_properties().set_float(name, v);
}

RADICAL_ICALL("UnityEngine.Shader::GetGlobalIntImpl(System.Int32)", int32_t, shader_get_global_int, (int32_t name)) {
    const PropValue* v = global_properties().find(name);
    return v ? int32_t(v->v[0]) : 0;
}

RADICAL_ICALL("UnityEngine.Shader::GetGlobalFloatImpl(System.Int32)", float, shader_get_global_float, (int32_t name)) {
    const PropValue* v = global_properties().find(name);
    return v ? v->v[0] : 0.0f;
}

RADICAL_ICALL("UnityEngine.Shader::SetGlobalVectorImpl_Injected(System.Int32,UnityEngine.Vector4&)", void,
              shader_set_global_vector, (int32_t name, const Vector4* v)) {
    if (v) global_properties().set_vector(name, &v->x);
}

RADICAL_ICALL("UnityEngine.Shader::GetGlobalVectorImpl_Injected(System.Int32,UnityEngine.Vector4&)", void,
              shader_get_global_vector, (int32_t name, Vector4* ret)) {
    if (!ret) return;
    const PropValue* v = global_properties().find(name);
    if (v) std::memcpy(&ret->x, v->v, 16);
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
    if (v) std::memcpy(ret->m, v->v, 64);
    else *ret = Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Shader::SetGlobalTextureImpl_Injected(System.Int32,System.IntPtr)", void,
              shader_set_global_texture, (int32_t name, intptr_t tex)) {
    global_properties().set_texture(name, object_cast<Texture>(tex));
}

RADICAL_ICALL("UnityEngine.Shader::GetGlobalTextureImpl_Injected(System.Int32)", intptr_t, shader_get_global_texture,
              (int32_t name)) {
    const PropValue* v = global_properties().find(name);
    return managed::return_object(v && v->type == PropValue::Type::Texture ? v->texture : nullptr);
}

RADICAL_ICALL("UnityEngine.Shader::FindBuiltin_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", intptr_t,
              shader_find_builtin, (ManagedSpanWrapper* name)) {
    return managed::return_object(find_shader(managed::to_utf8(name)));
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::FindShaderByName_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", intptr_t,
              resources_find_shader_by_name, (ManagedSpanWrapper* name)) {
    std::string n = managed::to_utf8(name);
    Shader* s = find_shader(n);
    if (!s) RWARN("shader", "Shader.Find(\"%s\"): not found", n.c_str());
    return managed::return_object(s);
}
