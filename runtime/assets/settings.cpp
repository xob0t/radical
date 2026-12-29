#include "assets/settings.h"

#include <algorithm>
#include <cstddef>

#include "assets/assets.h"
#include "core/log.h"
#include "serialize/asset_db.h"

namespace radical::assets {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

// PlayerSettings fields beyond the loader's binding.
struct PlayerData {
    std::string company_name, product_name;
    int32_t default_screen_width = -1, default_screen_height = -1;
    int32_t active_color_space = -1;
    bool run_in_background = false;
    int32_t fullscreen_mode = -1;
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

struct SortingLayerData {
    std::string name;
    uint32_t unique_id = 0;
};
const ser::Field kSortingLayerFields[] = {
    {"name", ser::FieldKind::String, static_cast<uint32_t>(offsetof(SortingLayerData, name)), nullptr, nullptr, false},
    {"uniqueID", ser::FieldKind::U32, static_cast<uint32_t>(offsetof(SortingLayerData, unique_id)), nullptr, nullptr, false},
};
const ser::FieldTable kSortingLayerElem = {"SortingLayerEntry", kSortingLayerFields, 2};
const ser::ArrayOps kSortingLayerVec = {&kSortingLayerElem, ser::vec_resize<std::vector<SortingLayerData>>,
                                        ser::vec_at<std::vector<SortingLayerData>>};

struct TagData {
    std::vector<std::string> tags, layers;
    std::vector<SortingLayerData> sorting_layers;
};
const ser::Field kStringElemFields[] = {{"", ser::FieldKind::String, 0}};
const ser::FieldTable kStringElem = {"string", kStringElemFields, 1};
const ser::ArrayOps kStringVec = {&kStringElem, ser::vec_resize<std::vector<std::string>>,
                                  ser::vec_at<std::vector<std::string>>};
const ser::Field kTagFields[] = {
    {"tags", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(TagData, tags)), nullptr, &kStringVec, false},
    {"layers", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(TagData, layers)), nullptr, &kStringVec, false},
    {"m_SortingLayers", ser::FieldKind::Array, static_cast<uint32_t>(offsetof(TagData, sorting_layers)), nullptr,
     &kSortingLayerVec, true},
};
const ser::FieldTable kTagTable = {"TagManager", kTagFields, sizeof(kTagFields) / sizeof(kTagFields[0])};

constexpr int32_t kTagManagerClassId = 78;

// GraphicsSettings' desktop tier (m_TierSettings_Tier3, the tier Unity picks on D3D11): whether HDR cameras draw in HDR
// and into which format.
struct TierData {
    int32_t hdr_mode = -1;
    bool use_hdr = true;
};
const ser::Field kTierFields[] = {
    {"hdrMode", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(TierData, hdr_mode)), nullptr, nullptr, true},
    {"useHDR", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(TierData, use_hdr)), nullptr, nullptr, true},
};
const ser::FieldTable kTierTable = {"TierSettings", kTierFields, 2};
struct GraphicsData {
    TierData tier3;
    int32_t transparency_sort_mode = -1;
    u::Vector3 transparency_sort_axis{0.0f, 0.0f, 1.0f};
};
const ser::Field kGraphicsFields[] = {
    {"m_TierSettings_Tier3", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(GraphicsData, tier3)), &kTierTable,
     nullptr, true},
    {"m_TransparencySortMode", ser::FieldKind::I32,
     static_cast<uint32_t>(offsetof(GraphicsData, transparency_sort_mode)), nullptr, nullptr, true},
    {"m_TransparencySortAxis", ser::FieldKind::Struct,
     static_cast<uint32_t>(offsetof(GraphicsData, transparency_sort_axis)), &u::Vector3::kFields, nullptr, true},
};
const ser::FieldTable kGraphicsTable = {"GraphicsSettings", kGraphicsFields,
                                        sizeof(kGraphicsFields) / sizeof(kGraphicsFields[0])};
constexpr int32_t kGraphicsSettingsClassId = 30;

Settings g_settings;
bool g_tried = false;
uint32_t g_sorting_layers_gen = 1;

ser::ObjectHandle manager(ser::AssetDatabase& d, int32_t class_id) {
    ser::SerializedFile* ggm = d.file("globalgamemanagers");
    if (!ggm) return {};
    for (const ser::ObjectInfo& o : ggm->objects())
        if (ggm->object_class_id(o) == class_id) return {ggm, &o};
    return {};
}

