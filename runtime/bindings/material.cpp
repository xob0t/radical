// Icalls of Material and MaterialPropertyBlock.
#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include "bindings/marshal.h"
#include "core/log.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "core/mutex.h"

using namespace radical;
using namespace radical::render;
using bindings::string_class;
using managed::ManagedSpanWrapper;

namespace {

// Live blocks. DestroyImpl runs on the finalizer thread, so the set is locked.
platform::Mutex g_blocks_lock;
std::unordered_set<MaterialPropertyBlock*>& blocks() {
    static std::unordered_set<MaterialPropertyBlock*> s;
    return s;
}

MaterialPropertyBlock* block(intptr_t p) {
    auto* b = reinterpret_cast<MaterialPropertyBlock*>(p);
    std::lock_guard<platform::Mutex> lock(g_blocks_lock);
    return b && blocks().count(b) ? b : nullptr;
}

void init_material(Material* m, Il2CppObject* self, Shader* shader) {
    managed::bind_wrapper(m, self);
    m->shader = shader;
    if (shader) m->name = shader->name;
    m->apply_shader_defaults();
}

}  // namespace

// --- Material ----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Material::CreateWithShader_Injected(UnityEngine.Material,System.IntPtr)", void,
              material_create_with_shader, (Il2CppObject* self, intptr_t shader)) {
    init_material(new Material(), self, object_cast<Shader>(shader));
}

RADICAL_ICALL("UnityEngine.Material::CreateWithMaterial_Injected(UnityEngine.Material,System.IntPtr)", void,
              material_create_with_material, (Il2CppObject* self, intptr_t source)) {
    auto* m = new Material();
    Material* src = object_cast<Material>(source);
    managed::bind_wrapper(m, self);
    if (src) {
        m->shader = src->shader;
        m->props = src->props;
        m->keywords = src->keywords;
        m->keywords_version = src->keywords_version;
        m->render_queue = src->render_queue;
        m->name = src->name;
        clone_material_pass_caches(*src, *m);
    }
}

RADICAL_ICALL("UnityEngine.Material::CreateWithString(UnityEngine.Material)", void, material_create_with_string,
              (Il2CppObject* self)) {
    // Material(string contents) is obsolete; Unity gives it the error shader.
    init_material(new Material(), self, nullptr);
}

RADICAL_ICALL("UnityEngine.Material::get_shader_Injected(System.IntPtr)", intptr_t, material_get_shader, (intptr_t self)) {
    auto* m = object_cast<Material>(self);
    return managed::return_object(m ? m->shader : nullptr);
}

RADICAL_ICALL("UnityEngine.Material::set_shader_Injected(System.IntPtr,System.IntPtr)", void, material_set_shader,
              (intptr_t self, intptr_t shader)) {
    if (auto* m = object_cast<Material>(self)) {
        m->shader = object_cast<Shader>(shader);
        m->apply_shader_defaults();
    }
}

RADICAL_ICALL("UnityEngine.Material::SetPass_Injected(System.IntPtr,System.Int32)", bool, material_set_pass,
              (intptr_t self, int32_t pass)) {
    return set_pass(object_cast<Material>(self), pass);
}

RADICAL_ICALL("UnityEngine.Material::SetFloatImpl_Injected(System.IntPtr,System.Int32,System.Single)", void,
              material_set_float, (intptr_t self, int32_t name, float v)) {
    if (auto* m = object_cast<Material>(self)) m->props.set_float(name, v);
}

RADICAL_ICALL("UnityEngine.Material::SetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)", void,
              material_set_color, (intptr_t self, int32_t name, const Color* c)) {
    if (auto* m = object_cast<Material>(self)) m->props.set_vector(name, &c->r);
}

RADICAL_ICALL("UnityEngine.Material::SetTextureImpl_Injected(System.IntPtr,System.Int32,System.IntPtr)", void,
              material_set_texture, (intptr_t self, int32_t name, intptr_t tex)) {
    if (auto* m = object_cast<Material>(self)) m->props.set_texture(name, object_cast<Texture>(tex));
}

RADICAL_ICALL("UnityEngine.Material::GetFloatImpl_Injected(System.IntPtr,System.Int32)", float, material_get_float,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return v ? v->as_float() : 0.0f;
}

