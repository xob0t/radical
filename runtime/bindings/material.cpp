// Icalls of Material and MaterialPropertyBlock.
#include <algorithm>
#include <cstring>

#include "bindings/direct.h"
#include "bindings/marshal.h"
#include "core/log.h"
#include "core/native_handle_table.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;
using bindings::string_class;
using managed::ManagedSpanWrapper;

namespace {

// Live blocks. DestroyImpl can run on the finalizer thread while main-thread icalls use a
// MaterialPropertyBlock*, so deletion is deferred to flush_graveyard() via NativeHandleTable.
NativeHandleTable<MaterialPropertyBlock>& mpb_table() {
    return NativeHandleTable<MaterialPropertyBlock>::global();
}

MaterialPropertyBlock* block(intptr_t p) { return mpb_table().lookup(p); }

void init_material(Material* m, Il2CppObject* self, Shader* shader) {
    managed::bind_wrapper(m, self);
    m->shader = shader;
    if (shader) m->name = shader->name;
    m->apply_shader_defaults();
}

// If `id` is `<base>_ST`, returns property_id("<base>"), otherwise 0.
int32_t st_base_prop(int32_t id) {
    const std::string& n = property_name(id);
    if (n.size() > 3 && n.compare(n.size() - 3, 3, "_ST") == 0)
        return property_id(std::string_view(n.data(), n.size() - 3));
    return 0;
}

bool material_has_texture_prop(const Material* m, int32_t id) {
    if (!m) return false;
    const PropValue* v = m->props.find(id);
    return v && v->type() == PropValue::Type::Texture;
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
        m->enable_instancing = src->enable_instancing;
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
        note_anim_target_write(m, AnimWriteDomain::Material, false);
    }
}

RADICAL_ICALL("UnityEngine.Material::SetPass_Injected(System.IntPtr,System.Int32)", bool, material_set_pass,
              (intptr_t self, int32_t pass)) {
    return set_pass(object_cast<Material>(self), pass);
}

RADICAL_ICALL("UnityEngine.Material::SetFloatImpl_Injected(System.IntPtr,System.Int32,System.Single)", void,
              material_set_float, (intptr_t self, int32_t name, float v)) {
    if (auto* m = object_cast<Material>(self)) {
        m->props.set_float(name, v);
        note_anim_target_write(m, AnimWriteDomain::Material, false);
    }
}

RADICAL_ICALL("UnityEngine.Material::SetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)", void,
              material_set_color, (intptr_t self, int32_t name, const Color* c)) {
    if (auto* m = object_cast<Material>(self); m && c) {
        if (int32_t base = st_base_prop(name); base != 0) {
            const bool is_tex = material_has_texture_prop(m, base) ||
                                (m->shader && m->shader->data && m->shader->data->property(base) &&
                                 m->shader->data->property(base)->type == 4);
            if (is_tex) {
                m->props.set_texture_st(base, &c->r);
                note_anim_target_write(m, AnimWriteDomain::Material, false);
                return;
            }
        }
        m->props.set_vector(name, &c->r);
        note_anim_target_write(m, AnimWriteDomain::Material, false);
    }
}

RADICAL_ICALL("UnityEngine.Material::SetTextureImpl_Injected(System.IntPtr,System.Int32,System.IntPtr)", void,
              material_set_texture, (intptr_t self, int32_t name, intptr_t tex)) {
    if (auto* m = object_cast<Material>(self)) {
        Texture* t = object_cast<Texture>(tex);
        m->props.set_texture(name, t);
        note_anim_target_write(m, AnimWriteDomain::Material, false);
        if (t) player::note_post_start_prewarm_dirty(m);
    }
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
    if (!m) return false;
    if (m->props.find(name)) return true;
    if (int32_t base = st_base_prop(name); base != 0 && material_has_texture_prop(m, base)) return true;
    return false;
}