// Reads Unity's <data_dir>/app.info: line 1 = companyName, line 2 = productName.
bool read_app_info(ser::AssetDatabase& d, std::string& company, std::string& product) {
    company.clear();
    product.clear();
    if (d.data_dir().empty()) return false;
    std::unique_ptr<ser::IFile> f = d.file_system().open(ser::join_path(d.data_dir(), "app.info"));
    if (!f) return false;
    uint64_t sz = f->size();
    if (sz == 0 || sz > 65536) return false;
    std::string text(static_cast<size_t>(sz), '\0');
    if (!f->read(0, &text[0], text.size())) return false;
    // Strip optional UTF-8 BOM.
    size_t start = 0;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        start = 3;
    }
    auto next_line = [&](std::string& out) -> bool {
        if (start >= text.size()) return false;
        size_t nl = text.find('\n', start);
        size_t end = (nl == std::string::npos) ? text.size() : nl;
        if (end > start && text[end - 1] == '\r') --end;
        out.assign(text, start, end - start);
        start = (nl == std::string::npos) ? text.size() : nl + 1;
        return true;
    };
    bool got1 = next_line(company);
    bool got2 = next_line(product);
    return (got1 && !company.empty()) || (got2 && !product.empty());
}

}  // namespace

Settings read_settings(ser::AssetDatabase& d) {
    Settings s;

    PlayerData pd;
    const bool ps_full = d.load_into(manager(d, u::PlayerSettings::kClassId), kPlayerTable, &pd);
    bool any_partial = false;
    if (ps_full) {
        s.company_name = pd.company_name;
        s.product_name = pd.product_name;
        if (pd.default_screen_width > 0) s.default_screen_width = pd.default_screen_width;
        if (pd.default_screen_height > 0) s.default_screen_height = pd.default_screen_height;
        if (pd.active_color_space >= 0) s.active_color_space = pd.active_color_space;
        s.run_in_background = pd.run_in_background;
        if (pd.fullscreen_mode >= 0) s.fullscreen_mode = pd.fullscreen_mode;
    } else {
        // PlayerSettings type trees can drift in minor Unity releases (e.g. 6000.3.23f1 vs 6000.3f1):
        // keep any fields that parsed cleanly before EOF/drift and fall back to <data_dir>/app.info.
        if (!pd.company_name.empty()) { s.company_name = pd.company_name; any_partial = true; }
        if (!pd.product_name.empty()) { s.product_name = pd.product_name; any_partial = true; }
        if (pd.default_screen_width > 0 && pd.default_screen_width <= 32768) {
            s.default_screen_width = pd.default_screen_width;
            any_partial = true;
        }
        if (pd.default_screen_height > 0 && pd.default_screen_height <= 32768) {
            s.default_screen_height = pd.default_screen_height;
            any_partial = true;
        }
        if (pd.active_color_space == 0 || pd.active_color_space == 1) {
            s.active_color_space = pd.active_color_space;
            any_partial = true;
        }
        if (any_partial) s.run_in_background = pd.run_in_background;
        if (pd.fullscreen_mode >= 0 && pd.fullscreen_mode <= 4) {
            s.fullscreen_mode = pd.fullscreen_mode;
            any_partial = true;
        }
    }
    // Apply <data_dir>/app.info fallback: on incomplete/drifted PlayerSettings reads app.info is
    // authoritative for company/product; on full reads it still fills any missing/empty name.
    bool used_app_info = false;
    if (!ps_full || s.company_name.empty() || s.product_name.empty()) {
        std::string app_company, app_product;
        if (read_app_info(d, app_company, app_product)) {
            if ((!ps_full || s.company_name.empty()) && !app_company.empty()) {
                s.company_name = app_company;
                used_app_info = true;
            }
            if ((!ps_full || s.product_name.empty()) && !app_product.empty()) {
                s.product_name = app_product;
                used_app_info = true;
            }
        }
    }
    if (!ps_full) {
        if (any_partial || used_app_info) {
            RWARN("settings", "PlayerSettings read incomplete; used %s",
                  (any_partial && used_app_info) ? "partial PlayerSettings + app.info"
                  : used_app_info ? "app.info fallback" : "partial PlayerSettings");
        } else {
            RWARN("settings", "no PlayerSettings");
        }
    }
    if (const u::TimeManager* tm = d.get<u::TimeManager>(manager(d, u::TimeManager::kClassId))) {
        s.float_timestep = tm->fixed_rate_numerator == 0;
        s.fixed_delta_time = tm->fixed_timestep();
        s.maximum_delta_time = tm->maximum_timestep;
        s.time_scale = tm->time_scale;
        s.maximum_particle_delta_time = tm->maximum_particle_timestep;
    } else {
        RWARN("settings", "no TimeManager");
    }
    if (const u::QualitySettings* qs = d.get<u::QualitySettings>(manager(d, u::QualitySettings::kClassId))) {
        s.quality_level = qs->current_quality;
        s.quality_levels = qs->levels;
        s.vsync_count = qs->current_vsync();
        if (qs->current_quality >= 0 && size_t(qs->current_quality) < qs->levels.size()) {
            const auto& level = qs->levels[size_t(qs->current_quality)];
            s.quality_name = level.name;
            s.pixel_light_count = level.pixel_light_count;
            s.shadow_distance = level.shadow_distance;
            s.cascades = level.cascades;
            s.anisotropic_filtering = level.anisotropic_textures;
        }
    } else {
        RWARN("settings", "no QualitySettings");
    }
    if (const u::InputManager* im = d.get<u::InputManager>(manager(d, u::InputManager::kClassId)))
        s.input_axes = im->axes;
    TagData td;
    if (d.load_into(manager(d, kTagManagerClassId), kTagTable, &td)) {
        s.tags = std::move(td.tags);
        s.layers = std::move(td.layers);
        s.sorting_layers.reserve(td.sorting_layers.size());
        for (size_t i = 0; i < td.sorting_layers.size(); ++i) {
            SortingLayer sl;
            sl.name = std::move(td.sorting_layers[i].name);
            sl.unique_id = td.sorting_layers[i].unique_id;
            sl.order = static_cast<int32_t>(i);
            s.sorting_layers.push_back(std::move(sl));
        }
    }
    if (const u::BuildSettings* bs = d.get<u::BuildSettings>(manager(d, u::BuildSettings::kClassId))) s.scenes = bs->scenes;
    GraphicsData gd;
    if (ser::ObjectHandle gs = manager(d, kGraphicsSettingsClassId); gs && d.load_into(gs, kGraphicsTable, &gd)) {
        if (gd.tier3.hdr_mode == 1 || gd.tier3.hdr_mode == 2) s.tier_hdr_mode = gd.tier3.hdr_mode;
        s.tier_use_hdr = gd.tier3.use_hdr;
        if (gd.transparency_sort_mode >= 0 && gd.transparency_sort_mode <= 3)
            s.transparency_sort_mode = gd.transparency_sort_mode;
        s.transparency_sort_axis = {gd.transparency_sort_axis.x, gd.transparency_sort_axis.y,
                                    gd.transparency_sort_axis.z};
    }
    s.loaded = true;

    RLOG("settings", "PlayerSettings: company '%s', product '%s', default screen %dx%d, color space %s",
         s.company_name.c_str(), s.product_name.c_str(), s.default_screen_width, s.default_screen_height,
         s.active_color_space == 1 ? "Linear" : "Gamma");
    RLOG("settings", "TimeManager: fixedDeltaTime %.9g (%.4f Hz), maximumDeltaTime %.9g, timeScale %g",
         s.fixed_delta_time, s.fixed_delta_time > 0 ? 1.0 / s.fixed_delta_time : 0.0, s.maximum_delta_time,
         s.time_scale);
    RLOG("settings", "QualitySettings: level %d '%s', vSyncCount %d, pixelLightCount %d", s.quality_level,
         s.quality_name.c_str(), s.vsync_count, s.pixel_light_count);
    RLOG("settings", "GraphicsSettings: desktop tier HDR %s, %s, transparencySortMode %d axis (%g, %g, %g)",
         s.tier_use_hdr ? "on" : "off", s.tier_hdr_mode == 2 ? "R11G11B10" : "FP16", s.transparency_sort_mode,
         s.transparency_sort_axis.x, s.transparency_sort_axis.y, s.transparency_sort_axis.z);
    RLOG("settings",
         "InputManager: %zu axes; TagManager: %zu tags, %zu layers, %zu sorting layers; BuildSettings: %zu scenes",
         s.input_axes.size(), s.tags.size(), s.layers.size(), s.sorting_layers.size(), s.scenes.size());
    for (size_t i = 0; i < s.scenes.size(); i++) RLOG("settings", "  scene %zu: %s", i, s.scenes[i].c_str());
    return s;
}

