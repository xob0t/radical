// Shader and Material objects: loading from data, Shader.Find, shader defaults.
#include <algorithm>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "assets/asset_bundle.h"
#include "assets/assets.h"
#include "core/log.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/shader_catalog.h"
#include "serialize/asset_db.h"

namespace radical::render {

namespace {

struct MaterialEquivEntry {
    uint32_t id = 0;
    const Material* rep = nullptr;
};
struct MaterialEquivTable {
    std::unordered_map<int32_t, std::vector<MaterialEquivEntry>> buckets;
    std::vector<const Material*> reps;
    uint64_t epoch = 1;
    uint32_t next_id = 0;

    void reset() {
        for (const Material* rep : reps) {
            if (rep && rep->pass_cache_) {
                rep->pass_cache_->equiv_is_rep = false;
                rep->pass_cache_->equiv_rep_index = ~uint32_t(0);
            }
        }
        reps.clear();
        buckets.clear();
        ++epoch;
        // Keep next_id monotonic across capacity rollovers so a mid-pass reset cannot reuse an ID
        // already stamped onto an earlier draw in the same grouping pass.
    }

    // Evicts a single representative material from its CRC bucket and reps list in O(1) amortized
    // without invalidating unrelated materials in the table. Because `next_id` is monotonic until
    // full reset, any surviving non-representative materials keep their valid equivalence IDs.
    void evict_rep(const Material* m) {
        if (!m || !m->pass_cache_ || !m->pass_cache_->equiv_is_rep) return;
        Material::PassCaches& pc = *m->pass_cache_;
        if (auto bit = buckets.find(pc.equiv_crc); bit != buckets.end()) {
            auto& vec = bit->second;
            for (size_t i = 0; i < vec.size(); ++i) {
                if (vec[i].rep == m) {
                    vec[i] = vec.back();
                    vec.pop_back();
                    break;
                }
            }
            if (vec.empty()) buckets.erase(bit);
        }
        const uint32_t idx = pc.equiv_rep_index;
        if (idx < reps.size() && reps[idx] == m) {
            const Material* last = reps.back();
            reps[idx] = last;
            reps.pop_back();
            if (idx < reps.size() && last && last->pass_cache_) {
                last->pass_cache_->equiv_rep_index = idx;
            }
        }
        pc.equiv_is_rep = false;
        pc.equiv_rep_index = ~uint32_t(0);
    }