RADICAL_ICALL("UnityEngine.Material::GetTextureImpl_Injected(System.IntPtr,System.Int32)", intptr_t, material_get_texture,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return managed::return_object(v ? v->texture() : nullptr);
}

RADICAL_ICALL("UnityEngine.Material::HasProperty_Injected(System.IntPtr,System.Int32)", bool, material_has_property,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    return m && m->shader && m->shader->data && m->shader->data->property(name);
}

RADICAL_ICALL("UnityEngine.Material::HasFloatImpl_Injected(System.IntPtr,System.Int32)", bool, material_has_float,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const ShaderProperty* p = m && m->shader && m->shader->data ? m->shader->data->property(name) : nullptr;
    return p && (p->type == 2 || p->type == 3);
}

RADICAL_ICALL("UnityEngine.Material::GetFirstPropertyNameIdByAttribute_Injected(System.IntPtr,UnityEngine.Rendering.ShaderPropertyFlags)",
              int32_t, material_first_property_by_attribute, (intptr_t self, int32_t flags)) {
    auto* m = object_cast<Material>(self);
    if (!m || !m->shader || !m->shader->data) return -1;
    for (const ShaderProperty& p : m->shader->data->properties)
        if (p.flags & uint32_t(flags)) return p.prop;
    return -1;
}

RADICAL_ICALL("UnityEngine.Material::CopyPropertiesFromMaterial_Injected(System.IntPtr,System.IntPtr)", void,
              material_copy_properties, (intptr_t self, intptr_t other)) {
    auto* m = object_cast<Material>(self);
    auto* o = object_cast<Material>(other);
    if (m && o) {
        m->props = o->props;
        m->keywords = o->keywords;
        m->touch_keywords();
    }
}

RADICAL_ICALL("UnityEngine.Material::ComputeCRC_Injected(System.IntPtr)", int32_t, material_compute_crc, (intptr_t self)) {
    auto* m = object_cast<Material>(self);
    return m ? m->compute_crc() : 0;
}

RADICAL_ICALL("UnityEngine.Material::GetShaderKeywords_Injected(System.IntPtr)", Il2CppArray*, material_get_keywords,
              (intptr_t self)) {
    auto* m = object_cast<Material>(self);
    size_t n = m ? m->keywords.size() : 0;
    Il2CppArray* a = il2cpp::il2cpp_array_new(string_class(), n);
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(a));
    for (size_t i = 0; i < n; i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(a), &slots[i],
                           reinterpret_cast<Il2CppObject*>(il2cpp::il2cpp_string_new(m->keywords[i].c_str())));
    return a;
}

RADICAL_ICALL("UnityEngine.Material::SetShaderKeywords_Injected(System.IntPtr,System.String[])", void, material_set_keywords,
              (intptr_t self, Il2CppArray* names)) {
    auto* m = object_cast<Material>(self);
    if (!m) return;
    m->keywords.clear();
    if (names) {
        auto** slots = static_cast<Il2CppString**>(managed::array_data(names));
        for (uint32_t i = 0; i < il2cpp::il2cpp_array_length(names); i++)
            if (slots[i]) m->keywords.push_back(managed::to_utf8(slots[i]));
    }
    m->touch_keywords();
}

RADICAL_ICALL("UnityEngine.Material::EnableKeyword_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              material_enable_keyword, (intptr_t self, ManagedSpanWrapper* kw)) {
    auto* m = object_cast<Material>(self);
    if (!m) return;
    std::string k = managed::to_utf8(kw);
    if (k.empty()) return;
    if (std::find(m->keywords.begin(), m->keywords.end(), k) == m->keywords.end()) {
        m->keywords.push_back(std::move(k));
        m->touch_keywords();
    }
}

RADICAL_ICALL("UnityEngine.Material::DisableKeyword_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              material_disable_keyword, (intptr_t self, ManagedSpanWrapper* kw)) {
    auto* m = object_cast<Material>(self);
    if (!m) return;
    std::string k = managed::to_utf8(kw);
    auto it = std::remove(m->keywords.begin(), m->keywords.end(), k);
    if (it != m->keywords.end()) {
        m->keywords.erase(it, m->keywords.end());
        m->touch_keywords();
    }
}

