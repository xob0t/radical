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

PropValue::PropValue() { u_.vec[0] = u_.vec[1] = u_.vec[2] = u_.vec[3] = 0.0f; }

PropValue::~PropValue() { free_heap(); }

void PropValue::free_heap() {
    if (type == Type::Matrix) {
        delete[] u_.mat;
        u_.mat = nullptr;
    } else if (type == Type::Array) {
        delete[] u_.arr.data;
        u_.arr.data = nullptr;
        u_.arr.count = 0;
    }
}

PropValue::PropValue(const PropValue& o) : type(o.type) {
    switch (type) {
        case Type::Float:
        case Type::Int:
        case Type::Vector:
            std::memcpy(u_.vec, o.u_.vec, sizeof u_.vec);
            break;
        case Type::Texture:
            u_.tex = o.u_.tex;
            break;
        case Type::Matrix:
            if (o.u_.mat) {
                u_.mat = new float[16];
                std::memcpy(u_.mat, o.u_.mat, 16 * sizeof(float));
            } else {
                u_.mat = nullptr;
            }
            break;
        case Type::Array:
            u_.arr.count = o.u_.arr.count;
            if (o.u_.arr.data && o.u_.arr.count > 0) {
                u_.arr.data = new float[o.u_.arr.count];
                std::memcpy(u_.arr.data, o.u_.arr.data, size_t(o.u_.arr.count) * sizeof(float));
            } else {
                u_.arr.data = nullptr;
            }
            break;
    }
}

PropValue& PropValue::operator=(const PropValue& o) {
    if (this == &o) return *this;
    switch (o.type) {
        case Type::Float:
        case Type::Int:
        case Type::Vector:
            free_heap();
            type = o.type;
            std::memcpy(u_.vec, o.u_.vec, sizeof u_.vec);
            break;
        case Type::Texture:
            free_heap();
            type = Type::Texture;
            u_.tex = o.u_.tex;
            break;
        case Type::Matrix:
            if (o.u_.mat) set_matrix(o.u_.mat);
            else {
                free_heap();
                type = Type::Matrix;
                u_.mat = nullptr;
            }
            break;
        case Type::Array:
            set_array(o.u_.arr.data, size_t(o.u_.arr.count));
            break;
    }
    return *this;
}

PropValue::PropValue(PropValue&& o) noexcept : type(o.type), u_(o.u_) {
    o.type = Type::Float;
    o.u_.vec[0] = o.u_.vec[1] = o.u_.vec[2] = o.u_.vec[3] = 0.0f;
}

PropValue& PropValue::operator=(PropValue&& o) noexcept {
    if (this == &o) return *this;
    free_heap();
    type = o.type;
    u_ = o.u_;
    o.type = Type::Float;
    o.u_.vec[0] = o.u_.vec[1] = o.u_.vec[2] = o.u_.vec[3] = 0.0f;
    return *this;
}

float PropValue::vec_component(int idx) const {
    if (idx < 0 || idx >= 4) return 0.0f;
    if (type == Type::Float || type == Type::Int || type == Type::Vector) return u_.vec[idx];
    if (type == Type::Matrix && u_.mat) return u_.mat[idx];
    return 0.0f;
}

void PropValue::copy_vec4(float dst[4]) const {
    if (type == Type::Float || type == Type::Int || type == Type::Vector) {
        std::memcpy(dst, u_.vec, 16);
    } else if (type == Type::Matrix && u_.mat) {
        std::memcpy(dst, u_.mat, 16);
    } else {
        dst[0] = dst[1] = dst[2] = dst[3] = 0.0f;
    }
}

void PropValue::copy_matrix(float dst[16]) const {
    if (type == Type::Matrix && u_.mat) {
        std::memcpy(dst, u_.mat, 64);
    } else if (type == Type::Float || type == Type::Int || type == Type::Vector) {
        std::memcpy(dst, u_.vec, 16);
        std::memset(dst + 4, 0, 48);
    } else {
        std::memset(dst, 0, 64);
    }
}

void PropValue::copy_st(float dst[4]) const {
    if (type == Type::Texture) {
        std::memcpy(dst, u_.tex.st, 16);
    } else {
        dst[0] = 1.0f;
        dst[1] = 1.0f;
        dst[2] = 0.0f;
        dst[3] = 0.0f;
    }
}

size_t PropValue::heap_bytes() const {
    if (type == Type::Matrix && u_.mat) return 16 * sizeof(float);
    if (type == Type::Array && u_.arr.data) return size_t(u_.arr.count) * sizeof(float);
    return 0;
}

void PropValue::set_float(float f) {
    free_heap();
    type = Type::Float;
    u_.vec[0] = u_.vec[1] = u_.vec[2] = u_.vec[3] = f;
}

void PropValue::set_vector(const float v[4]) {
    free_heap();
    type = Type::Vector;
    std::memcpy(u_.vec, v, 16);
}

void PropValue::set_matrix(const float m[16]) {
    if (type != Type::Matrix) {
        free_heap();
        type = Type::Matrix;
        u_.mat = new float[16];
    } else if (!u_.mat) {
        u_.mat = new float[16];
    }
    std::memcpy(u_.mat, m, 64);
}

void PropValue::set_texture(Texture* t, const float st[4]) {
    free_heap();
    type = Type::Texture;
    u_.tex.ptr = t;
    std::memcpy(u_.tex.st, st, 16);
}

void PropValue::set_array(const float* values, size_t floats) {
    const uint32_t n = uint32_t(floats);
    if (type == Type::Array && u_.arr.count == n) {
        if (n > 0 && values) std::memcpy(u_.arr.data, values, size_t(n) * sizeof(float));
        return;
    }
    free_heap();
    type = Type::Array;
    u_.arr.count = n;
    if (n > 0) {
        u_.arr.data = new float[n];
        if (values) std::memcpy(u_.arr.data, values, size_t(n) * sizeof(float));
        else std::memset(u_.arr.data, 0, size_t(n) * sizeof(float));
    } else {
        u_.arr.data = nullptr;
    }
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

PropValue& PropertySheet::find_or_add(int32_t id) {
    if (PropValue* v = find(id)) return *v;
    props_.emplace_back(id, PropValue());
    return props_.back().second;
}

void PropertySheet::set_float(int32_t id, float f) { find_or_add(id).set_float(f); }

void PropertySheet::set_vector(int32_t id, const float f[4]) { find_or_add(id).set_vector(f); }

void PropertySheet::set_matrix(int32_t id, const float m[16]) { find_or_add(id).set_matrix(m); }

void PropertySheet::set_texture(int32_t id, Texture* t) {
    PropValue& v = find_or_add(id);
    float st[4] = {1, 1, 0, 0};
    v.copy_st(st);
    v.set_texture(t, st);
}

void PropertySheet::set_texture_st(int32_t id, const float st[4]) {
    PropValue& v = find_or_add(id);
    Texture* t = v.texture();
    v.set_texture(t, st);
}

void PropertySheet::set_array(int32_t id, const float* values, size_t floats) {
    find_or_add(id).set_array(values, floats);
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
        if (p.second.texture() == t) p.second.clear_texture();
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
