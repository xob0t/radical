// radical-dump: inspect a Unity game's serialized files with Radical's loader.
//
//   radical-dump <data dir> [--file <name>] [--object <pathid>] [--resources]
//                [--schemas <dir>] [--typed] [--program] [--max-items <n>]
//                [--canon] [--canon-hash] [--typed-canon] [--bundle <path>]
//                [--check-bindings <unity version>] [--shader-names]
//
// With no --file it lists every file reachable from globalgamemanagers. --file lists one file's
// header, types, externals and objects; --object decodes one object with the generic walker
// (--typed: with the typed binding instead; --program: show the compiled read program).
// --resources prints the Resources container. The --canon* modes print the machine-readable
// forms tools/typetrees/verify.py compares against UnityPy. --bundle lists a UnityFS bundle's
// members and prints --canon-hash lines for every object of each serialized member.
// --check-bindings compiles every typed binding against another version's schema and reports
// missing or mismatched fields (the data dir is not read).
// --shader-names emits one file's externals and shader names for tools/shader_catalog.py.

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "serialize/asset_db.h"
#include "serialize/bundle.h"
#include "serialize/classes.h"
#include "serialize/value.h"

using namespace radical::serialize;
namespace u = radical::serialize::unity;

namespace {

struct Options {
    std::string data_dir;
    std::string file;
    std::string bundle;
    std::string check_version;
    std::string schemas = "work/typetrees";
    bool has_object = false;
    int64_t object = 0;
    bool resources = false;
    bool typed = false;
    bool program = false;
    bool canon = false;
    bool canon_hash = false;
    bool typed_canon = false;
    bool shader_names = false;
    size_t max_items = 16;
};

void usage() {
    std::fprintf(stderr,
                 "usage: radical-dump <data dir> [--file <name>] [--object <pathid>] [--resources]\n"
                 "                    [--schemas <dir>] [--typed] [--program] [--max-items <n>]\n"
                 "                    [--canon] [--canon-hash] [--typed-canon] [--shader-names]\n"
                 "       radical-dump --bundle <path> [--schemas <dir>]\n"
                 "       radical-dump --check-bindings <unity version> [--schemas <dir>]\n");
}

const char* class_name(SerializedFile* f, int32_t class_id, std::string& buf) {
    if (f->schema())
        if (const char* n = f->schema()->class_name(class_id)) return n;
    if (const char* n = u::bound_class_name(class_id)) return n;
    buf = "Class" + std::to_string(class_id);
    return buf.c_str();
}

std::string hex(const uint8_t* p, size_t n) {
    std::string s;
    char b[4];
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, "%02x", p[i]);
        s += b;
    }
    return s;
}

// ---- canonical value text, shared by the typed printers (must match verify.py) ----

std::string q(const std::string& s) {
    std::string out = "\"";
    char b[8];
    for (unsigned char c : s) {
        if (c >= 0x20 && c < 0x7f && c != '\\' && c != '"') out.push_back(static_cast<char>(c));
        else {
            std::snprintf(b, sizeof b, "\\x%02x", c);
            out += b;
        }
    }
    return out + "\"";
}

std::string fl(float f) {
    if (f != f) return "nan";
    char b[48];
    std::snprintf(b, sizeof b, "%.9g", static_cast<double>(f));
    return b;
}

std::string pp(const u::PPtr& p) { return std::to_string(p.file_id) + ":" + std::to_string(p.path_id); }

struct Lines {
    std::string prefix;
    std::string out;
    void add(const std::string& key, const std::string& value) { out += prefix + key + "=" + value + "\n"; }
    void add(const std::string& key, int64_t v) { add(key, std::to_string(v)); }
    void addf(const std::string& key, float v) { add(key, fl(v)); }
    void addb(const std::string& key, bool v) { add(key, v ? "true" : "false"); }
};