    static bool rep_is_current(const Material* rep, uint64_t cur_epoch) {
        if (!rep || rep->is_destroyed() || !rep->pass_cache_) return false;
        const Material::PassCaches& rpc = *rep->pass_cache_;
        const int32_t rsid = rep->shader ? rep->shader->instance_id : 0;
        return rpc.equiv_is_rep && rpc.equiv_table_epoch == cur_epoch &&
               rpc.equiv_props_ver == rep->props.version() && rpc.equiv_kw_ver == rep->keywords_version &&
               rpc.equiv_kw_count == rep->keywords.size() && rpc.equiv_shader == rep->shader &&
               rpc.equiv_shader_id == rsid && rpc.equiv_queue == rep->render_queue;
    }
};

MaterialEquivTable& material_equiv_table() {
    static MaterialEquivTable table;
    return table;
}

void material_equiv_forget(const Material* m) {
    if (m && m->pass_cache_ && m->pass_cache_->equiv_is_rep) {
        material_equiv_table().evict_rep(m);
    }
}

}  // namespace

static void detach_shader(Shader* s) {
    bool detached = false;
    for (Object* o : objects_of_class_raw(ClassID::Material)) {
        auto* m = static_cast<Material*>(o);
        if (m->shader == s) {
            material_equiv_forget(m);
            m->shader = nullptr;
            detached = true;
        }
    }
    if (detached) notify_ui_structure_changed();
}

void Shader::on_retire() {
    detach_shader(this);
    data.reset();
    assets::note_possible_retired_bundle_release();
}

Shader::~Shader() {
    begin_destroy();
    if (!retired_) detach_shader(this);
}

void Material::on_retire() {
    if (anim_bound) bump_anim_write_epoch(AnimWriteDomain::Material);
    material_equiv_forget(this);
    forget_material(this);
}

Material::~Material() {
    begin_destroy();
    material_equiv_forget(this);
    if (!retired_) forget_material(this);
}

void Material::apply_shader_defaults() {
    if (!shader || !shader->data) return;
    for (const ShaderProperty& p : shader->data->properties) {
        if (props.find(p.prop)) continue;
        switch (p.type) {
            case 0: case 1: props.set_vector(p.prop, p.def); break;   // Color, Vector
            case 2: case 3: props.set_float(p.prop, p.def[0]); break;  // Float, Range
            case 5: {
                // Unity serializes Integer (m_Type == 5) default values as a bitcast int32 inside m_DefValue[0].
                int32_t iv = 0;
                std::memcpy(&iv, &p.def[0], sizeof iv);
                props.set_int(p.prop, iv);
                break;
            }
            case 4: {
                const float st[4] = {1, 1, 0, 0};
                props.set_texture_st(p.prop, st);
                break;
            }
        }
    }
    if (anim_bound) bump_anim_write_epoch(AnimWriteDomain::Material);
}

int32_t Material::compute_crc() const {
    const int32_t shader_id = shader ? shader->instance_id : 0;
    const uint64_t ver = props.version();
    if (crc_props_version_ == ver && crc_shader_ == shader && crc_shader_id_ == shader_id) return cached_crc_;

    uint32_t h = 2166136261u;
    auto mix = [&](const void* p, size_t n) {
        const auto* bytes = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; i++) h = (h ^ bytes[i]) * 16777619u;
    };
    mix(&shader, sizeof shader);
    mix(&shader_id, sizeof shader_id);
    for (const auto& p : props.all()) {
        mix(&p.first, sizeof p.first);
        const PropValue::Type t = p.second.type();
        mix(&t, sizeof t);
        switch (t) {
            case PropValue::Type::Float: {
                const float f = p.second.as_float();
                mix(&f, sizeof f);
                break;
            }
            case PropValue::Type::Int: {
                const int32_t iv = p.second.as_int();
                mix(&iv, sizeof iv);
                break;
            }
            case PropValue::Type::Vector: {
                float v[4];
                p.second.copy_vec4(v);
                mix(v, sizeof v);
                break;
            }
            case PropValue::Type::Matrix: {
                float m[16];
                p.second.copy_matrix(m);
                mix(m, sizeof m);
                break;
            }
            case PropValue::Type::Texture: {
                Texture* tex_ptr = p.second.texture();
                const int32_t tex_id = tex_ptr ? tex_ptr->instance_id : 0;
                float st[4];
                p.second.copy_st(st);
                mix(&tex_ptr, sizeof tex_ptr);
                mix(&tex_id, sizeof tex_id);
                mix(st, sizeof st);
                break;
            }
            case PropValue::Type::Array: {
                const uint32_t count = uint32_t(p.second.array_size());
                mix(&count, sizeof count);
                if (count > 0) mix(p.second.array_data(), size_t(count) * sizeof(float));
                break;
            }
        }
    }
    crc_props_version_ = ver;
    crc_shader_ = shader;
    crc_shader_id_ = shader_id;
    cached_crc_ = int32_t(h);
    return cached_crc_;
}

bool materials_draw_equivalent(const Material* a, const Material* b) {
    if (!a || !b || a->is_destroyed() || b->is_destroyed()) return false;
    if (a == b) return true;
    if (a->shader != b->shader || a->render_queue != b->render_queue) return false;
    if (a->keywords.size() != b->keywords.size()) return false;
    const auto& pa = a->props.all();
    const auto& pb = b->props.all();
    if (pa.size() != pb.size()) return false;
    // Fast O(1) cached property-sheet digest rejection; never used to prove equality alone.
    if (a->compute_crc() != b->compute_crc()) return false;
    if (a->keywords != b->keywords) return false;
    for (size_t i = 0, n = pa.size(); i < n; ++i) {
        if (pa[i].first != pb[i].first || !pa[i].second.bit_equals(pb[i].second)) return false;
    }
    return true;
}