RADICAL_ICALL("UnityEngine.Material::HasFloatImpl_Injected(System.IntPtr,System.Int32)", bool, material_has_float,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return v && v->type() == PropValue::Type::Float;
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
        if (o->shader && o->shader->data) {
            PropertySheet copied;
            for (const auto& [id, val] : o->props.all()) {
                if (o->shader->data->property(id)) copied.set_value(id, val);
            }
            m->props = std::move(copied);
        } else {
            m->props = o->props;
        }
        m->render_queue = o->render_queue;
        m->keywords = o->keywords;
        m->touch_keywords();
        note_anim_target_write(m, AnimWriteDomain::Material, false);
        player::note_post_start_prewarm_dirty(m);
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
    if (std::find(m->keywords.begin(), m->keywords.end(), k) == m->keywords.end()) return false;
    if (m->shader && m->shader->data && m->shader->data->ok && m->shader->data->has_keyword_space) {
        const auto& space = m->shader->data->keyword_names;
        return std::find(space.begin(), space.end(), k) != space.end();
    }
    return true;
}

RADICAL_ICALL("UnityEngine.Material::SetIntImpl_Injected(System.IntPtr,System.Int32,System.Int32)", void, material_set_int,
              (intptr_t self, int32_t name, int32_t v)) {
    if (auto* m = object_cast<Material>(self)) {
        m->props.set_int(name, v);
        note_anim_target_write(m, AnimWriteDomain::Material, false);
    }
}

RADICAL_ICALL("UnityEngine.Material::GetIntImpl_Injected(System.IntPtr,System.Int32)", int32_t, material_get_int,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return v ? v->as_int() : 0;
}

RADICAL_ICALL("UnityEngine.Material::GetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)", void,
              material_get_color, (intptr_t self, int32_t name, Color* ret)) {
    if (!ret) return;
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    if (v) {
        v->copy_vec4(&ret->r);
        return;
    }
    if (m) {
        if (int32_t base = st_base_prop(name); base != 0) {
            if (const PropValue* bv = m->props.find(base); bv && bv->type() == PropValue::Type::Texture) {
                bv->copy_st(&ret->r);
                return;
            }
        }
    }
    *ret = {0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Material::SetMatrixImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&)", void,
              material_set_matrix, (intptr_t self, int32_t name, const Matrix4* mat)) {
    if (auto* m = object_cast<Material>(self); m && mat) {
        m->props.set_matrix(name, mat->m);
        note_anim_target_write(m, AnimWriteDomain::Material, false);
    }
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
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return v && v->type() == PropValue::Type::Int;
}

RADICAL_ICALL("UnityEngine.Material::HasTextureImpl_Injected(System.IntPtr,System.Int32)", bool, material_has_texture,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return v && v->type() == PropValue::Type::Texture;
}