std::string stream_digest(AssetDatabase& db, const u::StreamRef& s) {
    if (s.empty()) return "none";
    std::vector<uint8_t> data;
    if (!db.read_stream(s, data)) return "unreadable";
    char b[32];
    std::snprintf(b, sizeof b, "%zu:%08x", data.size(), crc32(data.data(), data.size()));
    return b;
}

// Typed canonical lines for one object; false if the class isn't bound or the load failed.
bool typed_lines(AssetDatabase& db, ObjectHandle h, Lines& L) {
    switch (h.class_id()) {
    case u::GameObject::kClassId: {
        const u::GameObject* o = db.get<u::GameObject>(h);
        if (!o) return false;
        L.add("components[]", static_cast<int64_t>(o->components.size()));
        for (size_t i = 0; i < o->components.size(); ++i) L.add("components[" + std::to_string(i) + "]", pp(o->components[i]));
        L.add("layer", o->layer);
        L.add("name", q(o->name));
        L.add("tag", o->tag);
        L.addb("active", o->active);
        return true;
    }
    case u::Transform::kClassId: {
        const u::Transform* o = db.get<u::Transform>(h);
        if (!o) return false;
        L.add("game_object", pp(o->game_object));
        L.add("local_rotation", fl(o->local_rotation.x) + "," + fl(o->local_rotation.y) + "," + fl(o->local_rotation.z) + "," + fl(o->local_rotation.w));
        L.add("local_position", fl(o->local_position.x) + "," + fl(o->local_position.y) + "," + fl(o->local_position.z));
        L.add("local_scale", fl(o->local_scale.x) + "," + fl(o->local_scale.y) + "," + fl(o->local_scale.z));
        L.add("children[]", static_cast<int64_t>(o->children.size()));
        for (size_t i = 0; i < o->children.size(); ++i) L.add("children[" + std::to_string(i) + "]", pp(o->children[i]));
        L.add("father", pp(o->father));
        return true;
    }
    case u::Camera::kClassId: {
        const u::Camera* o = db.get<u::Camera>(h);
        if (!o) return false;
        L.add("game_object", pp(o->game_object));
        L.addb("enabled", o->enabled);
        L.add("clear_flags", o->clear_flags);
        const u::Color& c = o->background_color;
        L.add("background_color", fl(c.r) + "," + fl(c.g) + "," + fl(c.b) + "," + fl(c.a));
        const u::Rect& r = o->viewport_rect;
        L.add("viewport_rect", fl(r.x) + "," + fl(r.y) + "," + fl(r.width) + "," + fl(r.height));
        L.addf("near_clip", o->near_clip);
        L.addf("far_clip", o->far_clip);
        L.addf("field_of_view", o->field_of_view);
        L.addb("orthographic", o->orthographic);
        L.addf("orthographic_size", o->orthographic_size);
        L.addf("depth", o->depth);
        L.add("culling_mask", o->culling_mask);
        L.add("target_texture", pp(o->target_texture));
        L.add("target_display", o->target_display);
        return true;
    }
    case u::MonoBehaviour::kClassId: {
        const u::MonoBehaviour* o = db.get<u::MonoBehaviour>(h);
        if (!o) return false;
        L.add("game_object", pp(o->game_object));
        L.addb("enabled", o->enabled);
        L.add("script", pp(o->script));
        L.add("name", q(o->name));
        char b[32];
        std::snprintf(b, sizeof b, "%zu:%08x", o->raw.size(), crc32(o->raw.data(), o->raw.size()));
        L.add("raw", b);
        if (const u::MonoScript* s = db.get<u::MonoScript>(h.file, o->script))
            L.add("script_class", q(s->name_space + "." + s->class_name));
        return true;
    }
    case u::MonoScript::kClassId: {
        const u::MonoScript* o = db.get<u::MonoScript>(h);
        if (!o) return false;
        L.add("name", q(o->name));
        L.add("execution_order", o->execution_order);
        L.add("class_name", q(o->class_name));
        L.add("namespace", q(o->name_space));
        L.add("assembly_name", q(o->assembly_name));
        return true;
    }
    case u::TextAsset::kClassId: {
        const u::TextAsset* o = db.get<u::TextAsset>(h);
        if (!o) return false;
        L.add("name", q(o->name));
        char b[32];
        std::snprintf(b, sizeof b, "%zu:%08x", o->bytes.size(),
                      crc32(reinterpret_cast<const uint8_t*>(o->bytes.data()), o->bytes.size()));
        L.add("bytes", b);
        return true;
    }
    case u::Texture2D::kClassId: {
        const u::Texture2D* o = db.get<u::Texture2D>(h);
        if (!o) return false;
        L.add("name", q(o->name));
        L.add("size", std::to_string(o->width) + "x" + std::to_string(o->height));
        L.add("format", o->texture_format);
        L.add("mip_count", o->mip_count);
        L.add("complete_image_size", o->complete_image_size);
        L.add("filter", o->filter_mode);
        L.add("wrap", std::to_string(o->wrap_u) + "," + std::to_string(o->wrap_v) + "," + std::to_string(o->wrap_w));
        std::vector<uint8_t> data;
        char b[32];
        if (db.read_blob(h.file, o->image_data, data)) {
            std::snprintf(b, sizeof b, "%zu:%08x", data.size(), crc32(data.data(), data.size()));
            L.add("image_data", b);
        } else {
            L.add("image_data", "unreadable");
        }
        L.add("stream", o->stream_data.empty() ? std::string("none")
                                               : q(o->stream_data.path) + "@" + std::to_string(o->stream_data.offset) + "+" +
                                                     std::to_string(o->stream_data.size));
        L.add("stream_data", stream_digest(db, o->stream_data));
        return true;
    }
    case u::Shader::kClassId: {
        const u::Shader* o = db.get<u::Shader>(h);
        if (!o) return false;
        L.add("name", q(o->name));
        return true;
    }
    case u::Material::kClassId: {
        const u::Material* o = db.get<u::Material>(h);
        if (!o) return false;
        L.add("name", q(o->name));
        L.add("shader", pp(o->shader));
        L.add("custom_render_queue", o->custom_render_queue);
        L.add("keywords[]", static_cast<int64_t>(o->valid_keywords.size()));
        for (size_t i = 0; i < o->valid_keywords.size(); ++i) L.add("keywords[" + std::to_string(i) + "]", q(o->valid_keywords[i]));
        for (const auto& t : o->tex_envs)
            L.add("tex." + t.name, pp(t.value.texture) + " " + fl(t.value.scale.x) + "," + fl(t.value.scale.y) + " " +
                                       fl(t.value.offset.x) + "," + fl(t.value.offset.y));
        for (const auto& t : o->ints) L.add("int." + t.name, t.value);
        for (const auto& t : o->floats) L.addf("float." + t.name, t.value);
        for (const auto& t : o->colors)
            L.add("color." + t.name, fl(t.value.r) + "," + fl(t.value.g) + "," + fl(t.value.b) + "," + fl(t.value.a));
        return true;
    }
    case u::Mesh::kClassId: {
        const u::Mesh* o = db.get<u::Mesh>(h);
        if (!o) return false;
        L.add("name", q(o->name));
        return true;
    }
    case u::AudioClip::kClassId: {
        const u::AudioClip* o = db.get<u::AudioClip>(h);
        if (!o) return false;
        L.add("name", q(o->name));
        L.add("load_type", o->load_type);
        L.add("channels", o->channels);
        L.add("frequency", o->frequency);
        L.add("bits_per_sample", o->bits_per_sample);
        L.addf("length", o->length);
        L.addb("preload", o->preload_audio_data);
        L.add("compression_format", o->compression_format);
        L.add("resource", q(o->resource.path) + "@" + std::to_string(o->resource.offset) + "+" + std::to_string(o->resource.size));
        L.add("resource_data", stream_digest(db, o->resource));
        return true;
    }
    case u::PlayerSettings::kClassId: {
        const u::PlayerSettings* o = db.get<u::PlayerSettings>(h);
        if (!o) return false;
        L.add("company_name", q(o->company_name));
        L.add("product_name", q(o->product_name));
        L.add("default_screen", std::to_string(o->default_screen_width) + "x" + std::to_string(o->default_screen_height));
        return true;
    }
    case u::TimeManager::kClassId: {
        const u::TimeManager* o = db.get<u::TimeManager>(h);
        if (!o) return false;
        char b[48];
        std::snprintf(b, sizeof b, "%.9g", o->fixed_timestep());
        L.add("fixed_timestep", b);
        L.addf("maximum_timestep", o->maximum_timestep);
        L.addf("time_scale", o->time_scale);
        return true;
    }
    case u::QualitySettings::kClassId: {
        const u::QualitySettings* o = db.get<u::QualitySettings>(h);
        if (!o) return false;
        L.add("current_quality", o->current_quality);
        L.add("levels[]", static_cast<int64_t>(o->levels.size()));
        for (size_t i = 0; i < o->levels.size(); ++i)
            L.add("levels[" + std::to_string(i) + "]", q(o->levels[i].name) + " vsync " + std::to_string(o->levels[i].vsync_count));
        L.add("vsync", o->current_vsync());
        return true;
    }
    case u::InputManager::kClassId: {
        const u::InputManager* o = db.get<u::InputManager>(h);
        if (!o) return false;
        L.add("axes[]", static_cast<int64_t>(o->axes.size()));
        for (size_t i = 0; i < o->axes.size(); ++i) {
            const u::InputAxis& a = o->axes[i];
            L.add("axes[" + std::to_string(i) + "]",
                  q(a.name) + " " + q(a.descriptive_name) + " " + q(a.descriptive_negative_name) + " " + q(a.negative_button) +
                      " " + q(a.positive_button) + " " + q(a.alt_negative_button) + " " + q(a.alt_positive_button) + " " +
                      fl(a.gravity) + " " + fl(a.dead) + " " + fl(a.sensitivity) + " " + (a.snap ? "1" : "0") +
                      (a.invert ? "1" : "0") + " " + std::to_string(a.type) + " " + std::to_string(a.axis) + " " +
                      std::to_string(a.joy_num));
        }
        return true;
    }
    case u::BuildSettings::kClassId: {
        const u::BuildSettings* o = db.get<u::BuildSettings>(h);
        if (!o) return false;
        L.add("scenes[]", static_cast<int64_t>(o->scenes.size()));
        for (size_t i = 0; i < o->scenes.size(); ++i) L.add("scenes[" + std::to_string(i) + "]", q(o->scenes[i]));
        L.add("version", q(o->version));
        return true;
    }
    case u::ResourceManager::kClassId: {
        const u::ResourceManager* o = db.get<u::ResourceManager>(h);
        if (!o) return false;
        L.add("container[]", static_cast<int64_t>(o->container.size()));
        for (size_t i = 0; i < o->container.size(); ++i)
            L.add("container[" + std::to_string(i) + "]", q(o->container[i].path) + " " + pp(o->container[i].object));
        return true;
    }
    default: return false;
    }
}