RADICAL_ICALL("UnityEngine.Material::IsKeywordEnabled_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", bool,
              material_is_keyword_enabled, (intptr_t self, ManagedSpanWrapper* kw)) {
    auto* m = object_cast<Material>(self);
    if (!m) return false;
    std::string k = managed::to_utf8(kw);
    return std::find(m->keywords.begin(), m->keywords.end(), k) != m->keywords.end();
}

RADICAL_ICALL("UnityEngine.Material::SetIntImpl_Injected(System.IntPtr,System.Int32,System.Int32)", void, material_set_int,
              (intptr_t self, int32_t name, int32_t v)) {
    if (auto* m = object_cast<Material>(self)) m->props.set_float(name, float(v));
}

RADICAL_ICALL("UnityEngine.Material::GetIntImpl_Injected(System.IntPtr,System.Int32)", int32_t, material_get_int,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return v ? int32_t(v->as_float()) : 0;
}

RADICAL_ICALL("UnityEngine.Material::GetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)", void,
              material_get_color, (intptr_t self, int32_t name, Color* ret)) {
    if (!ret) return;
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    if (v) v->copy_vec4(&ret->r);
    else *ret = {0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Material::SetMatrixImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&)", void,
              material_set_matrix, (intptr_t self, int32_t name, const Matrix4* mat)) {
    if (auto* m = object_cast<Material>(self); m && mat) m->props.set_matrix(name, mat->m);
}

RADICAL_ICALL("UnityEngine.Material::GetMatrixImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&)", void,
              material_get_matrix, (intptr_t self, int32_t name, Matrix4* ret)) {
    if (!ret) return;
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    if (v) v->copy_matrix(ret->m);
    else *ret = Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.Material::HasIntImpl_Injected(System.IntPtr,System.Int32)", bool, material_has_int,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const ShaderProperty* p = m && m->shader && m->shader->data ? m->shader->data->property(name) : nullptr;
    return p && (p->type == 2 || p->type == 3 || p->type == 5);
}

RADICAL_ICALL("UnityEngine.Material::HasTextureImpl_Injected(System.IntPtr,System.Int32)", bool, material_has_texture,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const ShaderProperty* p = m && m->shader && m->shader->data ? m->shader->data->property(name) : nullptr;
    return p && p->type == 4;
}

RADICAL_ICALL("UnityEngine.Material::HasVectorImpl_Injected(System.IntPtr,System.Int32)", bool, material_has_vector,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const ShaderProperty* p = m && m->shader && m->shader->data ? m->shader->data->property(name) : nullptr;
    return p && (p->type == 0 || p->type == 1);
}

RADICAL_ICALL("UnityEngine.Material::HasMatrixImpl_Injected(System.IntPtr,System.Int32)", bool, material_has_matrix,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return v && v->type() == PropValue::Type::Matrix;
}

RADICAL_ICALL("UnityEngine.Material::get_renderQueue_Injected(System.IntPtr)", int32_t, material_get_render_queue,
              (intptr_t self)) {
    auto* m = object_cast<Material>(self);
    return m ? m->queue() : 2000;
}

RADICAL_ICALL("UnityEngine.Material::set_renderQueue_Injected(System.IntPtr,System.Int32)", void, material_set_render_queue,
              (intptr_t self, int32_t q)) {
    if (auto* m = object_cast<Material>(self)) m->render_queue = q;
}

RADICAL_ICALL("UnityEngine.Material::get_rawRenderQueue_Injected(System.IntPtr)", int32_t, material_get_raw_render_queue,
              (intptr_t self)) {
    auto* m = object_cast<Material>(self);
    return m ? m->render_queue : -1;
}

RADICAL_ICALL("UnityEngine.Material::get_passCount_Injected(System.IntPtr)", int32_t, material_get_pass_count, (intptr_t self)) {
    auto* m = object_cast<Material>(self);
    const SubShader* sub = (m && m->shader && m->shader->data) ? m->shader->data->active() : nullptr;
    return sub ? int32_t(sub->passes.size()) : 0;
}