RADICAL_ICALL("UnityEngine.Material::HasVectorImpl_Injected(System.IntPtr,System.Int32)", bool, material_has_vector,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    if (!m) return false;
    const PropValue* v = m->props.find(name);
    if (v && v->type() == PropValue::Type::Vector) return true;
    if (int32_t base = st_base_prop(name); base != 0 && material_has_texture_prop(m, base)) return true;
    return false;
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
        note_anim_target_write(m, AnimWriteDomain::Material, false);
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
        note_anim_target_write(m, AnimWriteDomain::Material, false);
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

RADICAL_DIRECT_SET_OBJ("UnityEngine.Material::set_shader(UnityEngine.Shader)", material_set_shader_direct,
                       material_set_shader)
RADICAL_DIRECT_CALL1("UnityEngine.Material::HasProperty(System.Int32)", bool, material_has_property_direct,
                     material_has_property, int32_t)
RADICAL_DIRECT_CALL1("UnityEngine.Material::GetFirstPropertyNameIdByAttribute(UnityEngine.Rendering.ShaderPropertyFlags)",
                     int32_t, material_first_property_by_attribute_direct, material_first_property_by_attribute, int32_t)
RADICAL_DIRECT_VOID2("UnityEngine.Material::SetFloatImpl(System.Int32,System.Single)", material_set_float_direct,
                     material_set_float, int32_t, float)
RADICAL_DIRECT_CALL1("UnityEngine.Material::GetFloatImpl(System.Int32)", float, material_get_float_direct,
                     material_get_float, int32_t)

// Color and Matrix4x4 are still passed by reference in 2020, with a managed Material receiver.
RADICAL_DIRECT_VOID2("UnityEngine.Material::SetColorImpl_Injected(System.Int32,UnityEngine.Color&)",
                     material_set_color_direct, material_set_color, int32_t, const Color*)
RADICAL_DIRECT_VOID2("UnityEngine.Material::GetColorImpl_Injected(System.Int32,UnityEngine.Color&)",
                     material_get_color_direct, material_get_color, int32_t, Color*)
RADICAL_DIRECT_VOID2("UnityEngine.Material::SetMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)",
                     material_set_matrix_direct, material_set_matrix, int32_t, const Matrix4*)
RADICAL_DIRECT_VOID2("UnityEngine.Material::GetMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)",
                     material_get_matrix_direct, material_get_matrix, int32_t, Matrix4*)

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

static ManagedSpanWrapper material_string_span(Il2CppString* s) {
    if (!s) return {};
    return {il2cpp::il2cpp_string_chars(s), il2cpp::il2cpp_string_length(s)};
}

RADICAL_ICALL("UnityEngine.Material::EnableKeyword(System.String)", void, material_enable_keyword_direct,
              (Il2CppObject* self, Il2CppString* kw)) {
    auto span = material_string_span(kw);
    material_enable_keyword(managed::cached_ptr(self), &span);
}

RADICAL_ICALL("UnityEngine.Material::DisableKeyword(System.String)", void, material_disable_keyword_direct,
              (Il2CppObject* self, Il2CppString* kw)) {
    auto span = material_string_span(kw);
    material_disable_keyword(managed::cached_ptr(self), &span);
}

RADICAL_ICALL("UnityEngine.Material::IsKeywordEnabled(System.String)", bool, material_is_keyword_enabled_direct,
              (Il2CppObject* self, Il2CppString* kw)) {
    auto span = material_string_span(kw);
    return material_is_keyword_enabled(managed::cached_ptr(self), &span);
}

RADICAL_DIRECT_CALL0("UnityEngine.Material::GetShaderKeywords()", Il2CppArray*, material_get_keywords_direct,
                     material_get_keywords)
RADICAL_DIRECT_VOID1("UnityEngine.Material::SetShaderKeywords(System.String[])", material_set_keywords_direct,
                     material_set_keywords, Il2CppArray*)
RADICAL_DIRECT_SET_OBJ("UnityEngine.Material::CopyPropertiesFromMaterial(UnityEngine.Material)",
                       material_copy_properties_direct, material_copy_properties)
RADICAL_DIRECT_CALL1("UnityEngine.Material::SetPass(System.Int32)", bool, material_set_pass_direct, material_set_pass,
                     int32_t)
RADICAL_DIRECT_GET("UnityEngine.Material::get_passCount()", int32_t, material_get_pass_count_direct,
                   material_get_pass_count)
RADICAL_DIRECT_PROP("UnityEngine.Material", renderQueue, int32_t, "System.Int32", material_get_render_queue,
                    material_set_render_queue)
RADICAL_DIRECT_VOID2("UnityEngine.Material::GetTextureScaleAndOffsetImpl_Injected(System.Int32,UnityEngine.Vector4&)",
                     material_get_tex_st_direct, material_get_tex_st, int32_t, Vector4*)
RADICAL_DIRECT_VOID2("UnityEngine.Material::SetTextureOffsetImpl_Injected(System.Int32,UnityEngine.Vector2&)",
                     material_set_tex_offset_direct, material_set_tex_offset, int32_t, const Vector2*)
RADICAL_DIRECT_VOID2("UnityEngine.Material::SetTextureScaleImpl_Injected(System.Int32,UnityEngine.Vector2&)",
                     material_set_tex_scale_direct, material_set_tex_scale, int32_t, const Vector2*)

RADICAL_ICALL("UnityEngine.Material::set_enableInstancing(System.Boolean)", void, material_set_enable_instancing_direct,
              (Il2CppObject* self, bool value)) {
    if (auto* m = object_cast<Material>(managed::cached_ptr(self))) m->enable_instancing = value;
}

namespace {

int32_t material_vec4_array_count(Il2CppObject* self, int32_t name) {
    auto* m = object_cast<Material>(managed::cached_ptr(self));
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return (v && v->type() == PropValue::Type::Array) ? int32_t(v->array_size() / 4) : 0;
}

void material_set_vec4_array(Il2CppObject* self, int32_t name, Il2CppArray* values, int32_t count) {
    auto* m = object_cast<Material>(managed::cached_ptr(self));
    if (!m || !values || count <= 0) return;
    const int32_t len = int32_t(il2cpp::il2cpp_array_length(values));
    const int32_t n = std::min(count, len);
    if (n <= 0) return;
    m->props.set_array(name, static_cast<const float*>(managed::array_data(values)), size_t(n) * 4);
    note_anim_target_write(m, AnimWriteDomain::Material, false);
}

Il2CppArray* material_get_vec4_array(Il2CppObject* self, int32_t name, Il2CppClass* elem_cls) {
    auto* m = object_cast<Material>(managed::cached_ptr(self));
    const PropValue* v = m ? m->props.find(name) : nullptr;
    if (!v || v->type() != PropValue::Type::Array || !elem_cls) return nullptr;
    const size_t n = v->array_size() / 4;
    if (n == 0) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem_cls, n);
    if (arr) std::memcpy(managed::array_data(arr), v->array_data(), n * 4 * sizeof(float));
    return arr;
}

}  // namespace