const FieldTable* bound_table(int32_t class_id) {
    switch (class_id) {
    case u::GameObject::kClassId: return &u::GameObject::kFields;
    case u::Transform::kClassId: return &u::Transform::kFields;
    case u::Camera::kClassId: return &u::Camera::kFields;
    case u::MonoBehaviour::kClassId: return &u::MonoBehaviour::kFields;
    case u::MonoScript::kClassId: return &u::MonoScript::kFields;
    case u::TextAsset::kClassId: return &u::TextAsset::kFields;
    case u::Texture2D::kClassId: return &u::Texture2D::kFields;
    case u::Shader::kClassId: return &u::Shader::kFields;
    case u::Material::kClassId: return &u::Material::kFields;
    case u::Mesh::kClassId: return &u::Mesh::kFields;
    case u::AudioClip::kClassId: return &u::AudioClip::kFields;
    case u::PlayerSettings::kClassId: return &u::PlayerSettings::kFields;
    case u::TimeManager::kClassId: return &u::TimeManager::kFields;
    case u::QualitySettings::kClassId: return &u::QualitySettings::kFields;
    case u::InputManager::kClassId: return &u::InputManager::kFields;
    case u::BuildSettings::kClassId: return &u::BuildSettings::kFields;
    case u::ResourceManager::kClassId: return &u::ResourceManager::kFields;
    default: return nullptr;
    }
}

