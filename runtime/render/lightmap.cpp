#include "render/lightmap.h"

#include "assets/assets.h"
#include "core/log.h"
#include "render/sprite.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::render {
namespace {

namespace ser = serialize;
using ser::unity::PPtr;

std::vector<LightmapData> g_maps;
int32_t g_mode = 0;
constexpr int32_t kReserved = 0xfffe;  // contributes to baking but has no atlas allocation

struct SerializedMap {
    PPtr color, direction, shadow_mask;
};
const ser::Field kMapFields[] = {
    RADICAL_SER_STRUCT(SerializedMap, "m_Lightmap", color, &PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(SerializedMap, "m_DirLightmap", direction, &PPtr::kFields),
    RADICAL_SER_STRUCT_OPT(SerializedMap, "m_ShadowMask", shadow_mask, &PPtr::kFields),
};
const ser::FieldTable kMapTable{"LightmapData", kMapFields, 3};
using Maps = std::vector<SerializedMap>;
const ser::ArrayOps kMapArray{&kMapTable, ser::vec_resize<Maps>, ser::vec_at<Maps>};

struct SerializedSettings {
    Maps maps;
    int32_t mode = 0;
};
const ser::Field kSettingsFields[] = {
    RADICAL_SER_ARRAY(SerializedSettings, "m_Lightmaps", maps, &kMapArray),
    RADICAL_SER_FIELD_OPT(SerializedSettings, "m_LightmapsMode", I32, mode),
};
const ser::FieldTable kSettingsTable{"LightmapSettings", kSettingsFields, 2};

Object* load_settings(ser::ObjectHandle h) {
    SerializedSettings data;
    if (!assets::db().load_into(h, kSettingsTable, &data)) return nullptr;
    auto* settings = new LightmapSettings();
    assets::adopt(h, settings);
    settings->mode = data.mode;
    settings->maps.reserve(data.maps.size());
    auto id = [&](const PPtr& ref) {
        auto* t = fast_object_cast<Texture2D>(assets::load(h.file, ref));
        return t ? t->instance_id : 0;
    };
    for (const auto& m : data.maps)
        settings->maps.push_back({id(m.color), id(m.direction), id(m.shadow_mask)});
    if (!data.maps.empty())
        RLOG("light", "%s: %zu baked lightmaps, mode %d", h.file->name().c_str(), data.maps.size(), data.mode);
    return settings;
}

const bool g_registered = [] {
    assets::register_factory(ClassID::LightmapSettings, load_settings);
    return true;
}();

Texture2D* texture(int32_t id) {
    if (id == 0) return nullptr;
    auto* t = fast_object_cast<Texture2D>(find_object(id));
    return t && !t->is_destroyed() ? t : nullptr;
}

}  // namespace

void LightmapData::resolve_cached() const {
    const uint64_t tgen = class_generation(ClassID::Texture2D);
    const uint64_t gy = texture_asset_retire_epoch();
    const uint64_t idep = instance_id_change_epoch();
    if (cached_tex_gen == tgen && cached_gy_epoch == gy && cached_id_epoch == idep) return;
    cached_color = texture(color_id);
    cached_direction = texture(direction_id);
    cached_shadow_mask = texture(shadow_mask_id);
    cached_tex_gen = tgen;
    cached_gy_epoch = gy;
    cached_id_epoch = idep;
}

Texture2D* LightmapData::color() const {
    resolve_cached();
    return (cached_color && !cached_color->is_destroyed()) ? cached_color : nullptr;
}
Texture2D* LightmapData::direction() const {
    resolve_cached();
    return (cached_direction && !cached_direction->is_destroyed()) ? cached_direction : nullptr;
}
Texture2D* LightmapData::shadow_mask() const {
    resolve_cached();
    return (cached_shadow_mask && !cached_shadow_mask->is_destroyed()) ? cached_shadow_mask : nullptr;
}

const std::vector<LightmapData>& lightmaps() { return g_maps; }
void set_lightmaps(std::vector<LightmapData> maps) {
    for (auto& map : maps) map.scene = 0;
    g_maps = std::move(maps);
}
int32_t lightmaps_mode() { return g_mode; }
void set_lightmaps_mode(int32_t mode) { g_mode = mode; }
void reset_lightmaps() {
    g_maps.clear();
    g_mode = 0;
}

void add_scene_lightmaps(int32_t handle, LightmapSettings& settings, const std::vector<GameObject*>& objects) {
    if (g_maps.empty()) g_mode = settings.mode;
    if (settings.maps.empty()) return;
    // Scene files use local indices. Assign global slots before Awake, reusing gaps without
    // shifting renderers in surviving scenes (including a second load of the same file).
    std::vector<int32_t> indices;
    size_t slot = 0;
    for (auto& map : settings.maps) {
        while (slot < g_maps.size() && g_maps[slot].scene != -1) ++slot;
        if (slot >= kReserved) break;
        if (slot == g_maps.size()) g_maps.emplace_back();
        map.scene = handle;
        g_maps[slot] = map;
        indices.push_back(int32_t(slot++));
    }
    settings.maps.clear();
    for (auto* go : objects) {
        for (auto* c : go->components) {
            auto* renderer = fast_object_cast<Renderer>(c);
            if (!renderer) continue;
            auto map = renderer->lightmap();
            if (map.index < 0 || map.index >= kReserved) continue;
            map.index = size_t(map.index) < indices.size() ? indices[map.index] : -1;
            renderer->set_lightmap(map);
        }
    }
}

void remove_scene_lightmaps(int32_t handle) {
    for (auto& map : g_maps)
        if (map.scene == handle) map = {0, 0, 0, -1};
    while (!g_maps.empty() && g_maps.back().scene == -1) g_maps.pop_back();
    if (g_maps.empty()) g_mode = 0;
}

void merge_scene_lightmaps(int32_t source, int32_t destination) {
    for (auto& map : g_maps)
        if (map.scene == source) map.scene = destination;
}

BakedLightmap baked_lightmap(const Renderer* renderer) {
    if (g_maps.empty() || !renderer || renderer->is_destroyed()) return {};
    const auto map = renderer->lightmap();
    if (map.index < 0 || map.index >= kReserved || size_t(map.index) >= g_maps.size()) return {};
    const auto& data = g_maps[map.index];
    data.resolve_cached();
    Texture2D* color = (data.cached_color && !data.cached_color->is_destroyed()) ? data.cached_color : nullptr;
    if (!color) return {};
    Texture2D* dir = (data.cached_direction && !data.cached_direction->is_destroyed()) ? data.cached_direction : nullptr;
    Texture2D* mask = (data.cached_shadow_mask && !data.cached_shadow_mask->is_destroyed()) ? data.cached_shadow_mask : nullptr;
    return {color, dir, mask, map.scale_offset, g_mode};
}

uint8_t baked_lightmap_mask(const Renderer* renderer) {
    if (g_maps.empty() || !renderer || renderer->is_destroyed()) return 0u;
    const auto map = renderer->lightmap();
    if (map.index < 0 || map.index >= kReserved || size_t(map.index) >= g_maps.size()) return 0u;
    const auto& data = g_maps[map.index];
    data.resolve_cached();
    if (!data.cached_color || data.cached_color->is_destroyed()) return 0u;
    uint8_t bits = 1u;
    if (g_mode == 1 && data.cached_direction && !data.cached_direction->is_destroyed()) bits |= 2u;
    if (data.cached_shadow_mask && !data.cached_shadow_mask->is_destroyed()) bits |= 4u;
    return bits;
}

}  // namespace radical::render