uint32_t material_draw_equiv_id(const Material* m) {
    if (!m || m->is_destroyed()) return 0;
    MaterialEquivTable& tbl = material_equiv_table();
    const int32_t sid = m->shader ? m->shader->instance_id : 0;
    const uint64_t pver = m->props.version();
    const uint64_t kw_ver = m->keywords_version;
    const size_t kw_cnt = m->keywords.size();
    if (!m->pass_cache_) m->pass_cache_ = std::make_unique<Material::PassCaches>();
    Material::PassCaches& pc = *m->pass_cache_;
    if (pc.equiv_id != 0 && pc.equiv_table_epoch == tbl.epoch && pc.equiv_props_ver == pver &&
        pc.equiv_kw_ver == kw_ver && pc.equiv_kw_count == kw_cnt && pc.equiv_shader == m->shader &&
        pc.equiv_shader_id == sid && pc.equiv_queue == m->render_queue) {
        return pc.equiv_id;
    }
    if (pc.equiv_is_rep) tbl.evict_rep(m);
    if (tbl.reps.size() >= 4096) tbl.reset();

    const int32_t crc = m->compute_crc();
    auto& vec = tbl.buckets[crc];
    uint32_t found_id = 0;
    for (size_t i = 0; i < vec.size();) {
        const Material* rep = vec[i].rep;
        if (!MaterialEquivTable::rep_is_current(rep, tbl.epoch)) {
            // Representative mutated or retired before its own lookup; evict lazily so it cannot
            // match against stale properties, while leaving all other materials cached.
            const uint32_t ridx = (rep && rep->pass_cache_) ? rep->pass_cache_->equiv_rep_index : ~uint32_t(0);
            if (ridx < tbl.reps.size() && tbl.reps[ridx] == rep) {
                const Material* last = tbl.reps.back();
                tbl.reps[ridx] = last;
                tbl.reps.pop_back();
                if (ridx < tbl.reps.size() && last && last->pass_cache_) {
                    last->pass_cache_->equiv_rep_index = ridx;
                }
            }
            if (rep && rep->pass_cache_) {
                rep->pass_cache_->equiv_is_rep = false;
                rep->pass_cache_->equiv_rep_index = ~uint32_t(0);
            }
            vec[i] = vec.back();
            vec.pop_back();
            continue;
        }
        if (materials_draw_equivalent(m, rep)) {
            found_id = vec[i].id;
            break;
        }
        ++i;
    }
    if (found_id == 0) {
        if (++tbl.next_id == 0) {
            tbl.reset();
            tbl.next_id = 1;
        }
        found_id = tbl.next_id;
        tbl.buckets[crc].push_back({found_id, m});
        pc.equiv_rep_index = uint32_t(tbl.reps.size());
        tbl.reps.push_back(m);
        pc.equiv_is_rep = true;
    }
    pc.equiv_id = found_id;
    pc.equiv_crc = crc;
    pc.equiv_table_epoch = tbl.epoch;
    pc.equiv_props_ver = pver;
    pc.equiv_kw_ver = kw_ver;
    pc.equiv_kw_count = kw_cnt;
    pc.equiv_shader = m->shader;
    pc.equiv_shader_id = sid;
    pc.equiv_queue = m->render_queue;
    return found_id;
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
    mat->shader = fast_object_cast<Shader>(assets::load(h.file, m.shader));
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
        mat->props.set_texture(id, fast_object_cast<Texture>(assets::load(h.file, t.value.texture)));
    }
    for (const auto& f : m.floats) mat->props.set_float(property_id(f.name), f.value);
    for (const auto& f : m.ints) mat->props.set_int(property_id(f.name), f.value);
    for (const auto& c : m.colors) {
        const float v[4] = {c.value.r, c.value.g, c.value.b, c.value.a};
        mat->props.set_vector(property_id(c.name), v);
    }
    mat->apply_shader_defaults();
    mat->props.shrink_to_fit();
    mat->keywords.shrink_to_fit();
    mat->touch_keywords();
    return mat;
}