RADICAL_ICALL("UnityEngine.Material::GetTextureScaleAndOffsetImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Vector4&)",
              void, material_get_tex_st, (intptr_t self, int32_t name, Vector4* ret)) {
    if (!ret) return;
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    if (v) v->copy_st(&ret->x);
    else *ret = {1, 1, 0, 0};
}

RADICAL_ICALL("UnityEngine.Material::SetTextureOffsetImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Vector2&)", void,
              material_set_tex_offset, (intptr_t self, int32_t name, const Vector2* off)) {
    if (auto* m = object_cast<Material>(self); m && off) {
        float st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        if (const PropValue* v = m->props.find(name)) v->copy_st(st);
        st[2] = off->x;
        st[3] = off->y;
        m->props.set_texture_st(name, st);
    }
}

RADICAL_ICALL("UnityEngine.Material::SetTextureScaleImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Vector2&)", void,
              material_set_tex_scale, (intptr_t self, int32_t name, const Vector2* sc)) {
    if (auto* m = object_cast<Material>(self); m && sc) {
        float st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        if (const PropValue* v = m->props.find(name)) v->copy_st(st);
        st[0] = sc->x;
        st[1] = sc->y;
        m->props.set_texture_st(name, st);
    }
}

RADICAL_ICALL("UnityEngine.Material::GetDefaultMaterial_Injected()", intptr_t, material_get_default, ()) {
    return managed::return_object(default_sprite_material());
}

// Unity 2020 passes the managed receiver and object arguments directly. The constructors still
// bind the new native Material to the caller's wrapper, and object getters return that wrapper.
RADICAL_ICALL("UnityEngine.Material::CreateWithShader(UnityEngine.Material,UnityEngine.Shader)", void,
              material_create_with_shader_direct, (Il2CppObject* self, Il2CppObject* shader)) {
    material_create_with_shader(self, managed::cached_ptr(shader));
}

RADICAL_ICALL("UnityEngine.Material::CreateWithMaterial(UnityEngine.Material,UnityEngine.Material)", void,
              material_create_with_material_direct, (Il2CppObject* self, Il2CppObject* source)) {
    material_create_with_material(self, managed::cached_ptr(source));
}

RADICAL_ICALL("UnityEngine.Material::get_shader()", Il2CppObject*, material_get_shader_direct, (Il2CppObject* self)) {
    auto* m = object_cast<Material>(managed::cached_ptr(self));
    return managed::wrapper_of(m ? m->shader : nullptr);
}

RADICAL_ICALL("UnityEngine.Material::set_shader(UnityEngine.Shader)", void, material_set_shader_direct,
              (Il2CppObject* self, Il2CppObject* shader)) {
    material_set_shader(managed::cached_ptr(self), managed::cached_ptr(shader));
}

RADICAL_ICALL("UnityEngine.Material::HasProperty(System.Int32)", bool, material_has_property_direct,
              (Il2CppObject* self, int32_t name)) {
    return material_has_property(managed::cached_ptr(self), name);
}

RADICAL_ICALL("UnityEngine.Material::GetFirstPropertyNameIdByAttribute(UnityEngine.Rendering.ShaderPropertyFlags)",
              int32_t, material_first_property_by_attribute_direct, (Il2CppObject* self, int32_t flags)) {
    return material_first_property_by_attribute(managed::cached_ptr(self), flags);
}

RADICAL_ICALL("UnityEngine.Material::SetFloatImpl(System.Int32,System.Single)", void, material_set_float_direct,
              (Il2CppObject* self, int32_t name, float value)) {
    material_set_float(managed::cached_ptr(self), name, value);
}

RADICAL_ICALL("UnityEngine.Material::GetFloatImpl(System.Int32)", float, material_get_float_direct,
              (Il2CppObject* self, int32_t name)) {
    return material_get_float(managed::cached_ptr(self), name);
}

// Color and Matrix4x4 are still passed by reference in 2020, with a managed Material receiver.
RADICAL_ICALL("UnityEngine.Material::SetColorImpl_Injected(System.Int32,UnityEngine.Color&)", void,
              material_set_color_direct, (Il2CppObject* self, int32_t name, const Color* color)) {
    material_set_color(managed::cached_ptr(self), name, color);
}

