// Project settings from globalgamemanagers: PlayerSettings, TimeManager, QualitySettings,
// InputManager, TagManager, BuildSettings. Read once after assets::open().
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "serialize/classes.h"

namespace radical::assets {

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
    double fixed_delta_time = 0.02;
    float maximum_delta_time = 1.0f / 3.0f;
    float time_scale = 1;
    float maximum_particle_delta_time = 0.03f;
    // QualitySettings: the current level and its vSyncCount
    int32_t quality_level = 0;
    std::string quality_name;
    int32_t vsync_count = 1;
    // InputManager axes, for the input system later (no devices yet).
    std::vector<serialize::unity::InputAxis> input_axes;
    // TagManager
    std::vector<std::string> tags;    // custom tags; m_Tag 20000 + i
    std::vector<std::string> layers;  // 32 layer names
    // BuildSettings: scene paths in build order (scene i is the file "level<i>")
    std::vector<std::string> scenes;
};

// Reads the settings (once; later calls return the same). Defaults stay where data is missing.
const Settings& settings();

// The tag string for a GameObject's m_Tag.
std::string tag_name(uint16_t tag);

}  // namespace radical::assets
