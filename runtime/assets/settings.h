// Project settings from globalgamemanagers: PlayerSettings, TimeManager, QualitySettings,
// InputManager, TagManager, BuildSettings. Read once after assets::open().
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/math.h"
#include "serialize/classes.h"

namespace radical::serialize {
class AssetDatabase;
}

namespace radical::assets {

struct SortingLayer {
    std::string name;
    uint32_t unique_id = 0;
    int32_t order = 0;  // 0-based draw order (index in TagManager.m_SortingLayers)
};

struct Settings {
    bool loaded = false;
    // PlayerSettings
    std::string company_name = "DefaultCompany";
    std::string product_name = "DefaultProduct";
    int32_t default_screen_width = 1024;
    int32_t default_screen_height = 768;
    int32_t active_color_space = 0;  // ColorSpace: 0 Gamma, 1 Linear
    bool run_in_background = false;
    int32_t fullscreen_mode = 1;
    // TimeManager
    bool float_timestep = false;  // legacy TimeManager stores seconds instead of RationalTime
    double fixed_delta_time = 0.02;
    float maximum_delta_time = 1.0f / 3.0f;
    float time_scale = 1;
    float maximum_particle_delta_time = 0.03f;
    // QualitySettings: each level retains its script overrides across switches.
    int32_t quality_level = 0;
    std::string quality_name;
    std::vector<serialize::unity::QualitySettings::Level> quality_levels;
    int32_t vsync_count = 1;
    int32_t pixel_light_count = 4;  // the current level's pixelLightCount
    float shadow_distance = 150.0f;
    serialize::unity::QualitySettings::Cascades cascades;
    int32_t anisotropic_filtering = 1;
    bool select_quality(int32_t index, int32_t live_vsync, int32_t live_lights);
    // GraphicsSettings, the desktop tier (Tier3): HDR cameras (allowHDR) draw in HDR only with useHDR, into hdrMode's
    // format (CameraHDRMode: 1 FP16, 2 R11G11B10).
    bool tier_use_hdr = true;
    int32_t tier_hdr_mode = 1;
    // GraphicsSettings transparent sorting defaults (m_TransparencySortMode / m_TransparencySortAxis).
    int32_t transparency_sort_mode = 0;  // TransparencySortMode.Default
    Vector3 transparency_sort_axis{0.0f, 0.0f, 1.0f};
    // InputManager axes, for the input system later (no devices yet).
    std::vector<serialize::unity::InputAxis> input_axes;
    // TagManager
    std::vector<std::string> tags;          // custom tags; m_Tag 20000 + i
    std::vector<std::string> layers;        // 32 layer names
    std::vector<SortingLayer> sorting_layers;  // m_SortingLayers in draw order
    // BuildSettings: scene paths in build order (scene i is the file "level<i>")
    std::vector<std::string> scenes;
};

// Parses settings from an AssetDatabase into a Settings struct (used by settings() and unit tests).
Settings read_settings(serialize::AssetDatabase& db);

// Reads the settings (once; later calls return the same). Defaults stay where data is missing.
const Settings& settings();
void set_shadow_distance(float distance);
void set_shadow_cascades(const serialize::unity::QualitySettings::Cascades& cascades);
void set_anisotropic_filtering(int32_t mode);
void set_transparency_sort_mode(int32_t mode);
void set_transparency_sort_axis(const Vector3& axis);

// Save current player overrides and select a profile. Returns false when no profiles were loaded.
bool select_quality(int32_t index, int32_t live_vsync, int32_t live_lights);

// LayerMask.NameToLayer / LayerToName over the TagManager's 32 layer names: -1 / "" when there's none.
int32_t name_to_layer(const Settings& s, std::string_view name);
std::string layer_to_name(const Settings& s, int32_t layer);

// The tag string for a GameObject's m_Tag.
std::string tag_name(uint16_t tag);

// Sorting layer lookups over TagManager.m_SortingLayers.
// Draw order for a SortingLayer uniqueID (falls back to Default layer's order, or 0).
int32_t sorting_layer_order(const Settings& s, uint32_t unique_id);
int32_t sorting_layer_order(uint32_t unique_id);
// Monotonic generation bumped when global Settings::sorting_layers are populated.
uint32_t sorting_layers_generation();
// Draw order for a SortingLayer name (0 when unknown).
int32_t sorting_layer_order_from_name(const Settings& s, const std::string& name);
int32_t sorting_layer_order_from_name(const std::string& name);
// Unique ID for a SortingLayer name (0 when unknown).
int32_t sorting_layer_id(const Settings& s, const std::string& name);
int32_t sorting_layer_id(const std::string& name);
// Name for a SortingLayer uniqueID (`fallback` when not in TagManager.m_SortingLayers).
std::string sorting_layer_name(const Settings& s, int32_t id, const char* fallback = "");
std::string sorting_layer_name(int32_t id, const char* fallback = "");

}  // namespace radical::assets
