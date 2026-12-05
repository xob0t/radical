#include "render/properties.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace radical::render {

namespace {

struct NameTable {
    std::unordered_map<std::string, int32_t> ids;
    std::vector<std::string> names;
    NameTable() {
        names.push_back("");  // id 0: no name
        // Unity's table starts with its built-in names; ours with the ones drawing uses most.
        for (const char* n : {"_MainTex", "_Color", "unity_ObjectToWorld", "unity_WorldToObject", "unity_MatrixVP",
                              "unity_MatrixV", "glstate_matrix_projection", "_Time", "_ProjectionParams", "_ScreenParams"})
            add(n);
    }
    int32_t add(const std::string& n) {
        auto it = ids.find(n);
        if (it != ids.end()) return it->second;
        int32_t id = int32_t(names.size());
        names.push_back(n);
        ids.emplace(n, id);
        return id;
    }
};

NameTable& table() {
    static NameTable t;
    return t;
}

}  // namespace

int32_t property_id(const std::string& name) { return table().add(name); }

const std::string& property_name(int32_t id) {
    NameTable& t = table();
    if (id < 0 || size_t(id) >= t.names.size()) return t.names[0];
    return t.names[size_t(id)];
}

PropValue* PropertySheet::find(int32_t id) {
    for (auto& p : props_)
        if (p.first == id) return &p.second;
    return nullptr;
}

const PropValue* PropertySheet::find(int32_t id) const {
    for (auto& p : props_)
        if (p.first == id) return &p.second;
    return nullptr;
}

PropValue& PropertySheet::set(int32_t id, PropValue::Type type) {
    PropValue* v = find(id);
    if (!v) {
        props_.emplace_back(id, PropValue());
        v = &props_.back().second;
    }
    v->type = type;
    return *v;
}

void PropertySheet::set_float(int32_t id, float f) {
    PropValue& v = set(id, PropValue::Type::Float);
    v.v[0] = v.v[1] = v.v[2] = v.v[3] = f;
}

void PropertySheet::set_vector(int32_t id, const float f[4]) {
    PropValue& v = set(id, PropValue::Type::Vector);
    std::memcpy(v.v, f, 16);
}

void PropertySheet::set_matrix(int32_t id, const float m[16]) {
    PropValue& v = set(id, PropValue::Type::Matrix);
    std::memcpy(v.v, m, 64);
}

void PropertySheet::set_texture(int32_t id, Texture* t) {
    PropValue* existing = find(id);
    float st[4] = {1, 1, 0, 0};
    if (existing && existing->type == PropValue::Type::Texture) std::memcpy(st, existing->st, 16);
    PropValue& v = set(id, PropValue::Type::Texture);
    v.texture = t;
    std::memcpy(v.st, st, 16);
}

void PropertySheet::set_texture_st(int32_t id, const float st[4]) {
    PropValue* existing = find(id);
    Texture* t = existing && existing->type == PropValue::Type::Texture ? existing->texture : nullptr;
    PropValue& v = set(id, PropValue::Type::Texture);
    v.texture = t;
    std::memcpy(v.st, st, 16);
}

void PropertySheet::set_array(int32_t id, const float* values, size_t floats) {
    PropValue& v = set(id, PropValue::Type::Array);
    v.array.assign(values, values + floats);
}

bool PropertySheet::erase(int32_t id) {
    for (size_t i = 0; i < props_.size(); i++)
        if (props_[i].first == id) {
            props_.erase(props_.begin() + long(i));
            return true;
        }
    return false;
}

void PropertySheet::forget_texture(const Texture* t) {
    for (auto& p : props_)
        if (p.second.type == PropValue::Type::Texture && p.second.texture == t) p.second.texture = nullptr;
}

PropertySheet& global_properties() {
    static PropertySheet g;
    return g;
}

namespace {
std::vector<std::string>& mutable_global_keywords() {
    static std::vector<std::string> kws;
    return kws;
}
}  // namespace

const std::vector<std::string>& global_keywords() { return mutable_global_keywords(); }

namespace {
uint64_t g_global_keywords_generation = 1;
}  // namespace

uint64_t global_keywords_generation() { return g_global_keywords_generation; }

void enable_global_keyword(const std::string& kw) {
    if (kw.empty()) return;
    auto& kws = mutable_global_keywords();
    if (std::find(kws.begin(), kws.end(), kw) == kws.end()) {
        kws.push_back(kw);
        g_global_keywords_generation++;
    }
}

void disable_global_keyword(const std::string& kw) {
    auto& kws = mutable_global_keywords();
    const size_t before = kws.size();
    kws.erase(std::remove(kws.begin(), kws.end(), kw), kws.end());
    if (kws.size() != before) g_global_keywords_generation++;
}

bool is_global_keyword_enabled(const std::string& kw) {
    const auto& kws = mutable_global_keywords();
    return std::find(kws.begin(), kws.end(), kw) != kws.end();
}

}  // namespace radical::render
