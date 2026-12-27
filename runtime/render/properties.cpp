#include "render/properties.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <unordered_map>

namespace radical::render {

namespace {

struct NameTable {
    std::deque<std::string> names;  // pointer-stable so string_view keys in ids stay valid forever
    std::unordered_map<std::string_view, int32_t> ids;
    NameTable() {
        names.push_back("");  // id 0: no name
        // Unity's table starts with its built-in names; ours with the ones drawing uses most.
        for (const char* n : {"_MainTex", "_Color", "unity_ObjectToWorld", "unity_WorldToObject", "unity_MatrixVP",
                              "unity_MatrixV", "glstate_matrix_projection", "_Time", "_ProjectionParams", "_ScreenParams"})
            add(n);
    }
    int32_t add(std::string_view n) {
        auto it = ids.find(n);
        if (it != ids.end()) return it->second;
        int32_t id = int32_t(names.size());
        names.emplace_back(n);
        ids.emplace(std::string_view(names.back()), id);
        return id;
    }
};

NameTable& table() {
    static NameTable t;
    return t;
}

}  // namespace

int32_t property_id(std::string_view name) { return table().add(name); }

int32_t property_id_utf16(const uint16_t* data, int32_t length) {
    if (!data || length <= 0) return table().add(std::string_view{});
    if (length <= 256) {
        char buf[256];
        bool ascii = true;
        for (int32_t i = 0; i < length; i++) {
            const uint16_t ch = data[i];
            if (ch >= 0x80u) {
                ascii = false;
                break;
            }
            buf[i] = char(ch);
        }
        if (ascii) return table().add(std::string_view(buf, size_t(length)));
    }
    std::string utf8;
    utf8.reserve(size_t(length));
    for (int32_t i = 0; i < length; i++) {
        uint32_t cp = data[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < length) {
            uint32_t lo = data[i + 1];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                i++;
            }
        }
        if (cp < 0x80u) {
            utf8.push_back(char(cp));
        } else if (cp < 0x800u) {
            utf8.push_back(char(0xC0u | (cp >> 6)));
            utf8.push_back(char(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            utf8.push_back(char(0xE0u | (cp >> 12)));
            utf8.push_back(char(0x80u | ((cp >> 6) & 0x3Fu)));
            utf8.push_back(char(0x80u | (cp & 0x3Fu)));
        } else {
            utf8.push_back(char(0xF0u | (cp >> 18)));
            utf8.push_back(char(0x80u | ((cp >> 12) & 0x3Fu)));
            utf8.push_back(char(0x80u | ((cp >> 6) & 0x3Fu)));
            utf8.push_back(char(0x80u | (cp & 0x3Fu)));
        }
    }
    return table().add(utf8);
}

const std::string& property_name(int32_t id) {
    NameTable& t = table();
    if (id < 0 || size_t(id) >= t.names.size()) return t.names[0];
    return t.names[size_t(id)];
}

PropValue::PropValue() { u_.vec[0] = u_.vec[1] = u_.vec[2] = u_.vec[3] = 0.0f; }

PropValue::~PropValue() { free_heap(); }

void PropValue::free_heap() {
    if (type_ == Type::Matrix) {
        delete[] u_.mat;
        u_.mat = nullptr;
    } else if (type_ == Type::Array) {
        delete[] u_.arr.data;
        u_.arr.data = nullptr;
        u_.arr.count = 0;
        u_.arr.capacity = 0;
    }
}

PropValue::PropValue(const PropValue& o) : type_(o.type_) {
    switch (type_) {
        case Type::Float:
        case Type::Vector:
            std::memcpy(u_.vec, o.u_.vec, sizeof u_.vec);
            break;
        case Type::Int:
            u_.int_val = o.u_.int_val;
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
                u_.arr.capacity = o.u_.arr.count;
                std::memcpy(u_.arr.data, o.u_.arr.data, size_t(o.u_.arr.count) * sizeof(float));
            } else {
                u_.arr.data = nullptr;
                u_.arr.capacity = 0;
            }
            break;
    }
}

PropValue& PropValue::operator=(const PropValue& o) {
    if (this == &o) return *this;
    switch (o.type_) {
        case Type::Float:
        case Type::Vector:
            free_heap();
            type_ = o.type_;
            std::memcpy(u_.vec, o.u_.vec, sizeof u_.vec);
            break;
        case Type::Int:
            free_heap();
            type_ = Type::Int;
            u_.int_val = o.u_.int_val;
            break;
        case Type::Texture:
            free_heap();
            type_ = Type::Texture;
            u_.tex = o.u_.tex;
            break;
        case Type::Matrix:
            if (o.u_.mat) set_matrix(o.u_.mat);
            else {
                free_heap();
                type_ = Type::Matrix;
                u_.mat = nullptr;
            }
            break;
        case Type::Array:
            set_array(o.u_.arr.data, size_t(o.u_.arr.count));
            break;
    }
    return *this;
}

PropValue::PropValue(PropValue&& o) noexcept : type_(o.type_), u_(o.u_) {
    o.type_ = Type::Float;
    o.u_.vec[0] = o.u_.vec[1] = o.u_.vec[2] = o.u_.vec[3] = 0.0f;
}

PropValue& PropValue::operator=(PropValue&& o) noexcept {
    if (this == &o) return *this;
    free_heap();
    type_ = o.type_;
    u_ = o.u_;
    o.type_ = Type::Float;
    o.u_.vec[0] = o.u_.vec[1] = o.u_.vec[2] = o.u_.vec[3] = 0.0f;
    return *this;
}

float PropValue::vec_component(int idx) const {
    if (idx < 0 || idx >= 4) return 0.0f;
    if (type_ == Type::Float || type_ == Type::Vector) return u_.vec[idx];
    if (type_ == Type::Int) return float(u_.int_val);
    if (type_ == Type::Matrix && u_.mat) return u_.mat[idx];
    return 0.0f;
}

void PropValue::copy_vec4(float dst[4]) const {
    if (type_ == Type::Float || type_ == Type::Vector) {
        std::memcpy(dst, u_.vec, 16);
    } else if (type_ == Type::Int) {
        const float f = float(u_.int_val);
        dst[0] = dst[1] = dst[2] = dst[3] = f;
    } else if (type_ == Type::Matrix && u_.mat) {
        std::memcpy(dst, u_.mat, 16);
    } else {
        dst[0] = dst[1] = dst[2] = dst[3] = 0.0f;
    }
}

void PropValue::copy_matrix(float dst[16]) const {
    if (type_ == Type::Matrix && u_.mat) {
        std::memcpy(dst, u_.mat, 64);
    } else if (type_ == Type::Float || type_ == Type::Vector) {
        std::memcpy(dst, u_.vec, 16);
        std::memset(dst + 4, 0, 48);
    } else if (type_ == Type::Int) {
        const float f = float(u_.int_val);
        dst[0] = dst[1] = dst[2] = dst[3] = f;
        std::memset(dst + 4, 0, 48);
    } else {
        std::memset(dst, 0, 64);
    }
}

void PropValue::copy_st(float dst[4]) const {
    if (type_ == Type::Texture) {
        std::memcpy(dst, u_.tex.st, 16);
    } else {
        dst[0] = 1.0f;
        dst[1] = 1.0f;
        dst[2] = 0.0f;
        dst[3] = 0.0f;
    }
}

size_t PropValue::heap_bytes() const {
    if (type_ == Type::Matrix && u_.mat) return 16 * sizeof(float);
    if (type_ == Type::Array && u_.arr.data) return size_t(u_.arr.capacity) * sizeof(float);
    return 0;
}

void PropValue::set_float(float f) {
    free_heap();
    type_ = Type::Float;
    u_.vec[0] = u_.vec[1] = u_.vec[2] = u_.vec[3] = f;
}

void PropValue::set_int(int32_t v) {
    free_heap();
    type_ = Type::Int;
    u_.int_val = v;
}

void PropValue::set_vector(const float v[4]) {
    free_heap();
    type_ = Type::Vector;
    std::memcpy(u_.vec, v, 16);
}

void PropValue::set_matrix(const float m[16]) {
    if (type_ == Type::Matrix && u_.mat) {
        std::memcpy(u_.mat, m, 64);
        return;
    }
    float* buf = new float[16];
    std::memcpy(buf, m, 64);
    free_heap();
    type_ = Type::Matrix;
    u_.mat = buf;
}

void PropValue::set_texture(Texture* t, const float st[4]) {
    free_heap();
    type_ = Type::Texture;
    u_.tex.ptr = t;
    std::memcpy(u_.tex.st, st, 16);
}

void PropValue::set_array(const float* values, size_t floats) {
    const uint32_t n = uint32_t(floats);
    if (type_ == Type::Array && n <= u_.arr.capacity) {
        u_.arr.count = n;
        if (n > 0) {
            if (values) std::memcpy(u_.arr.data, values, size_t(n) * sizeof(float));
            else std::memset(u_.arr.data, 0, size_t(n) * sizeof(float));
        }
        return;
    }
    float* buf = nullptr;
    if (n > 0) {
        buf = new float[n];
        if (values) std::memcpy(buf, values, size_t(n) * sizeof(float));
        else std::memset(buf, 0, size_t(n) * sizeof(float));
    }
    free_heap();
    type_ = Type::Array;
    u_.arr.data = buf;
    u_.arr.count = n;
    u_.arr.capacity = n;
}

PropValue& PropertySheet::find_or_add(int32_t id) {
    const size_t idx = lower_bound_index(id);
    if (idx < props_.size() && props_[idx].first == id) return props_[idx].second;
    auto it = props_.emplace(props_.begin() + ptrdiff_t(idx), id, PropValue());
    record_slot_insert(idx, id);
    bump_layout_version();
    return it->second;
}

void PropertySheet::set_float(int32_t id, float f) {
    const size_t idx = lower_bound_index(id);
    if (idx < props_.size() && props_[idx].first == id) {
        PropValue& v = props_[idx].second;
        if (v.type() == PropValue::Type::Float) {
            const float cur = v.as_float();
            if (std::memcmp(&cur, &f, sizeof f) == 0) return;
        } else {
            bump_layout_version();
            bump_texture_version();
        }
        v.set_float(f);
        bump_version();
        record_slot_update(idx, id);
        return;
    }
    auto it = props_.emplace(props_.begin() + ptrdiff_t(idx), id, PropValue());
    it->second.set_float(f);
    bump_version();
    record_slot_insert(idx, id);
    bump_layout_version();
}

void PropertySheet::set_int(int32_t id, int32_t iv) {
    const size_t idx = lower_bound_index(id);
    if (idx < props_.size() && props_[idx].first == id) {
        PropValue& v = props_[idx].second;
        if (v.type() == PropValue::Type::Int) {
            if (v.as_int() == iv) return;
        } else {
            bump_layout_version();
            bump_texture_version();
        }
        v.set_int(iv);
        bump_version();
        record_slot_update(idx, id);
        return;
    }
    auto it = props_.emplace(props_.begin() + ptrdiff_t(idx), id, PropValue());
    it->second.set_int(iv);
    bump_version();
    record_slot_insert(idx, id);
    bump_layout_version();
}

void PropertySheet::set_vector(int32_t id, const float f[4]) {
    const size_t idx = lower_bound_index(id);
    if (idx < props_.size() && props_[idx].first == id) {
        PropValue& v = props_[idx].second;
        if (v.type() == PropValue::Type::Vector) {
            float cur[4];
            v.copy_vec4(cur);
            if (std::memcmp(cur, f, sizeof cur) == 0) return;
        } else {
            bump_layout_version();
            bump_texture_version();
        }
        v.set_vector(f);
        bump_version();
        record_slot_update(idx, id);
        return;
    }
    auto it = props_.emplace(props_.begin() + ptrdiff_t(idx), id, PropValue());
    it->second.set_vector(f);
    bump_version();
    record_slot_insert(idx, id);
    bump_layout_version();
}

void PropertySheet::set_matrix(int32_t id, const float m[16]) {
    const size_t idx = lower_bound_index(id);
    if (idx < props_.size() && props_[idx].first == id) {
        PropValue& v = props_[idx].second;
        if (v.type() == PropValue::Type::Matrix) {
            float cur[16];
            v.copy_matrix(cur);
            if (std::memcmp(cur, m, sizeof cur) == 0) return;
        } else {
            bump_layout_version();
            bump_texture_version();
        }
        v.set_matrix(m);
        bump_version();
        record_slot_update(idx, id);
        return;
    }
    auto it = props_.emplace(props_.begin() + ptrdiff_t(idx), id, PropValue());
    it->second.set_matrix(m);
    bump_version();
    record_slot_insert(idx, id);
    bump_layout_version();
}

void PropertySheet::set_texture(int32_t id, Texture* t) {
    const size_t idx = lower_bound_index(id);
    if (idx < props_.size() && props_[idx].first == id) {
        PropValue& v = props_[idx].second;
        const bool was_tex = (v.type() == PropValue::Type::Texture);
        if (was_tex) {
            if (v.texture() == t) return;
        } else {
            bump_layout_version();
        }
        float st[4] = {1, 1, 0, 0};
        v.copy_st(st);
        v.set_texture(t, st);
        bump_version();
        bump_texture_version();
        if (!was_tex) record_slot_update(idx, id);
        return;
    }
    const float st[4] = {1, 1, 0, 0};
    auto it = props_.emplace(props_.begin() + ptrdiff_t(idx), id, PropValue());
    it->second.set_texture(t, st);
    bump_version();
    record_slot_insert(idx, id);
    bump_layout_version();
    bump_texture_version();
}

void PropertySheet::set_texture_st(int32_t id, const float st[4]) {
    const size_t idx = lower_bound_index(id);
    if (idx < props_.size() && props_[idx].first == id) {
        PropValue& v = props_[idx].second;
        if (v.type() == PropValue::Type::Texture) {
            float cur[4];
            v.copy_st(cur);
            if (std::memcmp(cur, st, sizeof cur) == 0) return;
        } else {
            bump_layout_version();
        }
        Texture* t = v.texture();
        v.set_texture(t, st);
        bump_version();
        record_slot_update(idx, id);
        bump_texture_version();
        return;
    }
    auto it = props_.emplace(props_.begin() + ptrdiff_t(idx), id, PropValue());
    it->second.set_texture(nullptr, st);
    bump_version();
    record_slot_insert(idx, id);
    bump_layout_version();
    bump_texture_version();
}

void PropertySheet::set_array(int32_t id, const float* values, size_t floats) {
    const size_t idx = lower_bound_index(id);
    if (idx < props_.size() && props_[idx].first == id) {
        PropValue& v = props_[idx].second;
        if (v.type() == PropValue::Type::Array && v.array_size() == floats) {
            if (floats == 0) return;
            const float* cur = v.array_data();
            if (values) {
                if (cur && std::memcmp(cur, values, floats * sizeof(float)) == 0) return;
            } else if (cur) {
                bool all_zero = true;
                for (size_t i = 0; i < floats; ++i) {
                    uint32_t bits = 0;
                    std::memcpy(&bits, cur + i, sizeof bits);
                    if (bits != 0) {
                        all_zero = false;
                        break;
                    }
                }
                if (all_zero) return;
            }
        } else if (v.type() != PropValue::Type::Array) {
            bump_layout_version();
            bump_texture_version();
        }
        v.set_array(values, floats);
        bump_version();
        record_slot_update(idx, id);
        return;
    }
    auto it = props_.emplace(props_.begin() + ptrdiff_t(idx), id, PropValue());
    it->second.set_array(values, floats);
    bump_version();
    record_slot_insert(idx, id);
    bump_layout_version();
}

void PropertySheet::set_value(int32_t id, const PropValue& value) {
    const size_t idx = lower_bound_index(id);
    if (idx < props_.size() && props_[idx].first == id) {
        PropValue& v = props_[idx].second;
        if (v.bit_equals(value)) return;
        bool val_changed = true;
        if (v.type() != value.type()) {
            bump_layout_version();
            bump_texture_version();
        } else if (value.type() == PropValue::Type::Texture) {
            bump_texture_version();
            float cur_st[4], new_st[4];
            v.copy_st(cur_st);
            value.copy_st(new_st);
            val_changed = (std::memcmp(cur_st, new_st, sizeof cur_st) != 0);
        }
        v = value;
        bump_version();
        if (val_changed) record_slot_update(idx, id);
        return;
    }
    props_.emplace(props_.begin() + ptrdiff_t(idx), id, value);
    bump_version();
    record_slot_insert(idx, id);
    bump_layout_version();
    if (value.type() == PropValue::Type::Texture) bump_texture_version();
}

bool PropertySheet::erase(int32_t id) {
    const size_t idx = lower_bound_index(id);
    if (idx < props_.size() && props_[idx].first == id) {
        props_.erase(props_.begin() + ptrdiff_t(idx));
        bump_version();
        record_slot_erase(idx, id);
        bump_layout_version();
        bump_texture_version();
        return true;
    }
    return false;
}

void PropertySheet::forget_texture(const Texture* t) {
    bool changed = false;
    for (auto& p : props_) {
        if (p.second.texture() == t) {
            p.second.clear_texture();
            changed = true;
        }
    }
    if (changed) {
        bump_version();
        bump_texture_version();
    }
}

void PropertySheet::forget_textures(const std::vector<const Texture*>& sorted) {
    if (sorted.empty() || props_.empty()) return;
    const Texture* lo = sorted.front();
    const Texture* hi = sorted.back();
    const std::less<const Texture*> lt;
    bool changed = false;
    for (auto& p : props_) {
        const Texture* t = p.second.texture();
        if (t && !lt(t, lo) && !lt(hi, t) && std::binary_search(sorted.begin(), sorted.end(), t, lt)) {
            p.second.clear_texture();
            changed = true;
        }
    }
    if (changed) {
        bump_version();
        bump_texture_version();
    }
}

const PropertySheet* PropertySheet::g_global_sheet_ = nullptr;
PropertySheet::GlobalChangeTracker* PropertySheet::g_global_tracker_ = nullptr;

PropertySheet& global_properties() {
    static PropertySheet::GlobalChangeTracker tracker;
    static PropertySheet g;
    if (PropertySheet::g_global_sheet_ != &g) {
        PropertySheet::g_global_tracker_ = &tracker;
        PropertySheet::g_global_sheet_ = &g;
    }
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