RADICAL_ICALL("UnityEngine.Material::GetColorImpl_Injected(System.Int32,UnityEngine.Color&)", void,
              material_get_color_direct, (Il2CppObject* self, int32_t name, Color* ret)) {
    material_get_color(managed::cached_ptr(self), name, ret);
}

RADICAL_ICALL("UnityEngine.Material::SetMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)", void,
              material_set_matrix_direct, (Il2CppObject* self, int32_t name, const Matrix4* mat)) {
    material_set_matrix(managed::cached_ptr(self), name, mat);
}

RADICAL_ICALL("UnityEngine.Material::GetMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)", void,
              material_get_matrix_direct, (Il2CppObject* self, int32_t name, Matrix4* ret)) {
    material_get_matrix(managed::cached_ptr(self), name, ret);
}

RADICAL_ICALL("UnityEngine.Material::SetTextureImpl(System.Int32,UnityEngine.Texture)", void, material_set_texture_direct,
              (Il2CppObject* self, int32_t name, Il2CppObject* tex)) {
    material_set_texture(managed::cached_ptr(self), name, managed::cached_ptr(tex));
}

RADICAL_ICALL("UnityEngine.Material::GetTextureImpl(System.Int32)", Il2CppObject*, material_get_texture_direct,
              (Il2CppObject* self, int32_t name)) {
    auto* m = object_cast<Material>(managed::cached_ptr(self));
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return managed::wrapper_of(v ? v->texture() : nullptr);
}