// Float arrays are stored padded to 4 floats per element ([f, 0, 0, 0]) in PropValue::Type::Array so
// shader constant-buffer packing (pack_param, which strides scalar/vector array elements by 4 floats)
// and managed GetFloatArrayImpl both observe the exact elements.
RADICAL_ICALL("UnityEngine.Material::SetFloatArrayImpl(System.Int32,System.Single[],System.Int32)", void,
              material_set_float_array_direct,
              (Il2CppObject* self, int32_t name, Il2CppArray* values, int32_t count)) {
    auto* m = object_cast<Material>(managed::cached_ptr(self));
    if (!m || !values || count <= 0) return;
    const int32_t len = int32_t(il2cpp::il2cpp_array_length(values));
    const int32_t n = std::min(count, len);
    if (n <= 0) return;
    const auto* src = static_cast<const float*>(managed::array_data(values));
    float stack_buf[64 * 4];
    std::vector<float> heap_buf;
    float* dst = n <= 64 ? stack_buf : (heap_buf.resize(size_t(n) * 4), heap_buf.data());
    for (int32_t i = 0; i < n; ++i) {
        dst[i * 4 + 0] = src[i];
        dst[i * 4 + 1] = 0.0f;
        dst[i * 4 + 2] = 0.0f;
        dst[i * 4 + 3] = 0.0f;
    }
    m->props.set_array(name, dst, size_t(n) * 4);
    note_anim_target_write(m, AnimWriteDomain::Material, false);
}

RADICAL_ICALL("UnityEngine.Material::GetFloatArrayCountImpl(System.Int32)", int32_t,
              material_get_float_array_count_direct, (Il2CppObject* self, int32_t name)) {
    return material_vec4_array_count(self, name);
}

RADICAL_ICALL("UnityEngine.Material::GetFloatArrayImpl(System.Int32)", Il2CppArray*,
              material_get_float_array_direct, (Il2CppObject* self, int32_t name)) {
    static Il2CppClass* f32_cls = managed::find_class("System", "Single");
    auto* m = object_cast<Material>(managed::cached_ptr(self));
    const PropValue* v = m ? m->props.find(name) : nullptr;
    if (!v || v->type() != PropValue::Type::Array || !f32_cls) return nullptr;
    const size_t n = v->array_size() / 4;
    if (n == 0) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(f32_cls, n);
    if (!arr) return nullptr;
    const float* src = v->array_data();
    auto* dst = static_cast<float*>(managed::array_data(arr));
    for (size_t i = 0; i < n; ++i) dst[i] = src[i * 4];
    return arr;
}