const char* layout_source(const TypeLayout& l) {
    switch (l.source) {
    case TypeLayout::Source::Embedded: return "embedded";
    case TypeLayout::Source::Schema: return "schema";
    default: return "none";
    }
}

int list_files(AssetDatabase& db) {
    db.discover();
    std::printf("data: %s\n", db.data_dir().c_str());
    std::map<int32_t, size_t> classes;
    size_t total = 0, hash_ok = 0, hash_bad = 0, hash_na = 0;
    for (SerializedFile* f : db.files()) {
        std::printf("%-36s format %u  Unity %-12s platform %d  type trees %s  types %zu  objects %zu\n", f->name().c_str(),
                    f->format(), f->unity_version().c_str(), f->target_platform(), f->has_type_trees() ? "yes" : "no",
                    f->types().size(), f->objects().size());
        for (const External& e : f->externals()) std::printf("    external %s\n", e.path.c_str());
        for (const ObjectInfo& o : f->objects()) ++classes[f->object_class_id(o)];
        total += f->objects().size();
        for (size_t i = 0; i < f->types().size(); ++i) {
            const SerializedType& t = f->types()[i];
            const TypeLayout& l = f->layout_for_type(static_cast<int32_t>(i), t.class_id);
            if (t.class_id == 114 && t.script_type_index >= 0) ++hash_na;
            else if (l.hash_ok) ++hash_ok;
            else ++hash_bad;
        }
    }
    std::printf("%zu files, %zu objects, %zu classes\n", db.files().size(), total, classes.size());
    std::printf("type layouts: %zu match the file's type hash, %zu differ, %zu script types (not checked)\n", hash_ok,
                hash_bad, hash_na);
    std::string buf;
    SerializedFile* any = db.files().empty() ? nullptr : db.files()[0];
    for (const auto& kv : classes)
        std::printf("  %6zu  %4d %s\n", kv.second, kv.first, any ? class_name(any, kv.first, buf) : "?");
    return 0;
}

