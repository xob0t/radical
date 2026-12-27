// Unity's baked lightmaps. The shader gets a snapshot for a single draw.
#pragma once

#include <cstdint>
#include <vector>

#include "core/object.h"

namespace radical::render {

class Renderer;
class Texture2D;

struct BakedLightmap {
    Texture2D* color = nullptr;
    Texture2D* direction = nullptr;
    Texture2D* shadow_mask = nullptr;
    Vector4 scale_offset{1, 1, 0, 0};  // authored ST, including on static batches
    int32_t mode = 0;  // LightmapsMode: 0 NonDirectional, 1 CombinedDirectional
};

// A null color means no usable baked map. The texture pointers are borrowed for this draw.
BakedLightmap baked_lightmap(const Renderer* renderer);
// Compact 3-bit lightmap keyword mask for `renderer`: bit 0 = LIGHTMAP_ON, bit 1 = DIRLIGHTMAP_COMBINED,
// bit 2 = SHADOWS_SHADOWMASK. Zero when no usable color lightmap is bound.
uint8_t baked_lightmap_mask(const Renderer* renderer);

// Keep instance IDs so explicit texture destruction cannot leave dangling pointers.
// A scene owns its entries until unload. Script replacements last until the next Single load.
struct LightmapData {
    int32_t color_id = 0, direction_id = 0, shadow_mask_id = 0;
    int32_t scene = 0;  // positive scene handle, 0 script-owned, -1 vacant
    mutable uint64_t cached_tex_gen = ~uint64_t(0);
    mutable uint64_t cached_gy_epoch = ~uint64_t(0);
    mutable uint64_t cached_id_epoch = ~uint64_t(0);
    mutable Texture2D* cached_color = nullptr;
    mutable Texture2D* cached_direction = nullptr;
    mutable Texture2D* cached_shadow_mask = nullptr;
    Texture2D* color() const;
    Texture2D* direction() const;
    Texture2D* shadow_mask() const;
    void resolve_cached() const;
};

class LightmapSettings final : public Object {
public:
    LightmapSettings() : Object(ClassID::LightmapSettings, DeferRegister{}) { register_object(); }
    ~LightmapSettings() override { begin_destroy(); }
    int32_t mode = 0;
    std::vector<LightmapData> maps;  // transferred to the global array when the scene becomes live
};

const std::vector<LightmapData>& lightmaps();
void set_lightmaps(std::vector<LightmapData> maps);
int32_t lightmaps_mode();
void set_lightmaps_mode(int32_t mode);
void reset_lightmaps();
void add_scene_lightmaps(int32_t handle, LightmapSettings& settings, const std::vector<GameObject*>& objects);
void remove_scene_lightmaps(int32_t handle);
void merge_scene_lightmaps(int32_t source, int32_t destination);

}  // namespace radical::render
