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

}  // namespace radical::render