int show_file(AssetDatabase& db, SerializedFile* f) {
    std::printf("%s\n  format %u, %s-endian, Unity %s, platform %d, type trees %s\n", f->name().c_str(), f->format(),
                f->big_endian() ? "big" : "little", f->unity_version().c_str(), f->target_platform(),
                f->has_type_trees() ? "yes" : "no");
    std::printf("  file size %" PRIu64 ", metadata %u, data at %" PRIu64 "\n", f->file_size(), f->metadata_size(),
                f->data_offset());
    std::printf("  schema: %s\n", f->schema() ? f->schema()->unity_version().c_str() : "(none)");
    std::string buf;
    std::printf("types (%zu):\n", f->types().size());
    for (size_t i = 0; i < f->types().size(); ++i) {
        const SerializedType& t = f->types()[i];
        const TypeLayout& l = f->layout_for_type(static_cast<int32_t>(i), t.class_id);
        const bool script = t.class_id == 114 && t.script_type_index >= 0;
        std::printf("  [%zu] %5d %-28s script %3d  layout %-8s hash %s  %s\n", i, t.class_id,
                    class_name(f, t.class_id, buf), t.script_type_index, layout_source(l),
                    script ? "n/a  " : l.hash_ok ? "ok   " : "DIFF ", hex(t.old_type_hash, 16).c_str());
    }
    std::printf("externals (%zu):\n", f->externals().size());
    for (size_t i = 0; i < f->externals().size(); ++i) {
        const External& e = f->externals()[i];
        std::printf("  [%zu] %s  -> %s  type %d guid %s\n", i + 1, e.path.c_str(),
                    AssetDatabase::external_name(e.path).c_str(), e.type, hex(e.guid, 16).c_str());
    }
    std::printf("scripts (%zu):\n", f->scripts().size());
    for (size_t i = 0; i < f->scripts().size(); ++i)
        std::printf("  [%zu] file %d path id %" PRId64 "\n", i, f->scripts()[i].file_index, f->scripts()[i].path_id);
    std::printf("objects (%zu):\n", f->objects().size());
    for (const ObjectInfo& o : f->objects()) {
        std::string name = db.object_name(ObjectHandle{f, &o});
        const int32_t cid = f->object_class_id(o);
        std::printf("  %20" PRId64 "  %5d %-24s %10" PRIu64 " %9u  %s\n", o.path_id, cid,
                    class_name(f, cid, buf), f->object_offset(o), f->object_size(o), name.c_str());
    }
    return 0;
}

