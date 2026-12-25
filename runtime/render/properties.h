// Shader property names and values.
//
// Shader.PropertyToID: one global table of names for the whole run; the same name always maps
// to the same id and different names to different ids, and the ids are small non-negative
// integers handed out in first-use order (Unity's FastPropertyName table, which also starts with
// its built-in names). Id 0 is never a real name here.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace radical::render {

class Texture;

int32_t property_id(std::string_view name);
int32_t property_id_utf16(const uint16_t* data, int32_t length);
const std::string& property_name(int32_t id);

struct PropValue {
    enum class Type : uint8_t { Float, Int, Vector, Matrix, Texture, Array };

    PropValue();
    ~PropValue();
    PropValue(const PropValue& o);
    PropValue& operator=(const PropValue& o);
    PropValue(PropValue&& o) noexcept;
    PropValue& operator=(PropValue&& o) noexcept;

    Type type() const { return type_; }
    float as_float() const { return vec_component(0); }
    int32_t as_int() const { return type_ == Type::Int ? u_.int_val : int32_t(vec_component(0)); }
    float vec_component(int idx) const;
    void copy_vec4(float dst[4]) const;
    void copy_matrix(float dst[16]) const;
    Texture* texture() const { return type_ == Type::Texture ? u_.tex.ptr : nullptr; }
    void clear_texture() {
        if (type_ == Type::Texture) u_.tex.ptr = nullptr;
    }
    void copy_st(float dst[4]) const;
    const float* array_data() const { return type_ == Type::Array ? u_.arr.data : nullptr; }
    size_t array_size() const { return type_ == Type::Array ? size_t(u_.arr.count) : 0; }
    size_t heap_bytes() const;
    bool bit_equals(const PropValue& o) const {
        if (type_ != o.type_) return false;
        switch (type_) {
            case Type::Float:
            case Type::Vector:
                return std::memcmp(u_.vec, o.u_.vec, sizeof u_.vec) == 0;
            case Type::Int:
                return u_.int_val == o.u_.int_val;
            case Type::Texture:
                return u_.tex.ptr == o.u_.tex.ptr && std::memcmp(u_.tex.st, o.u_.tex.st, sizeof u_.tex.st) == 0;
            case Type::Matrix:
                if (u_.mat == o.u_.mat) return true;
                if (!u_.mat || !o.u_.mat) return false;
                return std::memcmp(u_.mat, o.u_.mat, 16 * sizeof(float)) == 0;
            case Type::Array:
                if (u_.arr.count != o.u_.arr.count) return false;
                if (u_.arr.count == 0 || u_.arr.data == o.u_.arr.data) return true;
                if (!u_.arr.data || !o.u_.arr.data) return false;
                return std::memcmp(u_.arr.data, o.u_.arr.data, size_t(u_.arr.count) * sizeof(float)) == 0;
        }
        return false;
    }

    void set_float(float f);
    void set_int(int32_t v);
    void set_vector(const float v[4]);
    void set_matrix(const float m[16]);
    void set_texture(Texture* t, const float st[4]);
    void set_array(const float* values, size_t floats);

private:
    void free_heap();
    Type type_ = Type::Float;
    union Storage {
        float vec[4];
        int32_t int_val;
        struct {
            Texture* ptr;
            float st[4];
        } tex;
        float* mat;
        struct {
            float* data;
            uint32_t count;
            uint32_t capacity;
        } arr;
    } u_{};
};
static_assert(sizeof(PropValue) <= 32, "PropValue must stay compact");

