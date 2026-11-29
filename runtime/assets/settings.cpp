#include "assets/settings.h"

#include <cstddef>

#include "assets/assets.h"
#include "core/log.h"

namespace radical::assets {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

// PlayerSettings fields beyond the loader's binding.
struct PlayerData {
    std::string company_name, product_name;
    int32_t default_screen_width = 1024, default_screen_height = 768;
    int32_t active_color_space = 0;
    bool run_in_background = false;
    int32_t fullscreen_mode = 1;
};
#define PF(path, kind, member) \
    ser::Field { path, ser::FieldKind::kind, static_cast<uint32_t>(offsetof(PlayerData, member)), nullptr, nullptr, true }
const ser::Field kPlayerFields[] = {
    PF("companyName", String, company_name),
    PF("productName", String, product_name),
    PF("defaultScreenWidth", I32, default_screen_width),
    PF("defaultScreenHeight", I32, default_screen_height),
    PF("m_ActiveColorSpace", I32, active_color_space),
    PF("runInBackground", Bool, run_in_background),
    PF("fullscreenMode", I32, fullscreen_mode),
};
#undef PF
const ser::FieldTable kPlayerTable = {"PlayerSettings (assets)", kPlayerFields, sizeof(kPlayerFields) / sizeof(kPlayerFields[0])};

struct TagData {
    std::vector<std::string> tags, layers;
};
const ser::Field kStringElemFields[] = {{"", ser::FieldKind::String, 0}};
const ser::FieldTable kStringElem = {"string", kStringElemFields, 1};
const ser::ArrayOps kStringVec = {&kStringElem, ser::vec_resize<std::vector<std::string>>,
                                  ser::vec_at<std::vector<std::string>>};
const ser::Field kTagFields[] = {
    {"tags", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(TagData, tags)), nullptr, &kStringVec},
    {"layers", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(TagData, layers)), nullptr, &kStringVec},
};
const ser::FieldTable kTagTable = {"TagManager", kTagFields, 2};

constexpr int32_t kTagManagerClassId = 78;

Settings g_settings;
bool g_tried = false;

ser::ObjectHandle manager(int32_t class_id) {
    ser::SerializedFile* ggm = db().file("globalgamemanagers");
    if (!ggm) return {};
    for (const ser::ObjectInfo& o : ggm->objects())
        if (o.class_id == class_id) return {ggm, &o};
    return {};
}

}  // namespace

const Settings& settings() {
    if (g_tried || !is_open()) return g_settings;
    g_tried = true;
    Settings& s = g_settings;
    ser::AssetDatabase& d = db();

    PlayerData pd;
    if (d.load_into(manager(u::PlayerSettings::kClassId), kPlayerTable, &pd)) {
        s.company_name = pd.company_name;
        s.product_name = pd.product_name;
        s.default_screen_width = pd.default_screen_width;
        s.default_screen_height = pd.default_screen_height;
        s.active_color_space = pd.active_color_space;
        s.run_in_background = pd.run_in_background;
        s.fullscreen_mode = pd.fullscreen_mode;
    } else {
        RWARN("settings", "no PlayerSettings");
    }
    if (const u::TimeManager* tm = d.get<u::TimeManager>(manager(u::TimeManager::kClassId))) {
        s.fixed_delta_time = tm->fixed_timestep();
        s.maximum_delta_time = tm->maximum_timestep;
        s.time_scale = tm->time_scale;
        s.maximum_particle_delta_time = tm->maximum_particle_timestep;
    } else {
        RWARN("settings", "no TimeManager");
    }
    if (const u::QualitySettings* qs = d.get<u::QualitySettings>(manager(u::QualitySettings::kClassId))) {
        s.quality_level = qs->current_quality;
        if (qs->current_quality >= 0 && size_t(qs->current_quality) < qs->levels.size())
            s.quality_name = qs->levels[size_t(qs->current_quality)].name;
        s.vsync_count = qs->current_vsync();
    } else {
        RWARN("settings", "no QualitySettings");
    }
    if (const u::InputManager* im = d.get<u::InputManager>(manager(u::InputManager::kClassId)))
        s.input_axes = im->axes;
    TagData td;
    if (d.load_into(manager(kTagManagerClassId), kTagTable, &td)) {
        s.tags = td.tags;
        s.layers = td.layers;
    }
    if (const u::BuildSettings* bs = d.get<u::BuildSettings>(manager(u::BuildSettings::kClassId))) s.scenes = bs->scenes;
    s.loaded = true;

    RLOG("settings", "PlayerSettings: company '%s', product '%s', default screen %dx%d, color space %s",
         s.company_name.c_str(), s.product_name.c_str(), s.default_screen_width, s.default_screen_height,
         s.active_color_space == 1 ? "Linear" : "Gamma");
    RLOG("settings", "TimeManager: fixedDeltaTime %.9g (%.4f Hz), maximumDeltaTime %.9g, timeScale %g",
         s.fixed_delta_time, s.fixed_delta_time > 0 ? 1.0 / s.fixed_delta_time : 0.0, s.maximum_delta_time,
         s.time_scale);
    RLOG("settings", "QualitySettings: level %d '%s', vSyncCount %d", s.quality_level, s.quality_name.c_str(),
         s.vsync_count);
    RLOG("settings", "InputManager: %zu axes; TagManager: %zu tags, %zu layers; BuildSettings: %zu scenes",
         s.input_axes.size(), s.tags.size(), s.layers.size(), s.scenes.size());
    for (size_t i = 0; i < s.scenes.size(); i++) RLOG("settings", "  scene %zu: %s", i, s.scenes[i].c_str());
    return s;
}

std::string tag_name(uint16_t tag) {
    switch (tag) {
        case 0: return "Untagged";
        case 1: return "Respawn";
        case 2: return "Finish";
        case 3: return "EditorOnly";
        case 5: return "MainCamera";
        case 6: return "Player";
        case 7: return "GameController";
    }
    const Settings& s = settings();
    if (tag >= 20000 && size_t(tag - 20000) < s.tags.size()) return s.tags[tag - 20000];
    return "Untagged";
}

}  // namespace radical::assets