int show_object(AssetDatabase& db, SerializedFile* f, const ObjectInfo& o, const Options& opt) {
    ObjectHandle h{f, &o};
    std::string buf;
    const int32_t cid = f->object_class_id(o);
    const uint32_t osz = f->object_size(o);
    std::printf("%s path id %" PRId64 ": class %d %s, %u bytes at %" PRIu64 "\n", f->name().c_str(), o.path_id,
                cid, class_name(f, cid, buf), osz, f->object_offset(o));
    if (opt.program) {
        const FieldTable* t = bound_table(cid);
        const Program* p = t ? db.program(f, o, *t) : nullptr;
        if (p) std::printf("read program for %s (%zu ops):\n%s", t->name, p->op_count(), p->describe().c_str());
        else std::printf("no typed binding for this class\n");
    }
    if (opt.typed) {
        Lines L;
        L.prefix = "  ";
        if (!typed_lines(db, h, L)) {
            std::printf("no typed binding (or the load failed)\n");
            return 1;
        }
        std::fputs(L.out.c_str(), stdout);
        return 0;
    }
    if (opt.canon) {
        Value v;
        WalkResult r = db.walk(h, v);
        std::string text;
        if (r.ok) canonical_lines(*f->layout(o).tree, v, text);
        std::fputs(text.c_str(), stdout);
        if (!r.ok) std::printf("!error %s\n", r.error.c_str());
        return r.ok ? 0 : 1;
    }
    Value v;
    WalkResult r = db.walk(h, v);
    if (!r.ok) {
        std::printf("walk failed: %s\n", r.error.c_str());
        return 1;
    }
    print_value(stdout, *f->layout(o).tree, v, 0, opt.max_items);
    if (r.consumed != osz)
        std::printf("(%zu of %u bytes decoded; the rest is not in the type tree%s)\n", r.consumed, osz,
                    cid == 114 ? ": the script's managed fields" : "");
    return 0;
}

WalkResult walk_object(SerializedFile* f, const ObjectInfo& o, Value& v) {
    WalkResult r;
    const TypeLayout& l = f->layout(o);
    std::vector<uint8_t> data;
    if (!l.tree) { r.error = "no type tree"; return r; }
    if (!f->read_object(o, data)) { r.error = "read failed"; return r; }
    ByteReader br(data.data(), data.size(), f->big_endian());
    WalkOptions opt;
    opt.ref_types = &f->ref_types();
    return walk(*l.tree, br, v, opt);
}

