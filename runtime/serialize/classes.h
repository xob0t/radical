// Typed bindings for the native classes milestone 1 needs. Each struct names the fields it wants
// in a FieldTable (classes.cpp); program.h turns that plus the file's type tree into a read
// program, so the same struct loads from any Unity version whose tree has the fields.
// Members keep their initializers as defaults when a version lacks a field.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "serialize/program.h"

namespace radical::serialize::unity {

struct PPtr {
    int32_t file_id = 0;  // 0 = same file, n = externals[n - 1]
    int64_t path_id = 0;
    bool null() const { return path_id == 0; }
    static const FieldTable kFields;
};

struct Vector2 { float x = 0, y = 0; static const FieldTable kFields; };
struct Vector3 { float x = 0, y = 0, z = 0; static const FieldTable kFields; };
struct Quaternion { float x = 0, y = 0, z = 0, w = 1; static const FieldTable kFields; };
struct Color { float r = 0, g = 0, b = 0, a = 0; static const FieldTable kFields; };
struct Rect { float x = 0, y = 0, width = 1, height = 1; static const FieldTable kFields; };

// Data stored outside the object: StreamingInfo (path, offset, size) or StreamedResource
// (m_Source, m_Offset, m_Size). The path names a .resS/.resource file; empty = not streamed.
struct StreamRef {
    std::string path;
    uint64_t offset = 0;
    uint64_t size = 0;
    bool empty() const { return path.empty() || size == 0; }
    static const FieldTable kFields;
};

struct GameObject {
    static constexpr int32_t kClassId = 1;
    std::vector<PPtr> components;
    uint32_t layer = 0;
    std::string name;
    uint16_t tag = 0;
    bool active = true;
    static const FieldTable kFields;
};

struct Transform {
    static constexpr int32_t kClassId = 4;
    PPtr game_object;
    Quaternion local_rotation;
    Vector3 local_position;
    Vector3 local_scale{1, 1, 1};
    std::vector<PPtr> children;
    PPtr father;
    static const FieldTable kFields;
};

struct RectTransform {
    static constexpr int32_t kClassId = 224;
    PPtr game_object;
    Quaternion local_rotation;
    Vector3 local_position;
    Vector3 local_scale{1, 1, 1};
    std::vector<PPtr> children;
    PPtr father;
    Vector2 anchor_min{0.5f, 0.5f};
    Vector2 anchor_max{0.5f, 0.5f};
    Vector2 anchored_position{0, 0};
    Vector2 size_delta{100, 100};
    Vector2 pivot{0.5f, 0.5f};
    static const FieldTable kFields;
};

struct PlayableDirector {
    static constexpr int32_t kClassId = 320;
    PPtr game_object;
    bool enabled = true;
    PPtr playable_asset;
    int32_t initial_state = 1;
    int32_t wrap_mode = 2;
    int32_t update_mode = 1;
    double initial_time = 0.0;
    struct Binding {
        PPtr key;
        PPtr value;
        static const FieldTable kFields;
    };
    std::vector<Binding> scene_bindings;
    // m_ExposedReferences: what each ExposedReference name (a PropertyName, serialized as a string) resolves to.
    struct ExposedReference {
        std::string name;
        PPtr value;
        static const FieldTable kFields;
    };
    struct ExposedReferenceTable {
        std::vector<ExposedReference> references;
        static const FieldTable kFields;
    };
    ExposedReferenceTable exposed_references;
    static const FieldTable kFields;
};

struct Camera {
    static constexpr int32_t kClassId = 20;
    PPtr game_object;
    bool enabled = true;
    uint32_t clear_flags = 1;
    Color background_color{0.19215687f, 0.3019608f, 0.4745098f, 0};
    Rect viewport_rect;
    float near_clip = 0.3f;
    float far_clip = 1000.0f;
    float field_of_view = 60.0f;
    bool orthographic = false;
    float orthographic_size = 5.0f;
    float depth = 0;
    uint32_t culling_mask = 0xFFFFFFFFu;
    PPtr target_texture;
    int32_t target_display = 0;
    bool allow_hdr = true;  // m_HDR
    int32_t rendering_path = -1;  // m_RenderingPath (UsePlayerSettings)
    static const FieldTable kFields;
};

struct MonoBehaviour {
    static constexpr int32_t kClassId = 114;
    PPtr game_object;
    bool enabled = true;
    PPtr script;
    std::string name;
    // The managed fields after the native header, for the managed deserializer.
    std::vector<uint8_t> raw;
    static const FieldTable kFields;
};

struct MonoScript {
    static constexpr int32_t kClassId = 115;
    std::string name;
    int32_t execution_order = 0;
    std::string class_name;
    std::string name_space;
    std::string assembly_name;
    static const FieldTable kFields;
};

struct TextAsset {
    static constexpr int32_t kClassId = 49;
    std::string name;
    std::string bytes;  // m_Script: the file's bytes (text or binary)
    static const FieldTable kFields;
};

struct Texture2D {
    static constexpr int32_t kClassId = 28;
    std::string name;
    int32_t width = 0;
    int32_t height = 0;
    uint32_t complete_image_size = 0;
    int32_t texture_format = 0;
    int32_t mip_count = 1;
    bool is_readable = false;
    int32_t image_count = 1;
    int32_t texture_dimension = 2;
    int32_t filter_mode = 1;
    int32_t aniso = 1;
    float mip_bias = 0;
    int32_t wrap_u = 0;
    int32_t wrap_v = 0;
    int32_t wrap_w = 0;
    int32_t color_space = 1;
    BlobRef image_data;    // inline pixels ("image data"); size 0 when streamed
    StreamRef stream_data; // streamed pixels (m_StreamData)
    static const FieldTable kFields;
};

// A Cubemap has the Texture2D header and pixel storage. Its trailing m_SourceTextures
// are import references, not the faces sampled by a player.
struct Cubemap : Texture2D {
    static constexpr int32_t kClassId = 89;
    static const FieldTable kFields;
};

struct Shader {
    static constexpr int32_t kClassId = 48;
    std::string name;  // m_ParsedForm.m_Name: the shader's own name, e.g. "Unlit/CRTShader"
    static const FieldTable kFields;
};

struct TexEnv {
    PPtr texture;
    Vector2 scale{1, 1};
    Vector2 offset;
    static const FieldTable kFields;
};

struct Material {
    static constexpr int32_t kClassId = 21;
    std::string name;
    PPtr shader;
    std::vector<std::string> valid_keywords;  // m_ValidKeywords (2021.2+)
    std::string shader_keywords;              // m_ShaderKeywords, space-separated (before 2021.2)
    int32_t custom_render_queue = -1;
    struct TexProp { std::string name; TexEnv value; static const FieldTable kFields; };
    struct IntProp { std::string name; int32_t value = 0; static const FieldTable kFields; };
    struct FloatProp { std::string name; float value = 0; static const FieldTable kFields; };
    struct ColorProp { std::string name; Color value; static const FieldTable kFields; };
    std::vector<TexProp> tex_envs;
    std::vector<IntProp> ints;
    std::vector<FloatProp> floats;
    std::vector<ColorProp> colors;
    static const FieldTable kFields;
};

struct Mesh {
    static constexpr int32_t kClassId = 43;
    std::string name;
    static const FieldTable kFields;
};

struct AudioClip {
    static constexpr int32_t kClassId = 83;
    std::string name;
    int32_t load_type = 0;  // 0 decompress on load, 1 compressed in memory, 2 streaming
    int32_t channels = 0;
    int32_t frequency = 0;
    int32_t bits_per_sample = 0;
    float length = 0;
    bool preload_audio_data = true;
    bool load_in_background = false;
    StreamRef resource;  // m_Resource: the encoded audio in a .resource file
    int32_t compression_format = 0;
    static const FieldTable kFields;
};

struct PlayerSettings {
    static constexpr int32_t kClassId = 129;
    std::string company_name;
    std::string product_name;
    int32_t default_screen_width = 1024;
    int32_t default_screen_height = 768;
    static const FieldTable kFields;
};

struct TimeManager {
    static constexpr int32_t kClassId = 5;
    // Unity 2022+: "Fixed Timestep" is a RationalTime (count / rate); older versions store a float.
    int64_t fixed_count = 0;
    uint32_t fixed_rate_numerator = 0;
    uint32_t fixed_rate_denominator = 0;
    float fixed_timestep_float = 0.02f;
    float maximum_timestep = 0.3333333f;
    float time_scale = 1.0f;
    float maximum_particle_timestep = 0.03f;
    double fixed_timestep() const;
    static const FieldTable kFields;
};

struct QualitySettings {
    static constexpr int32_t kClassId = 47;
    int32_t current_quality = 0;
    struct Cascades {
        int32_t count = 1;
        int32_t projection = 1;  // CloseFit, StableFit
        int32_t resolution = 2;  // Low, Medium, High, VeryHigh
        float split2 = 1.0f / 3;
        Vector3 split4{1.0f / 15, 0.2f, 7.0f / 15};
    };
    struct Level {
        std::string name;
        int32_t vsync_count = 1;
        int32_t pixel_light_count = 4;
        float shadow_distance = 150.0f;
        int32_t anisotropic_textures = 1;  // Disable, Enable (per texture), ForceEnable
        Cascades cascades{};
        static const FieldTable kFields;
    };
    std::vector<Level> levels;
    int32_t current_vsync() const;
    static const FieldTable kFields;
};

struct InputAxis {
    std::string name;
    std::string descriptive_name;
    std::string descriptive_negative_name;
    std::string negative_button;
    std::string positive_button;
    std::string alt_negative_button;
    std::string alt_positive_button;
    float gravity = 0;
    float dead = 0;
    float sensitivity = 0;
    bool snap = false;
    bool invert = false;
    int32_t type = 0;  // 0 key/mouse button, 1 mouse movement, 2 joystick axis
    int32_t axis = 0;
    int32_t joy_num = 0;
    static const FieldTable kFields;
};

struct InputManager {
    static constexpr int32_t kClassId = 13;
    std::vector<InputAxis> axes;
    static const FieldTable kFields;
};

struct BuildSettings {
    static constexpr int32_t kClassId = 141;
    std::vector<std::string> scenes;
    std::string version;
    static const FieldTable kFields;
};

struct ResourceManager {
    static constexpr int32_t kClassId = 147;
    struct Entry { std::string path; PPtr object; static const FieldTable kFields; };
    std::vector<Entry> container;
    static const FieldTable kFields;
};

struct AssetBundle {
    static constexpr int32_t kClassId = 142;
    struct AssetInfo {
        int32_t preload_index = 0;
        int32_t preload_size = 0;
        PPtr asset;
        static const FieldTable kFields;
    };
    struct ContainerEntry {
        std::string path;
        AssetInfo info;
        static const FieldTable kFields;
    };
    struct SceneHashEntry {
        std::string path;
        std::string hash;
        static const FieldTable kFields;
    };
    std::string name;
    std::vector<PPtr> preload_table;
    std::vector<ContainerEntry> container;
    AssetInfo main_asset;
    std::string asset_bundle_name;
    std::vector<std::string> dependencies;
    bool is_streamed_scene = false;
    std::vector<SceneHashEntry> scene_hashes;
    static const FieldTable kFields;
};

// For the dump tool: names of the classes above, by class id; nullptr if not bound.
const char* bound_class_name(int32_t class_id);

}  // namespace radical::serialize::unity