// A set of named values: a material's properties, a MaterialPropertyBlock, the globals.
class PropertySheet {
public:
    PropertySheet() = default;
    PropertySheet(const PropertySheet& o)
        : props_(o.props_), version_(1), layout_version_(1), texture_version_(1) {}
    PropertySheet& operator=(const PropertySheet& o) {
        if (this != &o) {
            props_ = o.props_;
            ++version_;
            bump_layout_version();
            bump_texture_version();
        }
        return *this;
    }
    PropertySheet(PropertySheet&& o) noexcept
        : props_(std::move(o.props_)), version_(1), layout_version_(1), texture_version_(1) {
        ++o.version_;
        o.bump_layout_version();
        o.bump_texture_version();
    }
    PropertySheet& operator=(PropertySheet&& o) noexcept {
        if (this != &o) {
            props_ = std::move(o.props_);
            ++version_;
            bump_layout_version();
            bump_texture_version();
            ++o.version_;
            o.bump_layout_version();
            o.bump_texture_version();
        }
        return *this;
    }

    size_t find_index(int32_t id) const {
        const size_t idx = lower_bound_index(id);
        return (idx < props_.size() && props_[idx].first == id) ? idx : SIZE_MAX;
    }
    const PropValue* find(int32_t id) const {
        const size_t idx = lower_bound_index(id);
        return (idx < props_.size() && props_[idx].first == id) ? &props_[idx].second : nullptr;
    }
    void set_float(int32_t id, float v);
    void set_int(int32_t id, int32_t v);
    void set_vector(int32_t id, const float v[4]);
    void set_matrix(int32_t id, const float m[16]);
    void set_texture(int32_t id, Texture* t);
    void set_texture_st(int32_t id, const float st[4]);
    void set_array(int32_t id, const float* values, size_t floats);
    void set_value(int32_t id, const PropValue& value);
    bool erase(int32_t id);
    void clear() {
        if (!props_.empty()) {
            props_.clear();
            ++version_;
            bump_layout_version();
            bump_texture_version();
        }
    }
    void shrink_to_fit() { props_.shrink_to_fit(); }
    bool empty() const { return props_.empty(); }
    // Monotonic counter bumped whenever the sheet's entries or values change; starts at 1 so
    // caches initialized to 0 miss on first query.
    uint64_t version() const { return version_; }
    // Monotonic counter bumped only when entry keys or value types change (insert/erase/clear/
    // reassign/type switch). In-place value updates leave indices into all() and value types stable.
    uint64_t layout_version() const { return uint64_t(layout_version_); }
    // Monotonic counter bumped only when texture entries, texture _ST values, or existing slot types
    // change (set_texture/set_texture_st/forget_texture/erase/clear/reassign/type switch). Pure
    // scalar/vector/matrix/array writes leave texture caches hot across frames.
    uint64_t texture_version() const { return uint64_t(texture_version_); }
    // Drops references to a texture being destroyed.
    void forget_texture(const Texture* t);
    // Drops references to any texture in `sorted` (ascending pointers).
    void forget_textures(const std::vector<const Texture*>& sorted);
    const std::vector<std::pair<int32_t, PropValue>>& all() const { return props_; }

private:
    size_t lower_bound_index(int32_t id) const {
        const size_t n = props_.size();
        if (n <= 8) {
            size_t i = 0;
            while (i < n && props_[i].first < id) i++;
            return i;
        }
        size_t lo = 0, hi = n;
        while (lo < hi) {
            const size_t mid = lo + ((hi - lo) >> 1);
            if (props_[mid].first < id) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }
    void bump_layout_version() noexcept {
        if (++layout_version_ == 0u) ++layout_version_;
    }
    void bump_texture_version() noexcept {
        if (++texture_version_ == 0u) ++texture_version_;
    }
    PropValue& find_or_add(int32_t id);
    std::vector<std::pair<int32_t, PropValue>> props_;  // sorted by property id: O(log N) lookup, compact layout
    uint64_t version_ = 1;
    uint32_t layout_version_ = 1;
    uint32_t texture_version_ = 1;
};

PropertySheet& global_properties();
const std::vector<std::string>& global_keywords();
void enable_global_keyword(const std::string& kw);
void disable_global_keyword(const std::string& kw);
bool is_global_keyword_enabled(const std::string& kw);
// Bumped whenever the global keywords change: caches of what they select compare it.
uint64_t global_keywords_generation();

}  // namespace radical::render