int canon_hashes(SerializedFile* f) {
    for (const ObjectInfo& o : f->objects()) {
        Value v;
        WalkResult r = walk_object(f, o, v);
        const int32_t cid = f->object_class_id(o);
        const uint32_t osz = f->object_size(o);
        if (!r.ok) {
            std::printf("obj %" PRId64 " %d error %zu %u 0 0 %s\n", o.path_id, cid, r.consumed, osz, r.error.c_str());
            continue;
        }
        std::string text;
        canonical_lines(*f->layout(o).tree, v, text);
        size_t lines = 0;
        for (char c : text) lines += c == '\n';
        std::printf("obj %" PRId64 " %d %s %zu %u %zu %08x\n", o.path_id, cid,
                    r.consumed == osz ? "ok" : "short", r.consumed, osz, lines, crc32(text.data(), text.size()));
    }
    return 0;
}

int typed_canon(AssetDatabase& db, SerializedFile* f) {
    for (const ObjectInfo& o : f->objects()) {
        if (!bound_table(f->object_class_id(o))) continue;
        Lines L;
        L.prefix = std::to_string(o.path_id) + " ";
        if (!typed_lines(db, ObjectHandle{f, &o}, L)) L.add("error", "load failed");
        std::fputs(L.out.c_str(), stdout);
    }
    return 0;
}

int show_bundle(AssetDatabase& db, StdFileSystem& fs, const std::string& path) {
    std::unique_ptr<IFile> file = fs.open(path);
    if (!file) {
        std::fprintf(stderr, "cannot open %s\n", path.c_str());
        return 1;
    }
    std::string error;
    std::shared_ptr<Bundle> b = Bundle::open(std::shared_ptr<IFile>(std::move(file)), &error);
    if (!b) {
        std::fprintf(stderr, "%s: %s\n", path.c_str(), error.c_str());
        return 1;
    }
    std::printf("bundle format %u, %s / %s, %zu blocks, %zu members\n", b->format(), b->engine_version().c_str(),
                b->revision().c_str(), b->blocks().size(), b->entries().size());
    for (const Bundle::Entry& e : b->entries()) {
        std::printf("member %s  offset %" PRIu64 " size %" PRIu64 " flags %u\n", e.path.c_str(), e.offset, e.size, e.flags);
        if (!(e.flags & 4)) continue;
        std::unique_ptr<SerializedFile> sf = SerializedFile::open(b->open_entry(e), e.path, &db.schemas(), &error);
        if (!sf) {
            std::printf("  not a serialized file: %s\n", error.c_str());
            continue;
        }
        canon_hashes(sf.get());
    }
    return 0;
}

int check_bindings(AssetDatabase& db, const std::string& version) {
    const Schema* s = db.schemas().get(version);
    if (!s || !db.schemas().exact(version)) {
        std::fprintf(stderr, "no schema %s.bin\n", version.c_str());
        return 1;
    }
    static const int32_t ids[] = {1, 4, 20, 114, 115, 49, 28, 48, 21, 43, 83, 129, 5, 47, 13, 141, 147};
    for (int32_t id : ids) {
        const TypeTree* t = s->tree(id);
        const FieldTable* table = bound_table(id);
        if (!t) {
            std::printf("%-16s no layout in %s\n", table->name, version.c_str());
            continue;
        }
        std::string context = std::string(table->name) + " @ " + version;
        std::fflush(stdout);
        std::unique_ptr<Program> p = Program::compile(*t, *table, context.c_str());
        std::fflush(stderr);
        std::printf("%-16s %3zu ops over %4zu tree nodes\n", table->name, p->op_count(), t->nodes.size());
    }
    return 0;
}