int32_t name_to_layer(const Settings& s, std::string_view name) {
    if (name.empty()) return -1;
    for (size_t i = 0; i < s.layers.size() && i < 32; i++)
        if (s.layers[i] == name) return int32_t(i);
    return -1;
}

std::string layer_to_name(const Settings& s, int32_t layer) {
    return layer >= 0 && layer < 32 && size_t(layer) < s.layers.size() ? s.layers[size_t(layer)] : std::string();
}

const Settings& settings() {
    if (g_tried || !is_open()) return g_settings;
    g_tried = true;
    g_settings = read_settings(db());
    g_sorting_layers_gen++;
    return g_settings;
}

void set_shadow_distance(float distance) {
    (void)settings();
    g_settings.shadow_distance = std::max(0.0f, distance);
}

void set_shadow_cascades(const serialize::unity::QualitySettings::Cascades& cascades) {
    (void)settings();
    g_settings.cascades = cascades;
}

void set_anisotropic_filtering(int32_t mode) {
    (void)settings();
    g_settings.anisotropic_filtering = std::clamp(mode, 0, 2);
}

void set_transparency_sort_mode(int32_t mode) {
    (void)settings();
    g_settings.transparency_sort_mode = mode;
}

void set_transparency_sort_axis(const Vector3& axis) {
    (void)settings();
    g_settings.transparency_sort_axis = axis;
}

