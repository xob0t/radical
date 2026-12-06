// Shader property names and values.
//
// Shader.PropertyToID: one global table of names for the whole run; the same name always maps
// to the same id and different names to different ids, and the ids are small non-negative
// integers handed out in first-use order (Unity's FastPropertyName table, which also starts with
// its built-in names). Id 0 is never a real name here.
#pragma once

#include <cstdint>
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

    void set_float(float f);
    void set_vector(const float v[4]);
    void set_matrix(const float m[16]);
    void set_texture(Texture* t, const float st[4]);
    void set_array(const float* values, size_t floats);

private:
    void free_heap();
    Type type_ = Type::Float;
    union Storage {
        float vec[4];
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
    PropValue* find(int32_t id) {
        for (auto& p : props_)
            if (p.first == id) return &p.second;
        return nullptr;
    }
    const PropValue* find(int32_t id) const {
        for (const auto& p : props_)
            if (p.first == id) return &p.second;
        return nullptr;
    }
    void set_float(int32_t id, float v);
    void set_vector(int32_t id, const float v[4]);
    void set_matrix(int32_t id, const float m[16]);
    void set_texture(int32_t id, Texture* t);
    void set_texture_st(int32_t id, const float st[4]);
    void set_array(int32_t id, const float* values, size_t floats);
    bool erase(int32_t id);
    void clear() { props_.clear(); }
    void shrink_to_fit() { props_.shrink_to_fit(); }
    bool empty() const { return props_.empty(); }
    // Drops references to a texture being destroyed.
    void forget_texture(const Texture* t);
    const std::vector<std::pair<int32_t, PropValue>>& all() const { return props_; }

private:
    PropValue& find_or_add(int32_t id);
    std::vector<std::pair<int32_t, PropValue>> props_;  // few entries: a vector beats a map
};

PropertySheet& global_properties();
const std::vector<std::string>& global_keywords();
void enable_global_keyword(const std::string& kw);
void disable_global_keyword(const std::string& kw);
bool is_global_keyword_enabled(const std::string& kw);
// Bumped whenever the global keywords change: caches of what they select compare it.
uint64_t global_keywords_generation();

}  // namespace radical::render
