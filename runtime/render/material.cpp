// Shader and Material objects: loading from data, Shader.Find, shader defaults.
#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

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
    struct ShaderFileIndex {
        const serialize::AssetDatabase* db = nullptr;
        std::unordered_set<const serialize::SerializedFile*> indexed_files;
        std::unordered_map<std::string, serialize::ObjectHandle> by_name;
    };
    static ShaderFileIndex idx;
    if (idx.db != &db) {
        idx.db = &db;
        idx.indexed_files.clear();
        idx.by_name.clear();
    }
    auto is_level_file = [](const std::string& fname) {
        if (fname.size() <= 5 || fname.compare(0, 5, "level") != 0) return false;
        for (size_t i = 5; i < fname.size(); ++i)
            if (fname[i] < '0' || fname[i] > '9') return false;
        return true;
    };
    auto index_file = [&](serialize::SerializedFile* f) {
        if (!f || is_level_file(f->name()) || !idx.indexed_files.insert(f).second) return;
        for (const serialize::ObjectInfo& info : f->objects()) {
            if (f->object_class_id(info) != 48) continue;
            serialize::ObjectHandle h{f, &info};
            serialize::unity::Shader s;
            if (db.load(h, s) && !s.name.empty()) idx.by_name.emplace(std::move(s.name), h);
        }
    };
    // The already-opened files first, then the shared global/built-in resources the player always has.
    for (serialize::SerializedFile* f : db.files()) index_file(f);
    for (const char* common : {"globalgamemanagers.assets", "resources.assets",
                               "Resources/unity default resources", "Resources/unity_builtin_extra"})
        index_file(db.file(common));
    auto it = idx.by_name.find(name);
    if (it != idx.by_name.end()) return dynamic_cast<Shader*>(assets::load(it->second));
    // On miss, discover remaining sharedassets*.assets (never unloaded level* scene files, which do not ship shaders).
    db.discover_shared();
    for (serialize::SerializedFile* f : db.files()) index_file(f);
    it = idx.by_name.find(name);
    if (it != idx.by_name.end()) return dynamic_cast<Shader*>(assets::load(it->second));
    return nullptr;
}

}  // namespace radical::render
