// Shader and Material objects: loading from data, Shader.Find, shader defaults.
#include <algorithm>
#include <cstring>

#include "assets/assets.h"
#include "core/log.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"

namespace radical::render {

static void detach_shader(Shader* s) {
    for (Object* o : objects_of_class_raw(ClassID::Material)) {
        auto* m = static_cast<Material*>(o);
        if (m->shader == s) m->shader = nullptr;
    }
}

void Shader::on_retire() { detach_shader(this); }

Shader::~Shader() {
    begin_destroy();
    if (!retired_) detach_shader(this);
}

void Material::on_retire() { forget_material(this); }

Material::~Material() {
    begin_destroy();
    if (!retired_) forget_material(this);
}

void Material::apply_shader_defaults() {
    if (!shader || !shader->data) return;
    for (const ShaderProperty& p : shader->data->properties) {
        if (props.find(p.prop)) continue;
        switch (p.type) {
            case 0: case 1: props.set_vector(p.prop, p.def); break;   // Color, Vector
            case 2: case 3: case 5: props.set_float(p.prop, p.def[0]); break;  // Float, Range, Int
            case 4: {
                const float st[4] = {1, 1, 0, 0};
                props.set_texture_st(p.prop, st);
                break;
            }
        }
    }
}

int Material::queue() const {
    if (render_queue >= 0) return render_queue;
    return shader && shader->data ? shader->data->render_queue : 2000;
}

namespace {

std::vector<Shader*>& loaded_shaders() {
    static std::vector<Shader*> v;
    return v;
}

Object* load_shader_object(serialize::ObjectHandle h) {
    auto* s = new Shader();
    s->data = load_shader(assets::db(), h);
    s->name = s->data->name;
    s->managed_class = render_classes().shader;
    loaded_shaders().push_back(s);
    return s;
}

Object* load_material(serialize::ObjectHandle h) {
    serialize::AssetDatabase& db = assets::db();
    serialize::unity::Material m;
    if (!db.load(h, m)) return nullptr;
    auto* mat = new Material();
    mat->name = std::move(m.name);
    mat->managed_class = render_classes().material;
    mat->shader = dynamic_cast<Shader*>(assets::load(h.file, m.shader));
    mat->render_queue = m.custom_render_queue;
    mat->keywords = std::move(m.valid_keywords);
    if (mat->keywords.empty() && !m.shader_keywords.empty()) {
        size_t pos = 0;
        while (pos < m.shader_keywords.size()) {
            size_t end = m.shader_keywords.find(' ', pos);
            if (end == std::string::npos) end = m.shader_keywords.size();
            if (end > pos) mat->keywords.push_back(m.shader_keywords.substr(pos, end - pos));
            pos = end + 1;
        }
    }
    for (const auto& t : m.tex_envs) {
        int32_t id = property_id(t.name);
        const float st[4] = {t.value.scale.x, t.value.scale.y, t.value.offset.x, t.value.offset.y};
        mat->props.set_texture_st(id, st);
        mat->props.set_texture(id, dynamic_cast<Texture*>(assets::load(h.file, t.value.texture)));
    }
    for (const auto& f : m.floats) mat->props.set_float(property_id(f.name), f.value);
    for (const auto& f : m.ints) mat->props.set_float(property_id(f.name), float(f.value));
    for (const auto& c : m.colors) {
        const float v[4] = {c.value.r, c.value.g, c.value.b, c.value.a};
        mat->props.set_vector(property_id(c.name), v);
    }
    mat->apply_shader_defaults();
    mat->props.shrink_to_fit();
    mat->keywords.shrink_to_fit();
    return mat;
}

const bool g_registered = (assets::register_factory(ClassID::Shader, load_shader_object),
                           assets::register_factory(ClassID::Material, load_material), true);

}  // namespace

Shader* find_shader(const std::string& name) {
    for (Object* o : objects_of_class_raw(ClassID::Shader))
        if (o->name == name) return static_cast<Shader*>(o);
    if (!assets::is_open()) return nullptr;
    serialize::AssetDatabase& db = assets::db();
    // The game's files first, then the built-in resources the player always has.
    std::vector<serialize::SerializedFile*> files = db.files();
    for (const char* builtin : {"Resources/unity default resources", "Resources/unity_builtin_extra"})
        if (serialize::SerializedFile* f = db.file(builtin))
            if (std::find(files.begin(), files.end(), f) == files.end()) files.push_back(f);
    for (serialize::SerializedFile* f : files) {
        for (const serialize::ObjectInfo& info : f->objects()) {
            if (f->object_class_id(info) != 48) continue;
            serialize::ObjectHandle h{f, &info};
            serialize::unity::Shader s;
            if (db.load(h, s) && s.name == name) return dynamic_cast<Shader*>(assets::load(h));
        }
    }
    return nullptr;
}

}  // namespace radical::render