bool Settings::select_quality(int32_t index, int32_t live_vsync, int32_t live_lights) {
    if (quality_levels.empty()) return false;
    if (quality_level >= 0 && size_t(quality_level) < quality_levels.size()) {
        auto& old = quality_levels[size_t(quality_level)];
        old.vsync_count = live_vsync;
        old.pixel_light_count = live_lights;
        old.shadow_distance = shadow_distance;
        old.cascades = cascades;
        old.anisotropic_textures = anisotropic_filtering;
    }
    quality_level = std::clamp(index, 0, int32_t(quality_levels.size() - 1));
    const auto& level = quality_levels[size_t(quality_level)];
    quality_name = level.name;
    vsync_count = level.vsync_count;
    pixel_light_count = level.pixel_light_count;
    shadow_distance = level.shadow_distance;
    cascades = level.cascades;
    anisotropic_filtering = level.anisotropic_textures;
    return true;
}

bool select_quality(int32_t index, int32_t live_vsync, int32_t live_lights) {
    (void)settings();
    return g_settings.select_quality(index, live_vsync, live_lights);
}

uint32_t sorting_layers_generation() {
    (void)settings();
    return g_sorting_layers_gen;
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

int32_t sorting_layer_order(const Settings& s, uint32_t unique_id) {
    int32_t default_order = 0;
    for (const SortingLayer& sl : s.sorting_layers) {
        if (sl.unique_id == unique_id) return sl.order;
        if (sl.unique_id == 0) default_order = sl.order;
    }
    return default_order;
}

int32_t sorting_layer_order(uint32_t unique_id) {
    return sorting_layer_order(settings(), unique_id);
}

int32_t sorting_layer_order_from_name(const Settings& s, const std::string& name) {
    for (const SortingLayer& sl : s.sorting_layers)
        if (sl.name == name) return sl.order;
    return 0;
}

int32_t sorting_layer_order_from_name(const std::string& name) {
    return sorting_layer_order_from_name(settings(), name);
}

int32_t sorting_layer_id(const Settings& s, const std::string& name) {
    for (const SortingLayer& sl : s.sorting_layers)
        if (sl.name == name) return int32_t(sl.unique_id);
    return 0;
}

int32_t sorting_layer_id(const std::string& name) {
    return sorting_layer_id(settings(), name);
}

std::string sorting_layer_name(const Settings& s, int32_t id, const char* fallback) {
    for (const SortingLayer& sl : s.sorting_layers)
        if (sl.unique_id == uint32_t(id)) return sl.name;
    return fallback ? std::string(fallback) : std::string();
}

std::string sorting_layer_name(int32_t id, const char* fallback) {
    return sorting_layer_name(settings(), id, fallback);
}

}  // namespace radical::assets
