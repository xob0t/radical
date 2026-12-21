// UnityEngine.RectOffset's native side (core/object.cpp).
#pragma once

#include <cstddef>
#include <cstdint>

namespace radical {

// Native backing for UnityEngine.RectOffset (referenced via managed m_Ptr generational handle).
struct NativeRectOffset {
    int32_t left = 0;
    int32_t right = 0;
    int32_t top = 0;
    int32_t bottom = 0;
};
intptr_t create_rect_offset(int32_t left = 0, int32_t right = 0, int32_t top = 0, int32_t bottom = 0);
NativeRectOffset* rect_offset_from_ptr(intptr_t handle);
void destroy_rect_offset(intptr_t handle);
size_t rect_offset_live_count_for_test();
size_t rect_offset_graveyard_size_for_test();

}  // namespace radical
