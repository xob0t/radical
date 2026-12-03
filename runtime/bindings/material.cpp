// Icalls of Material and MaterialPropertyBlock.
#include <cstring>
#include <mutex>
#include <unordered_set>

#include "core/log.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;
using managed::ManagedSpanWrapper;

namespace {

// Live blocks. DestroyImpl runs on the finalizer thread, so the set is locked.
std::mutex g_blocks_lock;
std::unordered_set<MaterialPropertyBlock*>& blocks() {
    static std::unordered_set<MaterialPropertyBlock*> s;
    return s;
}

MaterialPropertyBlock* block(intptr_t p) {
    auto* b = reinterpret_cast<MaterialPropertyBlock*>(p);
    std::lock_guard<std::mutex> lock(g_blocks_lock);
    return b && blocks().count(b) ? b : nullptr;
}

void init_material(Material* m, Il2CppObject* self, Shader* shader) {
    managed::bind_wrapper(m, self);
    m->shader = shader;
    if (shader) m->name = shader->name;
    m->apply_shader_defaults();
}

Il2CppClass* string_class() {
    static Il2CppClass* k = managed::find_class("System", "String");
    return k;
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
        m->render_queue = src->render_queue;
        m->name = src->name;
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
    return v ? v->v[0] : 0.0f;
}

RADICAL_ICALL("UnityEngine.Material::GetTextureImpl_Injected(System.IntPtr,System.Int32)", intptr_t, material_get_texture,
              (intptr_t self, int32_t name)) {
    auto* m = object_cast<Material>(self);
    const PropValue* v = m ? m->props.find(name) : nullptr;
    return managed::return_object(v && v->type == PropValue::Type::Texture ? v->texture : nullptr);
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
    }
}

RADICAL_ICALL("UnityEngine.Material::ComputeCRC_Injected(System.IntPtr)", int32_t, material_compute_crc, (intptr_t self)) {
    auto* m = object_cast<Material>(self);
    if (!m) return 0;
    uint32_t h = 2166136261u;
    auto mix = [&](const void* p, size_t n) {
        for (size_t i = 0; i < n; i++) h = (h ^ static_cast<const uint8_t*>(p)[i]) * 16777619u;
    };
    mix(&m->shader, sizeof m->shader);
    for (auto& p : m->props.all()) {
        mix(&p.first, 4);
        mix(p.second.v, sizeof p.second.v);
        mix(&p.second.texture, sizeof p.second.texture);
    }
    return int32_t(h);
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
    if (!names) return;
    auto** slots = static_cast<Il2CppString**>(managed::array_data(names));
    for (uint32_t i = 0; i < il2cpp::il2cpp_array_length(names); i++)
        if (slots[i]) m->keywords.push_back(managed::to_utf8(slots[i]));
}

// --- MaterialPropertyBlock ------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::CreateImpl()", intptr_t, mpb_create, ()) {
    auto* b = new MaterialPropertyBlock();
    std::lock_guard<std::mutex> lock(g_blocks_lock);
    blocks().insert(b);
    return reinterpret_cast<intptr_t>(b);
}

RADICAL_ICALL("UnityEngine.MaterialPropertyBlock::DestroyImpl(System.IntPtr)", void, mpb_destroy, (intptr_t p)) {
    // Called from the finalizer thread; the block is only unlinked and freed.
    auto* b = reinterpret_cast<MaterialPropertyBlock*>(p);
    std::lock_guard<std::mutex> lock(g_blocks_lock);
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

namespace radical::render {
// For the renderer's DrawMesh binding: the block behind a managed m_Ptr, or null.
MaterialPropertyBlock* property_block(intptr_t p) { return block(p); }

void for_each_property_block_texture(void (*f)(Texture*, void*), void* ctx) {
    std::lock_guard<std::mutex> lock(g_blocks_lock);
    for (MaterialPropertyBlock* b : blocks())
        for (const auto& [id, v] : b->props.all())
            if (v.type == PropValue::Type::Texture && v.texture) f(v.texture, ctx);
}

MaterialPropertyBlock* create_property_block_for_test() {
    return reinterpret_cast<MaterialPropertyBlock*>(mpb_create());
}

void destroy_property_block_for_test(MaterialPropertyBlock* b) { mpb_destroy(reinterpret_cast<intptr_t>(b)); }

void forget_texture_in_property_blocks(const Texture* t) {
    std::lock_guard<std::mutex> lock(g_blocks_lock);
    for (MaterialPropertyBlock* b : blocks()) b->props.forget_texture(t);
}
}  // namespace radical::render