int show_resources(AssetDatabase& db) {
    const u::ResourceManager* rm = db.resource_manager();
    if (!rm) {
        std::printf("no ResourceManager\n");
        return 1;
    }
    SerializedFile* ggm = db.file("globalgamemanagers");
    std::printf("Resources container: %zu entries\n", rm->container.size());
    std::string buf;
    for (const u::ResourceManager::Entry& e : rm->container) {
        ObjectHandle h = db.resolve(ggm, e.object);
        if (h)
            std::printf("  %-48s %-28s %8" PRId64 "  %s %s\n", e.path.c_str(), h.file->name().c_str(), e.object.path_id,
                        class_name(h.file, h.class_id(), buf), db.object_name(h).c_str());
        else
            std::printf("  %-48s unresolved %d:%" PRId64 "\n", e.path.c_str(), e.object.file_id, e.object.path_id);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--file") opt.file = next();
        else if (a == "--object") {
            opt.has_object = true;
            opt.object = std::strtoll(next(), nullptr, 10);
        } else if (a == "--resources") opt.resources = true;
        else if (a == "--schemas") opt.schemas = next();
        else if (a == "--bundle") opt.bundle = next();
        else if (a == "--check-bindings") opt.check_version = next();
        else if (a == "--typed") opt.typed = true;
        else if (a == "--program") opt.program = true;
        else if (a == "--canon") opt.canon = true;
        else if (a == "--canon-hash") opt.canon_hash = true;
        else if (a == "--typed-canon") opt.typed_canon = true;
        else if (a == "--shader-names") opt.shader_names = true;
        else if (a == "--max-items") opt.max_items = static_cast<size_t>(std::strtoul(next(), nullptr, 10));
        else if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            usage();
            return 2;
        } else if (opt.data_dir.empty()) opt.data_dir = a;
        else {
            usage();
            return 2;
        }
    }
    const bool standalone = !opt.check_version.empty() || !opt.bundle.empty();
    if (!standalone && opt.data_dir.empty()) {
        usage();
        return 2;
    }

    StdFileSystem fs;
    AssetDatabase db(fs, opt.data_dir, opt.schemas);
    if (!opt.check_version.empty()) return check_bindings(db, opt.check_version);
    if (!opt.bundle.empty()) return show_bundle(db, fs, opt.bundle);
    if (opt.resources) return show_resources(db);
    if (opt.file.empty()) return opt.shader_names ? 2 : list_files(db);

    SerializedFile* f = db.file(opt.file);
    if (!f) {
        std::fprintf(stderr, "cannot open %s in %s\n", opt.file.c_str(), opt.data_dir.c_str());
        return 1;
    }
    if (opt.shader_names) {
        // tools/shader_catalog.py needs exactly the name Shader.Find indexes, including on stripped files.
        auto emit = [](char kind, const std::string& s) {
            std::printf("%c %s\n", kind, hex(reinterpret_cast<const uint8_t*>(s.data()), s.size()).c_str());
        };
        for (const External& e : f->externals()) emit('E', AssetDatabase::external_name(e.path));
        size_t count = 0;
        for (const ObjectInfo& o : f->objects()) {
            if (f->object_class_id(o) != u::Shader::kClassId) continue;
            u::Shader shader;
            if (!f->layout(o).hash_ok || !db.load({f, &o}, shader)) {
                std::fprintf(stderr, "%s: unreadable shader %" PRId64 "\n", opt.file.c_str(), o.path_id);
                return 1;
            }
            if (shader.name.empty()) continue;  // Shader.Find indexes only nonempty names.
            emit('S', shader.name);
            ++count;
        }
        std::printf("end %zu %zu\n", f->externals().size(), count);
        return 0;
    }
    if (opt.canon_hash) return canon_hashes(f);
    if (opt.typed_canon) return typed_canon(db, f);
    if (!opt.has_object) return show_file(db, f);
    const ObjectInfo* o = f->find(opt.object);
    if (!o) {
        std::fprintf(stderr, "no object %" PRId64 " in %s\n", opt.object, opt.file.c_str());
        return 1;
    }
    return show_object(db, f, *o, opt);
}