const bool g_registered = (assets::register_factory(ClassID::Shader, load_shader_object),
                           assets::register_factory(ClassID::Material, load_material), true);

}  // namespace

namespace {

struct ShaderHandleKey {
    const serialize::SerializedFile* file = nullptr;
    int64_t path_id = 0;
    bool operator==(const ShaderHandleKey& o) const noexcept { return file == o.file && path_id == o.path_id; }
};

struct ShaderHandleKeyHash {
    size_t operator()(const ShaderHandleKey& k) const noexcept {
        const size_t h1 = std::hash<const serialize::SerializedFile*>{}(k.file);
        const size_t h2 = std::hash<int64_t>{}(k.path_id);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

struct IndexedShader {
    serialize::ObjectHandle handle;
    size_t order = 0;
    bool parsed = false;
};

struct ResolvedShaderHit {
    serialize::ObjectHandle handle;
    size_t order = 0;
};

struct ShaderFileIndex {
    const serialize::AssetDatabase* db = nullptr;
    std::unordered_set<const serialize::SerializedFile*> indexed_files;
    std::unordered_map<std::string, ResolvedShaderHit> by_name;
    // Fast header-only index keyed by top-level m_Name (read at offset 0 via db.object_name(h)
    // without skipping multi-hundred-KiB m_SubShaders tables). Verified on candidate hits via
    // db.load(h, s) so m_ParsedForm.m_Name always remains authoritative while preserving exact
    // discovery-order precedence across and within files.
    std::unordered_map<std::string, std::vector<size_t>> by_obj_name;
    // Every discovered Shader handle in exact file/object discovery order.
    std::vector<IndexedShader> entries;
    // Monotonic watermark: every entry at index < parsed_prefix has already been parsed into by_name.
    size_t parsed_prefix = 0;
    std::unordered_set<ShaderHandleKey, ShaderHandleKeyHash> parsed_keys;
    std::optional<ShaderCatalog> catalog;

    void clear(const serialize::AssetDatabase* next_db) {
        db = next_db;
        indexed_files.clear();
        by_name.clear();
        by_obj_name.clear();
        entries.clear();
        parsed_prefix = 0;
        parsed_keys.clear();
        catalog.reset();
    }
};

ShaderFileIndex& shader_file_index() {
    static ShaderFileIndex idx;
    return idx;
}

}  // namespace

void purge_shader_file_index(const std::unordered_set<const serialize::SerializedFile*>& closed) {
    if (closed.empty()) return;
    ShaderFileIndex& idx = shader_file_index();
    for (const serialize::SerializedFile* f : closed) {
        if (idx.indexed_files.count(f) != 0) {
            idx.clear(idx.db);
            return;
        }
    }
}

Shader* find_shader(const std::string& name) {
    for (Object* o : objects_of_class_raw(ClassID::Shader))
        if (o->name == name) return static_cast<Shader*>(o);
    if (!assets::is_open()) return nullptr;
    serialize::AssetDatabase& db = assets::db();
    ShaderFileIndex& idx = shader_file_index();
    if (idx.db != &db) idx.clear(&db);
    auto parse_entry = [&](size_t order) {
        IndexedShader& e = idx.entries[order];
        if (e.parsed) return;
        e.parsed = true;
        const ShaderHandleKey key{e.handle.file, e.handle.path_id()};
        if (!idx.parsed_keys.insert(key).second) return;
        serialize::unity::Shader s;
        if (db.load(e.handle, s) && !s.name.empty()) {
            auto it = idx.by_name.find(s.name);
            if (it == idx.by_name.end() || order < it->second.order) {
                idx.by_name[s.name] = ResolvedShaderHit{e.handle, order};
            }
        }
    };
    auto is_level_file = [](const std::string& fname) {
        if (fname.size() <= 5 || fname.compare(0, 5, "level") != 0) return false;
        for (size_t i = 5; i < fname.size(); ++i)
            if (fname[i] < '0' || fname[i] > '9') return false;
        return true;
    };
    auto index_file = [&](serialize::SerializedFile* f) {
        if (!f || is_level_file(f->name()) || !idx.indexed_files.insert(f).second) return;
        for (const serialize::ObjectInfo& info : f->objects()) {
            if (f->object_class_id(info) != serialize::unity::Shader::kClassId) continue;
            serialize::ObjectHandle h{f, &info};
            const size_t order = idx.entries.size();
            std::string obj_name = db.object_name(h);
            idx.entries.push_back(IndexedShader{h, order, false});
            if (!obj_name.empty()) {
                idx.by_obj_name[obj_name].push_back(order);
            } else {
                // Layout without top-level m_Name (or empty m_Name): parse m_ParsedForm.m_Name eagerly.
                parse_entry(order);
            }
        }
    };
    // Before returning a resolved hit at `best_order`, resolve every earlier unverified entry
    // (`order < best_order`, monotonically via `parsed_prefix`) regardless of header m_Name so an
    // earlier shader whose m_ParsedForm.m_Name differs from m_Name always retains exact discovery
    // precedence, while never streaming shaders located after the match.
    auto resolve_earlier_entries = [&](size_t best_order) {
        while (idx.parsed_prefix < best_order && idx.parsed_prefix < idx.entries.size()) {
            const size_t ord = idx.parsed_prefix++;
            if (!idx.entries[ord].parsed) {
                parse_entry(ord);
                if (auto hit = idx.by_name.find(name); hit != idx.by_name.end() && hit->second.order < best_order) {
                    best_order = hit->second.order;
                }
            }
        }
    };
    auto lookup_fast = [&]() -> Shader* {
        auto probe_key = [&](const std::string& key) {
            auto oit = idx.by_obj_name.find(key);
            if (oit == idx.by_obj_name.end()) return;
            for (size_t ord : oit->second) {
                if (auto cur = idx.by_name.find(name); cur != idx.by_name.end() && ord >= cur->second.order) break;
                parse_entry(ord);
            }
        };
        probe_key(name);
        const size_t slash = name.rfind('/');
        if (slash != std::string::npos && slash + 1 < name.size()) {
            probe_key(name.substr(slash + 1));
        }
        auto hit = idx.by_name.find(name);
        if (hit == idx.by_name.end()) return nullptr;
        resolve_earlier_entries(hit->second.order);
        hit = idx.by_name.find(name);
        return hit != idx.by_name.end() ? fast_object_cast<Shader>(assets::load(hit->second.handle)) : nullptr;
    };
    auto flush_unparsed = [&]() -> Shader* {
        while (idx.parsed_prefix < idx.entries.size()) {
            const size_t ord = idx.parsed_prefix++;
            if (!idx.entries[ord].parsed) parse_entry(ord);
        }
        auto it = idx.by_name.find(name);
        return it != idx.by_name.end() ? fast_object_cast<Shader>(assets::load(it->second.handle)) : nullptr;
    };
    // The already-opened files first, then the shared global/built-in resources the player always has.
    for (serialize::SerializedFile* f : db.files()) index_file(f);
    for (const char* common : {"globalgamemanagers.assets", "resources.assets",
                               "Resources/unity default resources", "Resources/unity_builtin_extra"})
        index_file(db.file(common));
    if (Shader* hit = lookup_fast()) return hit;
    // A covered miss leaves discovery pending. A later hit still follows the original file order.
    if (db.shared_discovered()) return flush_unparsed();
    if (!idx.catalog) idx.catalog.emplace();
    if (idx.catalog->excludes(db, name)) return flush_unparsed();
    // Resolve any remaining unparsed shaders in already-open files (e.g. resources.assets or built-in
    // resources with differing m_Name vs m_ParsedForm.m_Name) before opening sharedassets*.assets so
    // earlier files always retain discovery-order precedence over later shared files.
    if (Shader* hit = flush_unparsed()) return hit;
    idx.catalog.reset();  // No more catalog lookups once the shared files are indexed.
    db.discover_shared();
    for (serialize::SerializedFile* f : db.files()) index_file(f);
    if (Shader* hit = lookup_fast()) return hit;
    return flush_unparsed();
}

}  // namespace radical::render