RADICAL_ICALL("UnityEngine.Material::SetVectorArrayImpl(System.Int32,UnityEngine.Vector4[],System.Int32)", void,
              material_set_vector_array_direct,
              (Il2CppObject* self, int32_t name, Il2CppArray* values, int32_t count)) {
    material_set_vec4_array(self, name, values, count);
}

RADICAL_ICALL("UnityEngine.Material::GetVectorArrayCountImpl(System.Int32)", int32_t,
              material_get_vector_array_count_direct, (Il2CppObject* self, int32_t name)) {
    return material_vec4_array_count(self, name);
}

RADICAL_ICALL("UnityEngine.Material::GetVectorArrayImpl(System.Int32)", Il2CppArray*,
              material_get_vector_array_direct, (Il2CppObject* self, int32_t name)) {
    static Il2CppClass* v4_cls = managed::find_class("UnityEngine", "Vector4");
    return material_get_vec4_array(self, name, v4_cls);
}

RADICAL_ICALL("UnityEngine.Material::SetColorArrayImpl(System.Int32,UnityEngine.Color[],System.Int32)", void,
              material_set_color_array_direct,
              (Il2CppObject* self, int32_t name, Il2CppArray* values, int32_t count)) {
    material_set_vec4_array(self, name, values, count);
}

RADICAL_ICALL("UnityEngine.Material::GetColorArrayCountImpl(System.Int32)", int32_t,
              material_get_color_array_count_direct, (Il2CppObject* self, int32_t name)) {
    return material_vec4_array_count(self, name);
}

RADICAL_ICALL("UnityEngine.Material::GetColorArrayImpl(System.Int32)", Il2CppArray*,
              material_get_color_array_direct, (Il2CppObject* self, int32_t name)) {
    static Il2CppClass* col_cls = managed::find_class("UnityEngine", "Color");
    return material_get_vec4_array(self, name, col_cls);
}

RADICAL_ICALL("UnityEngine.Material::SetMatrixArrayImpl(System.Int32,UnityEngine.Matrix4x4[],System.Int32)", void,
              material_set_matrix_array_direct,
              (Il2CppObject* self, int32_t name, Il2CppArray* values, int32_t count)) {
    auto* m = object_cast<Material>(managed::cached_ptr(self));
    if (!m || !values || count <= 0) return;
    const int32_t len = int32_t(il2cpp::il2cpp_array_length(values));
    const int32_t n = std::min(count, len);
    if (n <= 0) return;
    m->props.set_array(name, static_cast<const float*>(managed::array_data(values)), size_t(n) * 16);
    note_anim_target_write(m, AnimWriteDomain::Material, false);
}

RADICAL_ICALL("UnityEngine.Material::SetBufferImpl(System.Int32,UnityEngine.ComputeBuffer)", void,
              material_set_buffer_direct, (Il2CppObject* /*self*/, int32_t /*name*/, Il2CppObject* /*value*/)) {}

RADICAL_ICALL("UnityEngine.Material::SetConstantBufferImpl(System.Int32,UnityEngine.ComputeBuffer,System.Int32,System.Int32)",
              void, material_set_constant_buffer_direct,
              (Il2CppObject* /*self*/, int32_t /*name*/, Il2CppObject* /*value*/, int32_t /*offset*/, int32_t /*size*/)) {}