// --- MaterialPropertyBlock ------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::CreateImpl()", intptr_t, mpb_create, ()) {
    auto* b = new MaterialPropertyBlock();
    std::lock_guard<platform::Mutex> lock(g_blocks_lock);
    blocks().insert(b);
    return reinterpret_cast<intptr_t>(b);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::DestroyImpl(System.IntPtr)", void, mpb_destroy, (intptr_t p)) {
    // Called from the finalizer thread; the block is only unlinked and freed.
    auto* b = reinterpret_cast<MaterialPropertyBlock*>(p);
    std::lock_guard<platform::Mutex> lock(g_blocks_lock);
    if (b && blocks().erase(b)) delete b;
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::Clear_Injected(System.IntPtr,System.Boolean)", void, mpb_clear,
              (intptr_t p, bool keep_memory)) {
    if (MaterialPropertyBlock* b = block(p)) b->props.clear();
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)", void,
              mpb_set_color, (intptr_t p, int32_t name, const Color* c)) {
    if (MaterialPropertyBlock* b = block(p)) b->props.set_vector(name, &c->r);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetVectorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Vector4&)", void,
              mpb_set_vector, (intptr_t p, int32_t name, const Vector4* v)) {
    if (MaterialPropertyBlock* b = block(p)) b->props.set_vector(name, &v->x);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetTextureImpl_Injected(System.IntPtr,System.Int32,System.IntPtr)", void,
              mpb_set_texture, (intptr_t p, int32_t name, intptr_t tex)) {
    if (MaterialPropertyBlock* b = block(p)) b->props.set_texture(name, object_cast<Texture>(tex));
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetVectorArrayImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)",
              void, mpb_set_vector_array, (intptr_t p, int32_t name, ManagedSpanWrapper* values, int32_t count)) {
    MaterialPropertyBlock* b = block(p);
    if (!b || !values || !values->begin) return;
    int32_t n = std::min(count, values->length);
    b->props.set_array(name, static_cast<const float*>(values->begin), size_t(n < 0 ? 0 : n) * 4);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetIntImpl_Injected(System.IntPtr,System.Int32,System.Int32)", void,
              mpb_set_int, (intptr_t p, int32_t name, int32_t v)) {
    if (MaterialPropertyBlock* b = block(p)) b->props.set_float(name, float(v));
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetFloatImpl_Injected(System.IntPtr,System.Int32,System.Single)", void,
              mpb_set_float, (intptr_t p, int32_t name, float v)) {
    if (MaterialPropertyBlock* b = block(p)) b->props.set_float(name, v);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetMatrixImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&)",
              void, mpb_set_matrix, (intptr_t p, int32_t name, const Matrix4* m)) {
    if (MaterialPropertyBlock* b = block(p); b && m) b->props.set_matrix(name, m->m);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetIntImpl_Injected(System.IntPtr,System.Int32)", int32_t, mpb_get_int,
              (intptr_t p, int32_t name)) {
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    return v ? int32_t(v->as_float()) : 0;
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetFloatImpl_Injected(System.IntPtr,System.Int32)", float, mpb_get_float,
              (intptr_t p, int32_t name)) {
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    return v ? v->as_float() : 0.0f;
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetVectorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Vector4&)",
              void, mpb_get_vector, (intptr_t p, int32_t name, Vector4* ret)) {
    if (!ret) return;
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    if (v) v->copy_vec4(&ret->x);
    else *ret = {0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)", void,
              mpb_get_color, (intptr_t p, int32_t name, Color* ret)) {
    if (!ret) return;
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    if (v) v->copy_vec4(&ret->r);
    else *ret = {0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetMatrixImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&)",
              void, mpb_get_matrix, (intptr_t p, int32_t name, Matrix4* ret)) {
    if (!ret) return;
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    if (v) v->copy_matrix(ret->m);
    else *ret = Matrix4::identity();
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetTextureImpl_Injected(System.IntPtr,System.Int32)", intptr_t,
              mpb_get_texture, (intptr_t p, int32_t name)) {
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    return managed::return_object(v ? v->texture() : nullptr);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasPropertyImpl_Injected(System.IntPtr,System.Int32)", bool,
              mpb_has_property, (intptr_t p, int32_t name)) {
    MaterialPropertyBlock* b = block(p);
    return b && b->props.find(name) != nullptr;
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasFloatImpl_Injected(System.IntPtr,System.Int32)", bool, mpb_has_float,
              (intptr_t p, int32_t name)) {
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    return v && (v->type() == PropValue::Type::Float || v->type() == PropValue::Type::Int);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasIntImpl_Injected(System.IntPtr,System.Int32)", bool, mpb_has_int,
              (intptr_t p, int32_t name)) {
    return mpb_has_float(p, name);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasTextureImpl_Injected(System.IntPtr,System.Int32)", bool, mpb_has_texture,
              (intptr_t p, int32_t name)) {
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    return v && v->type() == PropValue::Type::Texture;
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasVectorImpl_Injected(System.IntPtr,System.Int32)", bool, mpb_has_vector,
              (intptr_t p, int32_t name)) {
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    return v && v->type() == PropValue::Type::Vector;
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasMatrixImpl_Injected(System.IntPtr,System.Int32)", bool, mpb_has_matrix,
              (intptr_t p, int32_t name)) {
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    return v && v->type() == PropValue::Type::Matrix;
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::get_isEmpty_Injected(System.IntPtr)", bool, mpb_is_empty, (intptr_t p)) {
    MaterialPropertyBlock* b = block(p);
    return !b || b->props.empty();
}

namespace radical::render {
// For the renderer's DrawMesh binding: the block behind a managed m_Ptr, or null.
MaterialPropertyBlock* property_block(intptr_t p) { return block(p); }

void for_each_property_block_texture(void (*f)(Texture*, void*), void* ctx) {
    std::lock_guard<platform::Mutex> lock(g_blocks_lock);
    for (MaterialPropertyBlock* b : blocks())
        for (const auto& [id, v] : b->props.all())
            if (Texture* t = v.texture()) f(t, ctx);
}

MaterialPropertyBlock* create_property_block_for_test() {
    return reinterpret_cast<MaterialPropertyBlock*>(mpb_create());
}

void destroy_property_block_for_test(MaterialPropertyBlock* b) { mpb_destroy(reinterpret_cast<intptr_t>(b)); }

void forget_texture_in_property_blocks(const Texture* t) {
    std::lock_guard<platform::Mutex> lock(g_blocks_lock);
    for (MaterialPropertyBlock* b : blocks()) b->props.forget_texture(t);
}

void forget_textures_in_property_blocks(const std::vector<const Texture*>& sorted) {
    if (sorted.empty()) return;
    std::lock_guard<platform::Mutex> lock(g_blocks_lock);
    for (MaterialPropertyBlock* b : blocks()) b->props.forget_textures(sorted);
}
}  // namespace radical::render
