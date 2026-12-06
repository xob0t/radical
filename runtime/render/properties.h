// Shader property names and values.
//
// Shader.PropertyToID: one global table of names for the whole run; the same name always maps
// to the same id and different names to different ids, and the ids are small non-negative
// integers handed out in first-use order (Unity's FastPropertyName table, which also starts with
// its built-in names). Id 0 is never a real name here.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace radical::render {

class Texture;

int32_t property_id(const std::string& name);
const std::string& property_name(int32_t id);

struct PropValue {
    enum class Type : uint8_t { Float, Int, Vector, Matrix, Texture, Array };
    Type type = Type::Float;
    float v[16] = {};
    std::vector<float> array;  // vector, float and matrix arrays: 4 floats per vector
    Texture* texture = nullptr;
    float st[4] = {1, 1, 0, 0};  // textures: scale and offset (_ST)
};

// A set of named values: a material's properties, a MaterialPropertyBlock, the globals.
class PropertySheet {
public:
    PropValue* find(int32_t id) {
        const int32_t* k = keys_.data();
        const size_t n = keys_.size();
        for (size_t i = 0; i < n; i++)
            if (k[i] == id) return &props_[i].second;
        return nullptr;
    }
    const PropValue* find(int32_t id) const {
        const int32_t* k = keys_.data();
        const size_t n = keys_.size();
        for (size_t i = 0; i < n; i++)
            if (k[i] == id) return &props_[i].second;
        return nullptr;
    }
    PropValue& set(int32_t id, PropValue::Type type);
    void set_float(int32_t id, float v);
    void set_vector(int32_t id, const float v[4]);
    void set_matrix(int32_t id, const float m[16]);
    void set_texture(int32_t id, Texture* t);
    void set_texture_st(int32_t id, const float st[4]);
    void set_array(int32_t id, const float* values, size_t floats);
    bool erase(int32_t id);
    void clear() {
        keys_.clear();
        props_.clear();
    }
    bool empty() const { return props_.empty(); }
    // Drops references to a texture being destroyed.
    void forget_texture(const Texture* t);
    const std::vector<std::pair<int32_t, PropValue>>& all() const { return props_; }

private:
    std::vector<int32_t> keys_;                         // compact parallel keys for cache-friendly find()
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