// --- MaterialPropertyBlock ------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::CreateImpl()", intptr_t, mpb_create, ()) {
    return mpb_table().create();
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::DestroyImpl(System.IntPtr)", void, mpb_destroy, (intptr_t p)) {
    // May run on the finalizer thread: unregisters immediately and defers deletion to flush_graveyard().
    mpb_table().destroy(p);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::Clear_Injected(System.IntPtr,System.Boolean)", void, mpb_clear,
              (intptr_t p, bool keep_memory)) {
    if (MaterialPropertyBlock* b = block(p)) b->props.clear();
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)", void,
              mpb_set_color, (intptr_t p, int32_t name, const Color* c)) {
    if (MaterialPropertyBlock* b = block(p); b && c) b->props.set_vector(name, &c->r);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetVectorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Vector4&)", void,
              mpb_set_vector, (intptr_t p, int32_t name, const Vector4* v)) {
    if (MaterialPropertyBlock* b = block(p); b && v) b->props.set_vector(name, &v->x);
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
    if (MaterialPropertyBlock* b = block(p)) b->props.set_int(name, v);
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
    return v ? v->as_int() : 0;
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
    return v && v->type() == PropValue::Type::Float;
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasIntImpl_Injected(System.IntPtr,System.Int32)", bool, mpb_has_int,
              (intptr_t p, int32_t name)) {
    MaterialPropertyBlock* b = block(p);
    const PropValue* v = b ? b->props.find(name) : nullptr;
    return v && v->type() == PropValue::Type::Int;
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

// Unity 2020 passes the managed MaterialPropertyBlock wrapper directly (plain System.Object storing
// its native handle in m_Ptr, like RectOffset and AnimationCurve).
static intptr_t mpb_m_ptr(Il2CppObject* self) {
    intptr_t ptr = 0;
    managed::instance_field(self, "m_Ptr", &ptr);
    return ptr;
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::Clear(System.Boolean)", void, mpb_clear_direct,
              (Il2CppObject* self, bool keep_memory)) {
    mpb_clear(mpb_m_ptr(self), keep_memory);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::get_isEmpty()", bool, mpb_is_empty_direct, (Il2CppObject* self)) {
    return mpb_is_empty(mpb_m_ptr(self));
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetFloatImpl(System.Int32,System.Single)", void, mpb_set_float_direct,
              (Il2CppObject* self, int32_t name, float v)) {
    mpb_set_float(mpb_m_ptr(self), name, v);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetFloatImpl(System.Int32)", float, mpb_get_float_direct,
              (Il2CppObject* self, int32_t name)) {
    return mpb_get_float(mpb_m_ptr(self), name);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetIntImpl(System.Int32,System.Int32)", void, mpb_set_int_direct,
              (Il2CppObject* self, int32_t name, int32_t v)) {
    mpb_set_int(mpb_m_ptr(self), name, v);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetIntImpl(System.Int32)", int32_t, mpb_get_int_direct,
              (Il2CppObject* self, int32_t name)) {
    return mpb_get_int(mpb_m_ptr(self), name);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetColorImpl_Injected(System.Int32,UnityEngine.Color&)", void,
              mpb_set_color_direct, (Il2CppObject* self, int32_t name, const Color* c)) {
    mpb_set_color(mpb_m_ptr(self), name, c);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetColorImpl_Injected(System.Int32,UnityEngine.Color&)", void,
              mpb_get_color_direct, (Il2CppObject* self, int32_t name, Color* ret)) {
    mpb_get_color(mpb_m_ptr(self), name, ret);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetVectorImpl_Injected(System.Int32,UnityEngine.Vector4&)", void,
              mpb_set_vector_direct, (Il2CppObject* self, int32_t name, const Vector4* v)) {
    mpb_set_vector(mpb_m_ptr(self), name, v);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetVectorImpl_Injected(System.Int32,UnityEngine.Vector4&)", void,
              mpb_get_vector_direct, (Il2CppObject* self, int32_t name, Vector4* ret)) {
    mpb_get_vector(mpb_m_ptr(self), name, ret);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)", void,
              mpb_set_matrix_direct, (Il2CppObject* self, int32_t name, const Matrix4* m)) {
    mpb_set_matrix(mpb_m_ptr(self), name, m);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)", void,
              mpb_get_matrix_direct, (Il2CppObject* self, int32_t name, Matrix4* ret)) {
    mpb_get_matrix(mpb_m_ptr(self), name, ret);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetTextureImpl(System.Int32,UnityEngine.Texture)", void,
              mpb_set_texture_direct, (Il2CppObject* self, int32_t name, Il2CppObject* tex)) {
    mpb_set_texture(mpb_m_ptr(self), name, managed::cached_ptr(tex));
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::GetTextureImpl(System.Int32)", Il2CppObject*,
              mpb_get_texture_direct, (Il2CppObject* self, int32_t name)) {
    MaterialPropertyBlock* b = block(mpb_m_ptr(self));
    const PropValue* v = b ? b->props.find(name) : nullptr;
    return managed::wrapper_of(v ? v->texture() : nullptr);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::SetVectorArrayImpl(System.Int32,UnityEngine.Vector4[],System.Int32)",
              void, mpb_set_vector_array_direct,
              (Il2CppObject* self, int32_t name, Il2CppArray* values, int32_t count)) {
    if (!values) return;
    ManagedSpanWrapper span{managed::array_data(values), int32_t(il2cpp::il2cpp_array_length(values))};
    mpb_set_vector_array(mpb_m_ptr(self), name, &span, count);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasPropertyImpl(System.Int32)", bool, mpb_has_property_direct,
              (Il2CppObject* self, int32_t name)) {
    return mpb_has_property(mpb_m_ptr(self), name);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasFloatImpl(System.Int32)", bool, mpb_has_float_direct,
              (Il2CppObject* self, int32_t name)) {
    return mpb_has_float(mpb_m_ptr(self), name);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasIntImpl(System.Int32)", bool, mpb_has_int_direct,
              (Il2CppObject* self, int32_t name)) {
    return mpb_has_int(mpb_m_ptr(self), name);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasTextureImpl(System.Int32)", bool, mpb_has_texture_direct,
              (Il2CppObject* self, int32_t name)) {
    return mpb_has_texture(mpb_m_ptr(self), name);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasVectorImpl(System.Int32)", bool, mpb_has_vector_direct,
              (Il2CppObject* self, int32_t name)) {
    return mpb_has_vector(mpb_m_ptr(self), name);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::HasMatrixImpl(System.Int32)", bool, mpb_has_matrix_direct,
              (Il2CppObject* self, int32_t name)) {
    return mpb_has_matrix(mpb_m_ptr(self), name);
}

namespace radical::render {
// For the renderer's DrawMesh binding: the block behind a managed m_Ptr, or null.
MaterialPropertyBlock* property_block(intptr_t p) { return block(p); }

// For Unity 2020 direct icalls (Renderer.Internal_SetPropertyBlock, etc.) taking a managed wrapper.
intptr_t property_block_m_ptr(Il2CppObject* self) { return mpb_m_ptr(self); }

void for_each_property_block_texture(void (*f)(Texture*, void*), void* ctx) {
    mpb_table().for_each_live([&](MaterialPropertyBlock* b) {
        for (const auto& [id, v] : b->props.all())
            if (Texture* t = v.texture()) f(t, ctx);
    });
}

MaterialPropertyBlock* create_property_block_for_test() {
    return mpb_table().lookup(mpb_create());
}

void destroy_property_block_for_test(MaterialPropertyBlock* b) { mpb_table().destroy_by_ptr(b); }

size_t property_block_live_count_for_test() { return mpb_table().live_count(); }

size_t property_block_graveyard_size_for_test() { return mpb_table().graveyard_size(); }

void forget_texture_in_property_blocks(const Texture* t) {
    mpb_table().for_each_live([t](MaterialPropertyBlock* b) { b->props.forget_texture(t); });
}

void forget_textures_in_property_blocks(const std::vector<const Texture*>& sorted) {
    if (sorted.empty()) return;
    mpb_table().for_each_live([&sorted](MaterialPropertyBlock* b) { b->props.forget_textures(sorted); });
}
}  // namespace radical::render
